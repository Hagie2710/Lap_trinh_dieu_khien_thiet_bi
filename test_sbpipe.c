#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <regex.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d %s (errno=%d %s)\n", \
    __FILE__, __LINE__, #x, errno, strerror(errno)); exit(1); } } while (0)
#define ERR(x,e) do { errno=0; CHECK((x)==-1 && errno==(e)); } while (0)
static const char *node[] = {"/dev/sbpipe0", "/dev/sbpipe1"};
static unsigned char *src, *dst;
static size_t cap;

static int fd_for(int minor, int flags)
{
    int fd = open(node[minor], flags);
    CHECK(fd >= 0);
    return fd;
}

static short ready(int fd, short mask, int timeout_ms)
{
    struct pollfd p = {.fd = fd, .events = mask};
    CHECK(poll(&p, 1, timeout_ms) >= 0);
    return p.revents;
}

static void finish(pid_t pid)
{
    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* glibc implements poll() with ppoll on AArch64. */
static bool matches_syscall(long nr, long expected)
{
#ifdef SYS_poll
    if (expected == SYS_ppoll && nr == SYS_poll)
        return true;
#endif
    return nr == expected;
}
static void sleeping(pid_t pid, long call)
{
    char path[96], line[512], *end;
    for (int i = 0; i < 500; i++) {
        snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
        FILE *f = fopen(path, "r");
        CHECK(f && fgets(line, sizeof(line), f));
        fclose(f);
        end = strrchr(line, ')');
        CHECK(end && end[2] != 'Z');
        if (end[2] == 'S' || end[2] == 'D') {
            long nr;
            snprintf(path, sizeof(path), "/proc/%ld/syscall", (long)pid);
            f = fopen(path, "r"); CHECK(f);
            int got = fscanf(f, "%ld", &nr);
            fclose(f);
            if (got == 1 && matches_syscall(nr, call)) return;
        }
        usleep(10000);
    }
    CHECK(!"child did not block");
}

/* Parent failure must not strand a child blocked in the device. */
static pid_t spawn_child(void)
{
    pid_t parent = getpid();
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(prctl(PR_SET_PDEATHSIG, SIGKILL) == 0);
        if (getppid() != parent) _exit(1);
    }
    return child;
}

static void fifo(void)
{
    int f = fd_for(0, O_RDWR | O_NONBLOCK);
    ERR(lseek(f, 0, SEEK_SET), ESPIPE);
    CHECK(read(f, dst, 0) == 0 && write(f, src, 0) == 0);
    CHECK(write(f, src, cap + 7) == (ssize_t)cap);
    CHECK(read(f, dst, cap - 17) == (ssize_t)cap - 17);
    CHECK(!memcmp(dst, src, cap - 17));
    CHECK(write(f, src, cap) == (ssize_t)cap - 17);
    CHECK(read(f, dst, cap + 3) == (ssize_t)cap);
    CHECK(!memcmp(dst, src + cap - 17, 17));
    CHECK(!memcmp(dst + 17, src, cap - 17));
    ERR(read(f, dst, 1), EAGAIN);
    /* A 65-byte request can commit just one byte, even in nonblocking mode. */
    CHECK(write(f, src, cap - 1) == (ssize_t)cap - 1);
    ERR(write(f, src, 64), EAGAIN);
    unsigned char long_write[65] = {'X'};
    CHECK(write(f, long_write, sizeof(long_write)) == 1);
    CHECK(read(f, dst, cap) == (ssize_t)cap);
    CHECK(!memcmp(src, dst, cap - 1) && dst[cap - 1] == 'X');
    close(f);
}

static void isolation(void)
{
    int a = fd_for(0, O_RDWR | O_NONBLOCK), b = fd_for(1, O_RDWR | O_NONBLOCK);
    CHECK(write(a, src, cap) == (ssize_t)cap);
    ERR(read(b, dst, 1), EAGAIN);
    CHECK(write(b, "B", 1) == 1);
    ERR(write(a, "A", 1), EAGAIN);
    CHECK(read(b, dst, 1) == 1 && dst[0] == 'B');
    CHECK(read(a, dst, cap) == (ssize_t)cap && !memcmp(dst, src, cap));
    close(a); close(b);
}

