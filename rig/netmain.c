#include "net_core.h"
#include <stdio.h>
#include <unistd.h>
static void say(const char*m){puts(m);fflush(stdout);}
int main(int c,char**v){printf("start %d\n",net_start(v[1],say));fflush(stdout);for(;;)pause();}
