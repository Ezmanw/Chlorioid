/* What a sandbox's SIGSYS handler sees, and that its answer reaches the caller */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
static volatile long a[6], nr, arch;
static void h(int s, siginfo_t *i, void *c) { ucontext_t *u = c; for (int k = 0; k < 6; k++) a[k] = u->uc_mcontext.regs[k]; nr = u->uc_mcontext.regs[8]; arch = i->si_arch; u->uc_mcontext.regs[0] = 4242; }
int main(void) {
	struct sock_filter f[] = { BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)), BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getpriority, 0, 1), BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP), BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW) };
	struct sock_fprog p = { 4, f };
	struct sigaction s = { .sa_sigaction = h, .sa_flags = SA_SIGINFO | SA_NODEFER };
	sigaction(SIGSYS, &s, 0); prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0); prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &p);
	long r = syscall(SYS_getpriority, 11, 22, 33, 44, 55, 66);
	int ok = a[0] == 11 && a[1] == 22 && a[5] == 66 && nr == SYS_getpriority && arch == AUDIT_ARCH_AARCH64 && r == 4242;
	printf("%s sandbox: args %ld %ld .. %ld nr %ld answer %ld\n", ok ? "PASS" : "FAIL", a[0], a[1], a[5], nr, r);
	return !ok; }
