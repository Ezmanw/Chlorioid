/* Fast writes to a BPF hash map that allocates as it goes (what Android's ConnectivityService does) */
#include <linux/bpf.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
static long bpf(int c, union bpf_attr *a){ return syscall(__NR_bpf, c, a, sizeof *a); }
int main(void){
	static char val[4096]; int sizes[]={8,128,512,1024,2048,3000}, bad=0;
	for (unsigned s=0;s<sizeof sizes/sizeof *sizes;s++) for (int round=0;round<20;round++){
		union bpf_attr a; memset(&a,0,sizeof a);
		a.map_type=BPF_MAP_TYPE_HASH; a.key_size=4; a.value_size=sizes[s]; a.max_entries=1000; a.map_flags=BPF_F_NO_PREALLOC;
		int fd=bpf(BPF_MAP_CREATE,&a), i; if (fd<0){ printf("[bpf] create: %s\n",strerror(errno)); return 1; }
		for (i=0;i<600;i++){ memset(&a,0,sizeof a); a.map_fd=fd; a.key=(unsigned long)&i; a.value=(unsigned long)val;
			if (bpf(BPF_MAP_UPDATE_ELEM,&a)) break; }
		if (i<600){ if (!round||bad<6) printf("[bpf] value %d: write %d failed: %s\n",sizes[s],i,strerror(errno)); bad++; }
		close(fd);
	}
	printf("[bpf] %s (%d of 120 rounds failed)\n", bad?"FAIL":"PASS", bad); return !!bad;
}