static void atomic_boundary(void)
{
    int f = fd_for(0, O_RDWR | O_NONBLOCK);
    for (size_t n = 1; n <= 64; n++) {
        size_t fill = cap - n + 1;
        CHECK(write(f, src, fill) == (ssize_t)fill);
        ERR(write(f, src, n), EAGAIN);
        CHECK(read(f, dst, 1) == 1);
        CHECK(write(f, src, n) == (ssize_t)n);
        CHECK(read(f, dst, cap) == (ssize_t)cap);
        CHECK(!memcmp(src + 1, dst, fill - 1));
        CHECK(!memcmp(src, dst + fill - 1, n));
    }
    close(f);
}

static void blocked_read(void)
{
    int f = fd_for(0, O_RDWR);
    pid_t r = spawn_child();
    if (!r) { CHECK(read(f, dst, 1) == 1 && *dst == 'R'); _exit(0); }
    sleeping(r, SYS_read);
    pid_t w = spawn_child();
    if (!w) { CHECK(write(f, "R", 1) == 1); _exit(0); }
    int st;
    for (int i = 0; i < 300; i++) {
        pid_t done = waitpid(r, &st, WNOHANG);
        CHECK(done >= 0);
        if (done) {
            CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
            finish(w); close(f); return;
        }
        usleep(10000);
    }
    kill(r, SIGKILL); kill(w, SIGKILL);
    waitpid(r, NULL, 0); waitpid(w, NULL, 0);
    fprintf(stderr, "FAIL T04 reader/writer made no progress in 3 s\n");
    exit(42);
}

static void blocked_write(void)
{
    int f = fd_for(0, O_RDWR);
    CHECK(write(f, src, cap) == (ssize_t)cap);
    pid_t w = spawn_child();
    if (!w) { CHECK(write(f, src, 64) == 64); _exit(0); }
    sleeping(w, SYS_write);
    CHECK(read(f, dst, 63) == 63 && !memcmp(dst, src, 63));
    usleep(50000);
    CHECK(waitpid(w, NULL, WNOHANG) == 0);
    CHECK(read(f, dst, 1) == 1 && dst[0] == src[63]);
    finish(w);
    CHECK(read(f, dst, cap) == (ssize_t)cap);
    CHECK(!memcmp(dst, src + 64, cap - 64) && !memcmp(dst + cap - 64, src, 64));
    close(f);
}

static void eof(void)
{
    int rd = fd_for(0, O_RDONLY), wr = fd_for(0, O_WRONLY);
    int wr2 = fd_for(0, O_WRONLY), alias = dup(wr);
    CHECK(alias >= 0);
    CHECK(write(wr, "x", 1) == 1);
    close(wr); close(wr2);
    CHECK(read(rd, dst, 1) == 1 && *dst == 'x');
    pid_t child = spawn_child();
    if (!child) {
        close(alias);
        CHECK(read(rd, dst, 1) == 0); _exit(0);
    }
    sleeping(child, SYS_read); close(alias); finish(child);
    CHECK(fcntl(rd, F_SETFL, O_NONBLOCK) == 0);
    CHECK(read(rd, dst, 1) == 0);
    wr = fd_for(0, O_WRONLY);
    CHECK(write(wr, "ab", 2) == 2);
    close(wr);
    CHECK(read(rd, dst, 9) == 2 && !memcmp(dst, "ab", 2));
    CHECK(read(rd, dst, 1) == 0); close(rd);
}

static volatile sig_atomic_t signalled;
static void handler(int sig) { signalled = sig; }

