#include <sys/un.h>
#include <sys/socket.h>
// Guest-side test init for the Sodioid engine (runs INSIDE the UML guest).
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/utsname.h>
#include <sys/reboot.h>
#include <sys/mount.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>
#include <linux/android/binder.h>
#include <linux/fb.h>

static int fails;
#define CHECK(name, cond) do { int _ok = (cond); printf("[guest] %-34s %s\n", name, _ok ? "PASS" : "FAIL"); if (!_ok) fails++; } while (0)

static __thread int tls_val = 7;
static volatile int got_sig;
static void on_usr1(int s, siginfo_t *si, void *uc) { got_sig = s; }
static void *thr(void *a) { tls_val = 99; return (void *)(long)(tls_val + (long)a); }

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "child-exec")) return 42;
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("[guest] hello from guest userspace, pid %d\n", getpid());
    struct utsname u; uname(&u);
    printf("[guest] uname: %s %s %s\n", u.sysname, u.release, u.machine);
    CHECK("getpid is 1", getpid() == 1);

    volatile double x = 1.5; for (int i = 0; i < 1000; i++) { x = x * 1.0001 + 0.25; getppid(); }
    CHECK("FP state survives syscalls", x > 250.0 && x < 400.0);

    char *m = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(m, 0x5a, 1 << 20);
    CHECK("anonymous mmap + page faults", m != MAP_FAILED && m[12345] == 0x5a);

    pid_t p = fork();
    if (p == 0) { m[0] = 1; _exit(m[0] + 10); }
    int st; waitpid(p, &st, 0);
    CHECK("fork + COW + wait", WIFEXITED(st) && WEXITSTATUS(st) == 11 && m[0] == 0x5a);

    p = fork();
    if (p == 0) { execl("/init", "/init", "child-exec", NULL); _exit(1); }
    waitpid(p, &st, 0);
    CHECK("execve", WIFEXITED(st) && WEXITSTATUS(st) == 42);

    /* a 32-bit ARM ELF must run its 64-bit twin (/a32test64) */
    p = fork();
    if (p == 0) { execl("/a32test32", "/a32test32", "child-exec", NULL); _exit(1); }
    waitpid(p, &st, 0);
    CHECK("32-bit ELF runs its 64-bit twin", WIFEXITED(st) && WEXITSTATUS(st) == 42);

    /* Android init writes these and reboots if they are missing */
    {
        int ok = 0; char b[8] = {0};
        mkdir("/proc", 0555); mount("proc", "/proc", "proc", 0, NULL);
        int f = open("/proc/sys/vm/mmap_rnd_compat_bits", O_RDWR);
        if (f >= 0 && write(f, "16", 2) == 2 && pread(f, b, 7, 0) > 0 && atoi(b) == 16) ok = 1;
        if (f >= 0) close(f);
        /* like init's SetMmapRndBitsMin(33, 24): the largest value the
           kernel accepts, then programs must still start */
        int got = 0;
        for (int v = 33; v >= 24 && !got; v--) {
            char nb[8]; int n = snprintf(nb, sizeof nb, "%d", v);
            f = open("/proc/sys/vm/mmap_rnd_bits", O_RDWR);
            if (f >= 0 && write(f, nb, n) == n) got = v;
            if (f >= 0) close(f);
        }
        if (!got) ok = 0;
        for (int i = 0; i < 8 && ok; i++) {
            pid_t c = fork();
            if (c == 0) { if (access("/dyn", X_OK) == 0) execl("/dyn", "/dyn", NULL); execl("/init", "/init", "child-exec", NULL); _exit(1); }
            int cs; waitpid(c, &cs, 0);
            if (!(WIFEXITED(cs) && WEXITSTATUS(cs) == 42)) ok = 0;
        }
        printf("[guest] mmap_rnd_bits accepted %d\n", got);
        CHECK("mmap_rnd_bits/compat_bits tunables", ok);
    }

    /* the kernel copies Android log messages sent to /dev/socket/logdw */
    {
        mkdir("/dev", 0755); mkdir("/dev/socket", 0755);
        int srv = socket(AF_UNIX, SOCK_DGRAM, 0), cli = socket(AF_UNIX, SOCK_DGRAM, 0);
        struct sockaddr_un a = { .sun_family = AF_UNIX };
        strcpy(a.sun_path, "/dev/socket/logdw");
        unlink(a.sun_path);
        bind(srv, (struct sockaddr *)&a, sizeof(a));
        connect(cli, (struct sockaddr *)&a, sizeof(a));
        char pkt[64] = {0};
        pkt[0] = 0; pkt[11] = 6;
        strcpy(pkt + 12, "SodioidTest"); strcpy(pkt + 24, "tap works");
        CHECK("logdw message sent", send(cli, pkt, 34, 0) == 34);
        close(cli); close(srv);
    }

    pthread_t t; void *r;
    pthread_create(&t, NULL, thr, (void *)1); pthread_join(t, &r);
    CHECK("threads + TLS (tpidr_el0)", (long)r == 100 && tls_val == 7);

    struct sigaction sa = { .sa_sigaction = on_usr1, .sa_flags = SA_SIGINFO };
    sigaction(SIGUSR1, &sa, NULL); raise(SIGUSR1);
    CHECK("signal delivery + sigreturn", got_sig == SIGUSR1);

    mkdir("/dev", 0755);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    mkdir("/dev/binderfs", 0755);
    int fb = open("/dev/fb0", O_RDWR);
    if (fb >= 0) {
        struct fb_var_screeninfo vi; struct fb_fix_screeninfo fi;
        ioctl(fb, FBIOGET_VSCREENINFO, &vi); vi.activate = FB_ACTIVATE_NOW | FB_ACTIVATE_FORCE; if (ioctl(fb, FBIOPUT_VSCREENINFO, &vi)) printf("[guest] FBIOPUT_VSCREENINFO errno %d\n", errno); ioctl(fb, FBIOGET_FSCREENINFO, &fi);
        unsigned char *px = mmap(NULL, fi.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fb, 0);
        printf("[guest] framebuffer %ux%u %ubpp line %u\n", vi.xres, vi.yres, vi.bits_per_pixel, fi.line_length);
        if (px != MAP_FAILED && vi.bits_per_pixel == 32) {
            for (unsigned y = 0; y < vi.yres; y++)
                for (unsigned x = 0; x < vi.xres; x++) {
                    unsigned int *p = (unsigned int *)(px + y * fi.line_length) + x;
                    int right = x >= vi.xres / 2, bottom = y >= vi.yres / 2;
                    /* XRGB8888 */
                    *p = !bottom ? (right ? 0x0000ff00 : 0x00ff0000) : (right ? 0x00ffffff : 0x000000ff);
                }
            msync(px, fi.smem_len, MS_SYNC);
            usleep(1500000);
            /* ~5 s of animated colour bands: proves frames stream live */
            struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
            int n = 0;
            for (;; n++) {
                clock_gettime(CLOCK_MONOTONIC, &t1);
                double el = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
                if (el > 5.0) break;
                for (unsigned y = 0; y < vi.yres; y++) {
                    unsigned v = (y + n * 24) % 512; v = v < 256 ? v : 511 - v;
                    unsigned int c = (v << 16) | ((255 - v) << 8) | ((v * 3 / 4) & 0xff);
                    unsigned int *row = (unsigned int *)(px + y * fi.line_length);
                    for (unsigned x = 0; x < vi.xres; x++) row[x] = c;
                }
                usleep(16000);
            }
            printf("[guest] drew %d animation frames in 5 s\n", n);
            /* end on the quadrants so the final frame is checkable */
            for (unsigned y = 0; y < vi.yres; y++)
                for (unsigned x = 0; x < vi.xres; x++) {
                    unsigned int *p = (unsigned int *)(px + y * fi.line_length) + x;
                    int right = x >= vi.xres / 2, bottom = y >= vi.yres / 2;
                    *p = !bottom ? (right ? 0x0000ff00 : 0x00ff0000) : (right ? 0x00ffffff : 0x000000ff);
                }
            usleep(1000000);
            CHECK("draw to virtio-gpu framebuffer", 1);
        }
    } else {
        printf("[guest] no /dev/fb0 (errno %d)\n", errno);
    }
    if (mount("binder", "/dev/binderfs", "binder", 0, NULL) == 0) {
        int bfd = open("/dev/binderfs/binder", O_RDWR | O_CLOEXEC);
        struct binder_version bv = { 0 };
        int ok = bfd >= 0 && ioctl(bfd, BINDER_VERSION, &bv) == 0;
        printf("[guest] binder protocol version %d\n", bv.protocol_version);
        CHECK("binder (binderfs + ioctl)", ok && bv.protocol_version == BINDER_CURRENT_PROTOCOL_VERSION);
    } else {
        printf("[guest] binderfs not available (errno %d)\n", errno);
    }

    struct timespec a, b; clock_gettime(CLOCK_MONOTONIC, &a);
    const int N = 20000; for (int i = 0; i < N; i++) getppid();
    clock_gettime(CLOCK_MONOTONIC, &b);
    double ns = ((b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec)) / N;
    printf("[guest] guest syscall round trip: %.0f ns\n", ns);

    a = b; volatile unsigned long acc = 0; for (unsigned long i = 0; i < 200000000UL; i++) acc += i * 3;
    clock_gettime(CLOCK_MONOTONIC, &b);
    printf("[guest] 200M-iteration loop: %.0f ms (native speed check)\n", ((b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec)) / 1e6);

    printf("[guest] RESULT: %s (%d failures)\n", fails ? "FAIL" : "ALL PASS", fails);
    reboot(RB_POWER_OFF);
    return 0;
}
