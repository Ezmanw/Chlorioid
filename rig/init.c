// Test-VM init: mounts basics, then runs /linux (the UML kernel) as an
// unprivileged uid like an Android app would, and powers off when it exits.
#define _GNU_SOURCE
#include <stdio.h>
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/prctl.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <linux/audit.h>
#include <stddef.h>
#include <poll.h>
#include "android_allow.h"

/* Emulate Android's app seccomp policy; report (instead of kill) violations. */
static int android_filter(int trap) {
    int n = sizeof android_app_allowed / sizeof android_app_allowed[0];
    struct sock_filter f[512]; int k = 0;
    f[k++] = (struct sock_filter)BPF_STMT(BPF_LD|BPF_W|BPF_ABS, offsetof(struct seccomp_data, nr));
    for (int i = 0; i < n; i++)
        f[k++] = (struct sock_filter)BPF_JUMP(BPF_JMP|BPF_JEQ|BPF_K, android_app_allowed[i], n - i, 0);
    f[k++] = (struct sock_filter)BPF_STMT(BPF_RET|BPF_K, trap ? SECCOMP_RET_TRAP : SECCOMP_RET_USER_NOTIF);
    f[k++] = (struct sock_filter)BPF_STMT(BPF_RET|BPF_K, SECCOMP_RET_ALLOW);
    struct sock_fprog prog = { k, f };
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    return syscall(__NR_seccomp, SECCOMP_SET_MODE_FILTER, trap ? 0 : SECCOMP_FILTER_FLAG_NEW_LISTENER, &prog);
}
int main(void) {
    mount("proc", "/proc", "proc", 0, 0);
    mount("sys", "/sys", "sysfs", 0, 0);
    mount("dev", "/dev", "devtmpfs", 0, 0);
    mkdir("/tmp", 01777); mount("tmp", "/tmp", "tmpfs", 0, 0); chmod("/tmp", 01777);
    mkdir("/dev/shm", 01777); mount("shm", "/dev/shm", "tmpfs", 0, 0); chmod("/dev/shm", 01777);
    char cmd[4096] = {0};
    int fd = open("/proc/cmdline", O_RDONLY);
    read(fd, cmd, sizeof cmd - 1); close(fd);
    char *args = strstr(cmd, " -- ");
    char *argv[64]; int n = 0;
    argv[n++] = "/linux";
    if (args) { args += 4; for (char *t = strtok(args, " \n"); t && n < 63; t = strtok(NULL, " \n")) argv[n++] = t; }
    argv[n] = NULL;
    printf("[rig] starting UML:"); for (int i = 0; i < n; i++) printf(" %s", argv[i]); printf("\n"); fflush(stdout);
    int android = strstr(cmd, "android=") != NULL; int trap = strstr(cmd, "android=trap") != NULL;
    int gpu = strstr(cmd, "gpu=1") != NULL;
    pid_t gpid = -1;
    if (gpu) {
        gpid = fork();
        if (gpid == 0) {
            setgid(10000); setuid(10000);
            setenv("SODIOID_GPU_TRACE", "1", 1); execl("/sodioid-gpu", "sodioid-gpu", "/tmp/gpu.sock", "720", "1280", "/tmp", NULL);
            _exit(127);
        }
        for (int i = 0; i < 50 && access("/tmp/gpu.sock", F_OK); i++) usleep(20000);
        printf("[rig] gpu backend started\n"); fflush(stdout);
    }
    int usepipe = strstr(cmd, "pipe=1") != NULL;
    int inp[2], outp[2];
    if (usepipe) { pipe(inp); pipe(outp); }
    pid_t p = fork();
    if (p == 0 && android) {
        setgid(10000); setuid(10000);
        int lfd = android_filter(trap);
        if (trap) { printf("[rig] Android app seccomp policy (exact: SIGSYS)\n"); fflush(stdout); char *envp[] = {"TMPDIR=/tmp", "HOME=/tmp", NULL}; execve("/linux", argv, envp); _exit(127); }
        printf("[rig] Android app seccomp policy emulated (listener %d)\n", lfd); fflush(stdout);
        pid_t k = fork();
        if (k == 0) { char *envp[] = {"TMPDIR=/tmp", "HOME=/tmp", NULL}; execve("/linux", argv, envp); _exit(127); }
        for (;;) {
            struct pollfd pf = { lfd, POLLIN, 0 };
            int st2; if (waitpid(k, &st2, WNOHANG) == k) _exit(WIFEXITED(st2) ? WEXITSTATUS(st2) : 128 + WTERMSIG(st2));
            if (poll(&pf, 1, 200) <= 0) continue;
            struct seccomp_notif req; struct seccomp_notif_resp resp;
            memset(&req, 0, sizeof req);
            if (ioctl(lfd, SECCOMP_IOCTL_NOTIF_RECV, &req) < 0) continue;
            printf("[android-seccomp] WOULD KILL: pid %d syscall %d (%s)\n", req.pid, req.data.nr, sys_name(req.data.nr)); fflush(stdout);
            memset(&resp, 0, sizeof resp); resp.id = req.id; resp.error = -ENOSYS;
            ioctl(lfd, SECCOMP_IOCTL_NOTIF_SEND, &resp);
        }
    }
    if (p == 0) {
        setgid(10000); setuid(10000);
        if (usepipe) { dup2(inp[0], 0); dup2(outp[1], 1); dup2(outp[1], 2); close(inp[1]); close(outp[0]); }
        char *envp[] = {"TMPDIR=/tmp", "HOME=/tmp", NULL};
        execve("/linux", argv, envp);
        perror("exec /linux"); _exit(127);
    }
    if (strstr(cmd, "where=1")) { usleep(150000); kill(p, SIGPWR); }
    if (usepipe) {
        close(inp[0]); close(outp[1]);
        char b[4096]; ssize_t n;
        while ((n = read(outp[0], b, sizeof b)) > 0) write(1, b, n);
    }
    int st; waitpid(p, &st, 0);
    if (gpu) {
        usleep(300000);
        FILE *f = fopen("/tmp/frame.ppm", "rb");
        if (!f) printf("[rig] no frame received\n");
        else {
            unsigned w, h, m; fscanf(f, "P6 %u %u %u", &w, &h, &m); fgetc(f);
            unsigned char *img = malloc((size_t)w * h * 3); fread(img, 1, (size_t)w * h * 3, f); fclose(f);
            const char *names[] = {"top-left", "top-right", "bottom-left", "bottom-right"};
            unsigned pts[4][2] = {{w/4, h/4}, {3*w/4, h/4}, {w/4, 3*h/4}, {3*w/4, 3*h/4}};
            printf("[rig] frame %ux%u received\n", w, h);
            for (int i = 0; i < 4; i++) { unsigned char *q = img + ((size_t)pts[i][1] * w + pts[i][0]) * 3;
                printf("[rig]   %-12s rgb(%u,%u,%u)\n", names[i], q[0], q[1], q[2]); }
        }
        if (gpid > 0) kill(gpid, SIGTERM);
    }
    printf("[rig] UML exited: %s %d\n", WIFEXITED(st) ? "status" : "signal", WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
    fflush(stdout); sync();
    reboot(RB_POWER_OFF);
    return 0;
}