static void signals(void)
{
    int f = fd_for(0, O_RDWR);
    struct sigaction sa = {.sa_handler = handler};
    sigemptyset(&sa.sa_mask); CHECK(sigaction(SIGUSR1, &sa, NULL) == 0);
    for (int writing = 0; writing <= 1; writing++) {
        if (writing) CHECK(write(f, src, cap) == (ssize_t)cap);
        pid_t child = spawn_child();
        if (!child) {
            ssize_t n = writing ? write(f, src, 1) : read(f, dst, 1);
            CHECK(n == -1 && errno == EINTR && signalled == SIGUSR1); _exit(0);
        }
        sleeping(child, writing ? SYS_write : SYS_read); CHECK(kill(child, SIGUSR1) == 0); finish(child);
    }
    CHECK(read(f, dst, cap) == (ssize_t)cap && !memcmp(src, dst, cap));
    /* SA_RESTART distinguishes a restartable sleep from a hard -EINTR. */
    sa.sa_flags = SA_RESTART;
    CHECK(sigaction(SIGUSR1, &sa, NULL) == 0);
    for (int writing = 0; writing <= 1; writing++) {
        if (writing) CHECK(write(f, src, cap) == (ssize_t)cap);
        pid_t child = spawn_child();
        if (!child) {
            ssize_t n = writing ? write(f, "Z", 1) : read(f, dst, 1);
            CHECK(signalled == SIGUSR1 && n == 1);
            if (!writing) CHECK(dst[0] == 'Z');
            _exit(0);
        }
        sleeping(child, writing ? SYS_write : SYS_read);
        CHECK(kill(child, SIGUSR1) == 0);
        usleep(30000);
        sleeping(child, writing ? SYS_write : SYS_read);
        if (writing) CHECK(read(f, dst, 1) == 1 && dst[0] == src[0]);
        else CHECK(write(f, "Z", 1) == 1);
        finish(child);
        if (writing) {
            CHECK(read(f, dst, cap) == (ssize_t)cap);
            CHECK(!memcmp(src + 1, dst, cap - 1) && dst[cap - 1] == 'Z');
        }
    }
    close(f);
}

static void faults(void)
{
    int f = fd_for(0, O_RDWR | O_NONBLOCK);
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    char *p = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED && mprotect(p + page, page, PROT_NONE) == 0);
    /* Advance head to capacity-4; both read fragments must commit together. */
    CHECK(write(f, src, cap - 4) == (ssize_t)cap - 4);
    CHECK(read(f, dst, cap - 4) == (ssize_t)cap - 4);
    CHECK(write(f, "ABCDEFGH", 8) == 8);
    ERR(write(f, p + page, 8), EFAULT);
    ERR(write(f, p + page - 4, 8), EFAULT);
    ERR(read(f, p + page, 8), EFAULT);
    memset(p + page - 4, 0, 4);
    ERR(read(f, p + page - 4, 8), EFAULT);
    CHECK(!memcmp(p + page - 4, "ABCD", 4));
    CHECK(read(f, dst, cap) == 8 && !memcmp(dst, "ABCDEFGH", 8));
    ERR(read(f, dst, 1), EAGAIN);
    CHECK(munmap(p, 2 * page) == 0); close(f);
}

