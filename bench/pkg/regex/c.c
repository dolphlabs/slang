#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>
#include <regex.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec/1e9;}
int main(void){
  const char *pat="^(GET|POST|PUT) (/[a-z0-9/_-]*) HTTP/1\\.([01])$";
  const char *s="GET /api/v1/users HTTP/1.1"; int n=200000, hits=0;
  regex_t re; regcomp(&re,pat,REG_EXTENDED); regmatch_t m[4];
  for(int r=0;r<3;r++){double t=now(); for(int i=0;i<n;i++) hits+=regexec(&re,s,4,m,0)==0; printf("posix/sec %.0f\n",n/(now()-t));}
  int err; PCRE2_SIZE off;
  pcre2_code *pc=pcre2_compile((PCRE2_SPTR)pat,PCRE2_ZERO_TERMINATED,0,&err,&off,NULL);
  pcre2_match_data *md=pcre2_match_data_create_from_pattern(pc,NULL); size_t L=strlen(s);
  for(int r=0;r<3;r++){double t=now(); for(int i=0;i<n;i++) hits+=pcre2_match(pc,(PCRE2_SPTR)s,L,0,0,md,NULL)>0; printf("pcre2/sec %.0f\n",n/(now()-t));}
  pcre2_jit_compile(pc,PCRE2_JIT_COMPLETE);
  for(int r=0;r<3;r++){double t=now(); for(int i=0;i<n;i++) hits+=pcre2_match(pc,(PCRE2_SPTR)s,L,0,0,md,NULL)>0; printf("pcre2-jit/sec %.0f\n",n/(now()-t));}
  pcre2_code *ev=pcre2_compile((PCRE2_SPTR)"(a+)+$",PCRE2_ZERO_TERMINATED,0,&err,&off,NULL);
  pcre2_match_data *md2=pcre2_match_data_create_from_pattern(ev,NULL);
  char h[64]; memset(h,'a',30); h[30]='!'; h[31]=0;
  double t=now(); int rc=pcre2_match(ev,(PCRE2_SPTR)h,31,0,0,md2,NULL); printf("pcre2 hostile %.3fs rc=%d\n",now()-t,rc);
  pcre2_jit_compile(ev,PCRE2_JIT_COMPLETE);
  t=now(); rc=pcre2_match(ev,(PCRE2_SPTR)h,31,0,0,md2,NULL); printf("pcre2-jit hostile %.3fs rc=%d\n",now()-t,rc);
  return hits==0;
}
