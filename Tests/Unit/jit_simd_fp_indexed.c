/* Indexed FP multiply and fused multiply-add/subtract: high scalar lanes,
 * high registers, aliases and Q=0. FMLA/FMLS use values whose product only
 * survives with a single rounding (1+2^-12)(1-2^-12) - 1.
 * Also checks paired packed FMUL recovery under register pressure. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <pthread.h>
static int checks, failures;
#define TEST(form,scalar,lane,rd,rn,rm,type,n) do { \
 type a[4]={2,4,8,16}, b[4]={-1,2,-4,8}, got[4]={0}, want[4]={0}; \
 if(rn==rm) memcpy(b,a,sizeof(a)); \
 for(int i=0;i<n;i++) want[i]=a[i]*b[lane]; \
 __asm__ volatile("b 1f\n 1: ldr q" #rn ",[%0]\n ldr q" #rm ",[%1]\n fmul v" #rd "." form ",v" #rn "." form ",v" #rm "." scalar "[" #lane "]\n str q" #rd ",[%2]\n b 2f\n 2:" \
 ::"r"(a),"r"(b),"r"(got):"v26","v27","v31","memory"); \
 ++checks; if(memcmp(got,want,16)) {printf("FAIL %s lane %d dst %d src %d scalar %d\n",form,lane,rd,rn,rm); ++failures;} \
}while(0)
#define TESTF(op,sgn,form,scalar,lane,rd,rn,rm,type,n,fma) do { \
 type a[4]={2,4,(type)1+(type)1/4096,16}, b[4]={-1,(type)1-(type)1/4096,-4,8}, c[4]={0.5,-3,-1,7}, got[4]={0}, want[4]={0}; \
 if(rn==rm) memcpy(b,a,sizeof(a)); \
 if(rd==rm) memcpy(b,c,sizeof(c)); \
 if(rd==rn) memcpy(a,c,sizeof(c)); \
 if(rn==rm && rd==rn) memcpy(b,c,sizeof(c)); \
 for(int i=0;i<n;i++) want[i]=fma(sgn a[i],b[lane],c[i]); \
 __asm__ volatile("b 1f\n 1: ldr q" #rd ",[%3]\n ldr q" #rn ",[%0]\n ldr q" #rm ",[%1]\n ldr q" #rd ",[%3]\n " op " v" #rd "." form ",v" #rn "." form ",v" #rm "." scalar "[" #lane "]\n str q" #rd ",[%2]\n b 2f\n 2:" \
 ::"r"(rd==rn?c:a),"r"(rd==rm?c:b),"r"(got),"r"(c):"v26","v27","v31","memory"); \
 ++checks; if(memcmp(got,want,16)) {printf("FAIL %s %s lane %d dst %d src %d scalar %d\n",op,form,lane,rd,rn,rm); ++failures;} \
}while(0)
#define SF(op,sgn,l) TESTF(op,sgn,"4s","s",l,27,26,31,float,4,fmaf); TESTF(op,sgn,"2s","s",l,27,26,31,float,2,fmaf); \
 TESTF(op,sgn,"4s","s",l,31,26,31,float,4,fmaf); TESTF(op,sgn,"4s","s",l,26,26,31,float,4,fmaf)
#define DF(op,sgn,l) TESTF(op,sgn,"2d","d",l,27,26,31,double,2,fma); TESTF(op,sgn,"2d","d",l,31,26,31,double,2,fma); \
 TESTF(op,sgn,"2d","d",l,26,26,31,double,2,fma)
#define S(l) TEST("4s","s",l,27,26,31,float,4); TEST("2s","s",l,27,26,31,float,2); TEST("4s","s",l,26,26,31,float,4); TEST("2s","s",l,31,26,31,float,2); TEST("4s","s",l,31,31,31,float,4)
#define D(l) TEST("2d","d",l,27,26,31,double,2); TEST("2d","d",l,26,26,31,double,2); TEST("2d","d",l,31,26,31,double,2); TEST("2d","d",l,31,31,31,double,2)
/* Fill all allocatable XMMs before the adjacent FMULs. v31 has not
 * been touched in this block, so the first product needs one reload. */
typedef uint32_t Vec[4];
#define PRESS(n) "eor v" #n ".16b,v" #n ".16b,v2.16b\n"
static __attribute__((noinline)) void mul_pressure(Vec out[2], const Vec in[3]) {
 __asm__ volatile(
    "ldp q0,q1,[%1]\n ldr q31,[%1,#32]\n fmov v2.4s,#1.0\n"
    "movi v3.4s,#0\n movi v4.4s,#0\n movi v5.4s,#0\n movi v6.4s,#0\n movi v7.4s,#0\n"
    "movi v8.4s,#0\n movi v9.4s,#0\n movi v10.4s,#0\n movi v11.4s,#0\n movi v12.4s,#0\n"
    "mov x9,#17\n b 1f\n 1:\n"
    PRESS(3) PRESS(4) PRESS(5) PRESS(6) PRESS(7) PRESS(8) PRESS(9) PRESS(10) PRESS(11) PRESS(12)
    "orr v0.16b,v0.16b,v0.16b\n orr v1.16b,v1.16b,v1.16b\n"
    "fmul v0.4s,v0.4s,v31.4s\n fmul v1.4s,v1.4s,v2.4s\n"
    "sub x9,x9,#1\n cbnz x9,1b\n stp q0,q1,[%0]"
    ::"r"(out),"r"(in)
    :"x9","v0","v1","v2","v3","v4","v5","v6","v7","v8","v9","v10","v11","v12","v31","memory");
}
#undef PRESS
static void test_mul_pressure(void) {
 for(unsigned n=0;n<4;++n) {
  Vec a[3]={{0x3f800000u,0x40400000u,0x80000000u,0xbf000000u},
            {0xbf800000u,0x3e800000u,0u,0xc0800000u},
            {0x3f800000u,0x3f800000u,0x3f800000u,0x3f800000u}};
  if(n&1) a[2][1]=0x7fa00019u;
  if(n&2) a[1][3]=0xffa0002bu;
  Vec out[2],want[2];
  memcpy(want,a,sizeof(want));
  if(n&1) want[0][1]=0x7fe00019u;
  if(n&2) want[1][3]=0xffe0002bu;
  mul_pressure(out,a);
  ++checks;
  if(memcmp(out,want,sizeof(out))) { printf("FAIL packed mul pressure case %u\n",n); ++failures; }
 }
}
static void *worker(void *arg) { return arg; }
int main(int argc, char **argv) {
 if(argc>1 && strcmp(argv[1],"--mt")==0) {
  pthread_t thread;
  if(pthread_create(&thread,NULL,worker,NULL) || pthread_join(thread,NULL))return 2;
 }
 S(0);S(1);S(2);S(3);D(0);D(1);
 SF("fmla",+,0);SF("fmla",+,1);SF("fmla",+,2);SF("fmla",+,3);SF("fmls",-,0);SF("fmls",-,1);SF("fmls",-,2);SF("fmls",-,3);
 DF("fmla",+,0);DF("fmla",+,1);DF("fmls",-,0);DF("fmls",-,1);
 test_mul_pressure();
 if(failures)return 1;
 printf("simd_fp_indexed: ALL PASS (%d checks)\n",checks);return 0;
}