static void polling(void)
{
    int f = fd_for(0, O_RDWR);
    short both = POLLIN | POLLOUT;
    CHECK(ready(f, both, 0) == POLLOUT);
    for (int full = 0; full <= 1; full++) {
        if (full) {
            CHECK(write(f, src, cap) == (ssize_t)cap);
            CHECK(ready(f, both, 0) == POLLIN);
        }
        short expected = full ? POLLOUT : POLLIN;
        pid_t child = spawn_child();
        if (!child) {
            struct timespec start, end;
            CHECK(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
            CHECK(ready(f, expected, 5000) == expected);
            CHECK(clock_gettime(CLOCK_MONOTONIC, &end) == 0);
            long ms = (end.tv_sec - start.tv_sec) * 1000L +
                  (end.tv_nsec - start.tv_nsec) / 1000000L;
            CHECK(ms < 4500);
            _exit(0);
        }
        sleeping(child, SYS_ppoll);
        if (full) CHECK(read(f, dst, 1) == 1);
        else CHECK(write(f, "p", 1) == 1);
        finish(child); CHECK(ready(f, both, 0) == both);
        CHECK(read(f, dst, cap) == (ssize_t)(full ? cap - 1 : 1));
    }
    close(f);
}

enum { PROCESSES = 3, RECORDS = 1024, SIZE = 37 };

static void build_record(unsigned char *bytes, unsigned writer_id, unsigned seq)
{
    bytes[0] = (unsigned char)writer_id;
    bytes[1] = (unsigned char)seq;
    bytes[2] = (unsigned char)(seq >> 8);
    for (unsigned j = 3; j < SIZE; j++)
        bytes[j] = (unsigned char)(seq * 17 + (seq >> 8) * 19 + writer_id * 43 + j * 7);
}

static void receive_records(int fd, unsigned *seen)
{
    unsigned char bytes[SIZE], expected[SIZE];
    unsigned next[PROCESSES] = {0};

    for (unsigned i = 0; i < RECORDS; i++) {
        CHECK(read(fd, bytes, SIZE) == SIZE);
        unsigned id = bytes[0], seq = bytes[1] + 256u * bytes[2];
        CHECK(id < PROCESSES && seq < RECORDS && seq >= next[id]);
        next[id] = seq + 1;
        build_record(expected, id, seq);
        CHECK(!memcmp(bytes, expected, SIZE));
        CHECK(__atomic_fetch_add(&seen[id * RECORDS + seq], 1, __ATOMIC_RELAXED) == 0);
    }
}

/* Each child owns an independently opened file. Only the oracle is shared. */
static void processes(void)
{
    int gate[2], endpoint[2 * PROCESSES];
    pid_t children[2 * PROCESSES];
    size_t length = sizeof(unsigned) * PROCESSES * RECORDS;
    unsigned *seen = mmap(NULL, length, PROT_READ | PROT_WRITE,
                  MAP_ANONYMOUS | MAP_SHARED, -1, 0);
    CHECK(seen != MAP_FAILED && pipe(gate) == 0);
    for (int i = 0; i < 2 * PROCESSES; i++)
        endpoint[i] = fd_for(1, i < PROCESSES ? O_WRONLY : O_RDONLY);

    for (int i = 0; i < 2 * PROCESSES; i++) {
        children[i] = spawn_child();
        if (children[i]) continue;
        for (int j = 0; j < 2 * PROCESSES; j++)
            if (i != j) close(endpoint[j]);
        close(gate[1]);
        char start;
        CHECK(read(gate[0], &start, 1) == 0);
        close(gate[0]);
        if (i < PROCESSES) {
            unsigned char bytes[SIZE];
            for (unsigned seq = 0; seq < RECORDS; seq++) {
                build_record(bytes, (unsigned)i, seq);
                CHECK(write(endpoint[i], bytes, SIZE) == SIZE);
            }
        } else {
            receive_records(endpoint[i], seen);
        }
        close(endpoint[i]);
        _exit(0);
    }
    for (int i = 0; i < 2 * PROCESSES; i++) close(endpoint[i]);
    close(gate[0]);
    close(gate[1]);
    for (int i = 0; i < 2 * PROCESSES; i++) finish(children[i]);
    for (int i = 0; i < PROCESSES * RECORDS; i++)
        CHECK(__atomic_load_n(&seen[i], __ATOMIC_RELAXED) == 1);
    CHECK(munmap(seen, length) == 0);
    int rd = fd_for(1, O_RDONLY | O_NONBLOCK);
    CHECK(read(rd, dst, 1) == 0);
    close(rd);
    printf("processes=3W+3R frames=%d bytes=%d duplicate=0 missing=0\n",
           PROCESSES * RECORDS, SIZE * PROCESSES * RECORDS);
}

enum { WORKERS = 4, FRAME = 64 };
struct worker { unsigned id; int fd; uint64_t total; };
struct seen_map { uint8_t *bits; size_t bytes; uint64_t unique, max; };
static struct seen_map seen[WORKERS];
static pthread_mutex_t guard = PTHREAD_MUTEX_INITIALIZER;
static pthread_barrier_t start_line;
static atomic_bool stopping;
static void die(const char *s) { perror(s); exit(1); }
static void bad(const char *s) { fprintf(stderr, "FAIL %s\n", s); exit(1); }
static void pt(int rc) { if (rc) { errno = rc; die("pthread"); } }

static void frame(unsigned char out[FRAME], unsigned id, uint64_t seq)
{
    uint32_t x = (uint32_t)seq ^ (uint32_t)(seq >> 32) ^ (id + 1) * UINT32_C(2654435761);
    out[0] = (unsigned char)id;
    for (unsigned i = 0; i < 8; i++) out[i+1] = (unsigned char)(seq >> (8*i));
    for (unsigned i = 9; i < FRAME; i++) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        out[i] = (unsigned char)(x ^ i);
    }
}

