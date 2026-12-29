#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <limits.h>
int main(int argc, char **argv){
 char exe[PATH_MAX], resolved[PATH_MAX],lib[PATH_MAX],bin[PATH_MAX];
 uint32_t n=sizeof(exe);
 if(_NSGetExecutablePath(exe,&n)||!realpath(exe,resolved))return 125;
 char *end=strrchr(resolved,'/'); if(!end)return 125; *end=0;
 if(snprintf(lib,sizeof lib,"%s/lib/tcl8.6",resolved)>=sizeof lib ||
    snprintf(bin,sizeof bin,"%s/yosys-core",resolved)>=sizeof bin ||
    setenv("TCL_LIBRARY",lib,1))return 125;
 argv[0]=bin;
 execv(bin,argv);perror("yosys-core"); return 126;
}
