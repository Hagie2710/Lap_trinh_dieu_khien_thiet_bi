#include <linux/module.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/errno.h>
#include <linux/string.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/version.h>

#define DEVICE_NAME "sbpipe"
#define DEVICE_COUNT 2
#define ATOMIC_WRITE_SIZE 64

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Buffer size in bytes per device (minimum 64)");

struct sbpipe_device {
    struct cdev cdev;
    char *device_buffer;
    char *temp;
    size_t head;
    size_t data_size;
    unsigned int writers;
    struct mutex lock;
    wait_queue_head_t read_queue;
    wait_queue_head_t write_queue;
};

static dev_t first_device;
static struct class *sbpipe_class;
static struct sbpipe_device devices[DEVICE_COUNT];
static bool sbpipe_ready;

static int sbpipe_open(struct inode *inode, struct file *filp)
{
    struct sbpipe_device *dev;
    int ret;

    if (!smp_load_acquire(&sbpipe_ready))
        return -ENODEV;

    ret = stream_open(inode, filp);
    if (ret < 0)
        return ret;

    dev = container_of(inode->i_cdev, struct sbpipe_device, cdev);
    filp->private_data = dev;

    if (filp->f_mode & FMODE_WRITE) {
        mutex_lock(&dev->lock);
        WRITE_ONCE(dev->writers, dev->writers + 1);
        mutex_unlock(&dev->lock);
    }

    pr_debug("sbpipe: device opened\n");
    return 0;
}

static int sbpipe_release(struct inode *inode, struct file *filp)
{
    struct sbpipe_device *dev = filp->private_data;

    if (filp->f_mode & FMODE_WRITE) {
        mutex_lock(&dev->lock);
        WRITE_ONCE(dev->writers, dev->writers - 1);
        mutex_unlock(&dev->lock);
        wake_up_interruptible(&dev->read_queue);
    }

    pr_debug("sbpipe: device released\n");
    return 0;
}

static ssize_t sbpipe_write(struct file *filp,
                               const char __user *buf,
                               size_t count,
                               loff_t *ppos)
{
    struct sbpipe_device *dev = filp->private_data;
    size_t available;
    size_t n;
    size_t not_copied;
    size_t copied;
    size_t needed;
    size_t tail;
    size_t first;
    int ret;

    if (count == 0)
        return 0;

    /* A short write must fit in full, even when the ring wraps. */
    needed = count <= ATOMIC_WRITE_SIZE ? count : 1;

    for (;;) {
        if (mutex_lock_interruptible(&dev->lock))
            return -ERESTARTSYS;

        available = capacity - dev->data_size;
        if (available >= needed)
            break;

        mutex_unlock(&dev->lock);
        if (READ_ONCE(filp->f_flags) & O_NONBLOCK)
            return -EAGAIN;

        ret = wait_event_interruptible(dev->write_queue,
                    capacity - READ_ONCE(dev->data_size) >= needed);
        if (ret)
            return ret;
    }

    n = count;
    if (n > available)
        n = available;

    /* Copy into temp first. A bad user pointer must leave the FIFO intact. */
    not_copied = copy_from_user(dev->temp, buf, n);
    if (not_copied != 0) {
        mutex_unlock(&dev->lock);
        return -EFAULT;
    }

    copied = n;
    tail = (dev->head + dev->data_size) % capacity;
    first = min(copied, capacity - tail);
    memcpy(dev->device_buffer + tail, dev->temp, first);
    if (copied > first)
        memcpy(dev->device_buffer, dev->temp + first, copied - first);

    WRITE_ONCE(dev->data_size, dev->data_size + copied);
    mutex_unlock(&dev->lock);
    wake_up_interruptible(&dev->read_queue);

    return copied;
}

static ssize_t sbpipe_read(struct file *filp,
                              char __user *buf,
                              size_t count,
                              loff_t *ppos)
{
    struct sbpipe_device *dev = filp->private_data;
    size_t available;
    size_t n;
    size_t not_copied;
    size_t copied;
    size_t first;
    int ret;

    if (count == 0)
        return 0;

    for (;;) {
        if (mutex_lock_interruptible(&dev->lock))
            return -ERESTARTSYS;

        available = dev->data_size;
        if (available > 0)
            break;

        if (dev->writers == 0) {
            mutex_unlock(&dev->lock);
            return 0;
        }

        if (READ_ONCE(filp->f_flags) & O_NONBLOCK) {
            mutex_unlock(&dev->lock);
            return -EAGAIN;
        }

        /* The writer needs this mutex to put data into the FIFO. */
#ifndef SBPIPE_NEGATIVE_TEST
        mutex_unlock(&dev->lock);
#endif
        ret = wait_event_interruptible(dev->read_queue,
                    READ_ONCE(dev->data_size) || !READ_ONCE(dev->writers));
#ifdef SBPIPE_NEGATIVE_TEST
        /* Only T12 builds this deliberately faulty version. */
        mutex_unlock(&dev->lock);
#endif
        if (ret)
            return ret;
    }

    n = count;
    if (n > available)
        n = available;

    first = min(n, capacity - dev->head);
    not_copied = copy_to_user(buf, dev->device_buffer + dev->head, first);
    if (not_copied == 0 && n > first)
        not_copied = copy_to_user(buf + first, dev->device_buffer, n - first);

    /* Consume bytes only after both copies have succeeded. */
    if (not_copied != 0) {
        mutex_unlock(&dev->lock);
        return -EFAULT;
    }

    copied = n;
    dev->head = (dev->head + copied) % capacity;
    WRITE_ONCE(dev->data_size, dev->data_size - copied);
    mutex_unlock(&dev->lock);
    wake_up_interruptible(&dev->write_queue);

    return copied;
}