static void verify(const unsigned char data[FRAME])
{
    uint64_t seq = 0;
    unsigned char expected[FRAME];
    unsigned id = data[0];
    if (id >= WORKERS) bad("invalid writer id");
    for (unsigned i = 0; i < 8; i++) seq |= (uint64_t)data[i+1] << (8*i);
    frame(expected, id, seq);
    if (memcmp(data, expected, FRAME)) bad("mixed/corrupt frame");
    if (seq >= UINT64_C(1) << 32) bad("sequence outside test range");
    size_t byte = (size_t)(seq / 8);
    unsigned bit = 1u << (seq % 8);
    pt(pthread_mutex_lock(&guard));
    struct seen_map *m = &seen[id];
    if (byte >= m->bytes) {
        size_t size = m->bytes ? m->bytes : 128;
        while (size <= byte) size *= 2;
        uint8_t *data_new = realloc(m->bits, size);
        if (!data_new) die("bitmap");
        memset(data_new + m->bytes, 0, size - m->bytes);
        m->bits = data_new; m->bytes = size;
    }
    if (m->bits[byte] & bit) bad("duplicate frame");
    m->bits[byte] |= bit; m->unique++;
    if (seq > m->max) m->max = seq;
    pt(pthread_mutex_unlock(&guard));
}

static void at_start(void)
{
    int rc = pthread_barrier_wait(&start_line);
    if (rc != PTHREAD_BARRIER_SERIAL_THREAD) pt(rc);
}

static void *writer(void *arg)
{
    struct worker *w = arg;
    unsigned char bytes[FRAME];
    at_start();
    do {
        frame(bytes, w->id, w->total);
        if (write(w->fd, bytes, FRAME) != FRAME) bad("short/failed atomic write");
        w->total++;
    } while (!atomic_load(&stopping));
    return NULL;
}

static void *reader(void *arg)
{
    struct worker *r = arg;
    unsigned char bytes[FRAME];
    at_start();
    for (;;) {
        ssize_t n = read(r->fd, bytes, FRAME);
        if (n == 0) return NULL;
        if (n != FRAME) bad("misaligned/failed read");
        verify(bytes); r->total++;
    }
}

static int run_stress(unsigned seconds)
{
    pthread_t writers[WORKERS], readers[WORKERS];
    struct worker w[WORKERS] = {0}, r[WORKERS] = {0};
    struct timespec start, end, delay = {.tv_sec = seconds};
    uint64_t produced = 0, consumed = 0;

    pt(pthread_barrier_init(&start_line, NULL, 2 * WORKERS + 1));
    for (unsigned i = 0; i < WORKERS; i++) {
        w[i].id = i; w[i].fd = fd_for(0, O_WRONLY);
        r[i].id = i; r[i].fd = fd_for(0, O_RDONLY);
        if (w[i].fd < 0 || r[i].fd < 0) die("open");
        pt(pthread_create(&writers[i], NULL, writer, &w[i]));
        pt(pthread_create(&readers[i], NULL, reader, &r[i]));
    }
    at_start();
    if (clock_gettime(CLOCK_MONOTONIC, &start)) die("clock");
    while (nanosleep(&delay, &delay) < 0) if (errno != EINTR) die("nanosleep");
    atomic_store(&stopping, 1);
    for (unsigned i = 0; i < WORKERS; i++) {
        pt(pthread_join(writers[i], NULL));
        close(w[i].fd);
    }
    for (unsigned i = 0; i < WORKERS; i++) {
        pt(pthread_join(readers[i], NULL));
        close(r[i].fd);
    }
    if (clock_gettime(CLOCK_MONOTONIC, &end)) die("clock");
    double elapsed = (double)(end.tv_sec-start.tv_sec)+(end.tv_nsec-start.tv_nsec)/1e9;
    for (unsigned i = 0; i < WORKERS; i++) {
        printf("worker %u wrote=%" PRIu64 " read=%" PRIu64 " unique_from_writer=%" PRIu64 "\n",
               i, w[i].total, r[i].total, seen[i].unique);
        if (!w[i].total || !r[i].total || seen[i].unique != w[i].total ||
            seen[i].max != w[i].total - 1) bad("missing/extra frame or idle worker");
        produced += w[i].total; consumed += r[i].total; free(seen[i].bits);
    }
    if (elapsed < seconds || consumed != produced) bad("duration/count");
    printf("PASS stress backend=%s threads=4W+4R seconds=%.3f frames=%" PRIu64
           " verified_bytes=%" PRIu64 "\n", "sbpipe-device", elapsed, consumed, consumed * FRAME);
    pt(pthread_barrier_destroy(&start_line));
    return 0;
}

