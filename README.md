# sbpipe

## 1. Biên dịch trên WSL

Sử dụng kernel Linux 5.15.163-edu. Tạo một directory mới (Ví dụ: mkdir Project).

cd ~
cd Project
make CC=gcc-12 KERNEL_ARGS=LOCALVERSION=-edu
KERNEL_ARGS="CC=gcc-12 LOCALVERSION=-edu" bash run-all.sh pack

Thành công nếu log thông báo "Ready to transfer: /home/user/Project/sbpipe-guest.tar.gz"

## 2. Chuyển file sang QEMU

Khởi động QEMU, sau đó chạy trên PowerShell.

scp -P 2222 '\\wsl$\Ubuntu\home\user\Project\sbpipe-guest.tar.gz' student@localhost:~/

## 3. Nạp và gỡ module trên QEMU

mkdir sbpipe-run1
cd sbpipe-run1
tar -xzf ~/sbpipe-guest.tar.gz
sudo insmod sbpipe.ko
ls -l /dev/sbpipe*
sudo rmmod sbpipe

## 4. Chạy bộ kiểm thử

sudo bash run-all.sh guest

Script tự động nạp, kiểm thử và gỡ module. Kết quả được lưu trong thư mục `results/`.

Bộ kiểm thử hoàn thành thành công khi `suite_exit=0`.