static __poll_t sbpipe_poll(struct file *filp, poll_table *wait)
{
    struct sbpipe_device *dev = filp->private_data;
    __poll_t mask = 0;

    poll_wait(filp, &dev->read_queue, wait);
    poll_wait(filp, &dev->write_queue, wait);

    mutex_lock(&dev->lock);
    if ((filp->f_mode & FMODE_READ) && dev->data_size > 0)
        mask |= EPOLLIN | EPOLLRDNORM;
    if ((filp->f_mode & FMODE_WRITE) && dev->data_size < capacity)
        mask |= EPOLLOUT | EPOLLWRNORM;
    if ((filp->f_mode & FMODE_READ) && dev->writers == 0)
        mask |= EPOLLHUP;
    mutex_unlock(&dev->lock);

    return mask;
}

static const struct file_operations sbpipe_fops = {
    .owner   = THIS_MODULE,
    .open    = sbpipe_open,
    .release = sbpipe_release,
    .write   = sbpipe_write,
    .read    = sbpipe_read,
    .poll    = sbpipe_poll,
};

static int sbpipe_add_device(unsigned int i)
{
    struct sbpipe_device *dev = &devices[i];
    struct device *node;
    int ret;

    mutex_init(&dev->lock);
    init_waitqueue_head(&dev->read_queue);
    init_waitqueue_head(&dev->write_queue);

    dev->device_buffer = kvmalloc(capacity, GFP_KERNEL);
    dev->temp = kvmalloc(capacity, GFP_KERNEL);
    if (!dev->device_buffer || !dev->temp) {
        ret = -ENOMEM;
        goto free_buffers;
    }

    cdev_init(&dev->cdev, &sbpipe_fops);
    dev->cdev.owner = THIS_MODULE;
    ret = cdev_add(&dev->cdev, first_device + i, 1);
    if (ret < 0)
        goto free_buffers;

    node = device_create(sbpipe_class, NULL, first_device + i,
                         NULL, DEVICE_NAME "%u", i);
    if (IS_ERR(node)) {
        ret = PTR_ERR(node);
        cdev_del(&dev->cdev);
        goto free_buffers;
    }

    return 0;

free_buffers:
    kvfree(dev->temp);
    kvfree(dev->device_buffer);
    return ret;
}

static void sbpipe_remove_device(unsigned int i)
{
    struct sbpipe_device *dev = &devices[i];

    device_destroy(sbpipe_class, first_device + i);
    cdev_del(&dev->cdev);
    kvfree(dev->temp);
    kvfree(dev->device_buffer);
}

static int __init sbpipe_init(void)
{
    unsigned int i;
    int ret;

    if (capacity < ATOMIC_WRITE_SIZE)
        return -EINVAL;

    ret = alloc_chrdev_region(&first_device, 0, DEVICE_COUNT, DEVICE_NAME);
    if (ret < 0) {
        pr_err("sbpipe: registration failed: %d\n", ret);
        return ret;
    }

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 4, 0)
    sbpipe_class = class_create(THIS_MODULE, DEVICE_NAME);
#else
    sbpipe_class = class_create(DEVICE_NAME);
#endif
    if (IS_ERR(sbpipe_class)) {
        ret = PTR_ERR(sbpipe_class);
        goto unregister;
    }

    for (i = 0; i < DEVICE_COUNT; i++) {
        ret = sbpipe_add_device(i);
        if (ret < 0)
            goto remove_devices;
    }

    smp_store_release(&sbpipe_ready, true);
    pr_info("sbpipe: ready major=%u devices=%u capacity=%u\n",
            MAJOR(first_device), (unsigned int)DEVICE_COUNT, capacity);
    return 0;

remove_devices:
    while (i > 0)
        sbpipe_remove_device(--i);
    class_destroy(sbpipe_class);
unregister:
    unregister_chrdev_region(first_device, DEVICE_COUNT);
    return ret;
}

static void __exit sbpipe_exit(void)
{
    unsigned int i = DEVICE_COUNT;

    while (i > 0)
        sbpipe_remove_device(--i);
    class_destroy(sbpipe_class);
    unregister_chrdev_region(first_device, DEVICE_COUNT);

    pr_info("sbpipe: removed\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Duy Nguyen");
MODULE_DESCRIPTION("sbpipe - Two independent FIFO character devices");