/* Record every new kernel message. Report loss, debug diagnostics and warnings. */
static int watch_kernel(const char *token)
{
    static char record[1024 * 1024];
    regex_t alert;
    bool failed = false;
    int fd = open("/dev/kmsg", O_RDONLY);
    CHECK(fd >= 0);
    CHECK(lseek(fd, 0, SEEK_END) >= 0);
    FILE *log = fopen("results/kmsg.raw", "wb");
    CHECK(log != NULL);
    CHECK(regcomp(&alert, "(^|[^[:alnum:]_])(Oops|BUG|WARNING)([^[:alnum:]_]|$)|"
              "kernel panic|sleeping function called from invalid context|"
              "possible circular locking dependency|KASAN:|UBSAN:|KCSAN:",
              REG_ICASE | REG_EXTENDED | REG_NOSUB) == 0);
    int ready_fd = open("results/watch.ready", O_CREAT | O_EXCL | O_WRONLY, 0600);
    CHECK(ready_fd >= 0);
    close(ready_fd);
    for (;;) {
        ssize_t n = read(fd, record, sizeof(record) - 1);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EPIPE) {
            fprintf(stderr, "FAIL /dev/kmsg overrun\n");
            failed = true;
            continue;
        }
        CHECK(n > 0);
        CHECK(fwrite(record, 1, (size_t)n, log) == (size_t)n);
        CHECK(fflush(log) == 0);
        record[n] = 0;
        char *payload = strchr(record, ';');
        CHECK(payload != NULL);
        payload++;
        unsigned long priority = strtoul(record, NULL, 10);
        if (priority < 8 && (priority <= 4 || !regexec(&alert, payload, 0, NULL, 0))) {
            fprintf(stderr, "KERNEL DIAGNOSTIC %s", record);
            failed = true;
        }
        if (strcspn(payload, "\n") == strlen(token) &&
            !strncmp(payload, token, strlen(token))) break;
    }
    CHECK(fclose(log) == 0);
    regfree(&alert);
    close(fd);
    return failed ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "T10")) return run_stress(60);
    if (argc == 3 && !strcmp(argv[1], "watch")) return watch_kernel(argv[2]);
    CHECK(argc == 3);
    cap = strtoul(argv[2], NULL, 10);
    CHECK(cap >= 64 && cap <= 1024 * 1024);
    src = malloc(cap + 8); dst = malloc(cap + 8);
    CHECK(src && dst);
    for (size_t i = 0; i < cap + 8; i++) src[i] = (unsigned char)(i * 19 + i / 13);
    struct { const char *name; void (*fn)(void); } cases[] = {
        {"T01", fifo}, {"T02", isolation}, {"T03", atomic_boundary},
        {"T04", blocked_read}, {"T05", blocked_write}, {"T06", eof},
        {"T07", signals}, {"T08", faults}, {"T09", polling}, {"T15", processes},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        if (!strcmp(argv[1], cases[i].name)) {
            cases[i].fn();
            printf("PASS %s capacity=%zu\n", argv[1], cap);
            free(src); free(dst); return 0;
        }
    return 2;
}
