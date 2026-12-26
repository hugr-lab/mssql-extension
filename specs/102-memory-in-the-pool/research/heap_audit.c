// Spec 102, macOS only. Build: clang -O2 -dynamiclib heap_audit.c -o heap_audit.dylib
// Run:   MEMAUDIT_OUT=out.txt DYLD_INSERT_LIBRARIES=./heap_audit.dylib duckdb < statement.sql
// Then:  python3 heap_report.py out.txt [lines]. MEMAUDIT_MIN: the smallest allocation kept by its stack (1024 bytes);
// SIGUSR1 takes the snapshot of what is held now instead of the peak's.
// Live heap bytes by call stack at the process's peak (macOS, DYLD_INSERT_LIBRARIES).
#include <malloc/malloc.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdatomic.h>
#include <os/lock.h>
#include <execinfo.h>
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>
typedef unsigned long long tid_t_;
void *malloc_type_malloc(size_t, tid_t_); void *malloc_type_calloc(size_t, size_t, tid_t_);
void *malloc_type_realloc(void *, size_t, tid_t_); void malloc_type_free(void *, tid_t_);
int malloc_type_posix_memalign(void **, size_t, size_t, tid_t_); void *malloc_type_aligned_alloc(size_t, size_t, tid_t_);
#define DEPTH 40
#define NSTACK 65536
#define NPTR (1u<<22)
typedef struct { uint64_t hash; void *pc[DEPTH]; int n; int64_t live, cnt, peak, peakcnt; } St;
static St *st; static uint64_t *pk; static uint32_t *pv; // ptr -> stack+1
static os_unfair_lock lk = OS_UNFAIR_LOCK_INIT;
static int64_t live_all, live_big, peak_all, small_at_peak; static size_t minsz = 1024;
static _Atomic int ready; static pthread_key_t bk;
#define BUSY pthread_getspecific(bk)
#define SETB(v) pthread_setspecific(bk,(void*)(long)(v))
static volatile int snap;
#include <signal.h>
static void on1(int x){snap=1;}
static uint32_t slot_of(uint64_t p){ uint64_t h=p*0x9E3779B97F4A7C15ull; return (uint32_t)(h>>42)&(NPTR-1);}
static void add(void *p){ if(!p||!atomic_load_explicit(&ready,memory_order_relaxed)||BUSY) return; SETB(1); size_t sz=malloc_size(p);
  void *b[DEPTH+2]; int n=0; uint64_t h=0; if(sz>=minsz){ n=backtrace(b,DEPTH+2); for(int i=2;i<n;i++) h=(h^(uint64_t)b[i])*0x100000001b3ull; if(!h)h=1; }
  os_unfair_lock_lock(&lk); live_all+=sz;
  if(sz>=minsz){ uint32_t s=(uint32_t)(h^(h>>32))&(NSTACK-1); int k=0; while(st[s].hash&&st[s].hash!=h&&k++<NSTACK) s=(s+1)&(NSTACK-1);
    if(!st[s].hash){ st[s].hash=h; st[s].n=n>2?n-2:0; for(int i=2;i<n;i++) st[s].pc[i-2]=b[i]; }
    st[s].live+=sz; st[s].cnt++; live_big+=sz; uint32_t q=slot_of((uint64_t)p); while(pk[q]>1&&pk[q]!=(uint64_t)p) q=(q+1)&(NPTR-1); pk[q]=(uint64_t)p; pv[q]=s; }
  if(snap==1||(!snap&&live_all>peak_all+(peak_all>>7)+65536)){ if(snap==1) snap=2; peak_all=live_all; small_at_peak=live_all-live_big; for(int i=0;i<NSTACK;i++) if(st[i].hash){st[i].peak=st[i].live; st[i].peakcnt=st[i].cnt;} }
  os_unfair_lock_unlock(&lk); SETB(0); }
static void del(void *p){ if(!p||!atomic_load_explicit(&ready,memory_order_relaxed)||BUSY) return; size_t sz=malloc_size(p); if(!sz) return;
  os_unfair_lock_lock(&lk); live_all-=sz; if(sz>=minsz){ uint32_t q=slot_of((uint64_t)p); while(pk[q]&&pk[q]!=(uint64_t)p) q=(q+1)&(NPTR-1); if(pk[q]){ st[pv[q]].live-=sz; st[pv[q]].cnt--; live_big-=sz; pk[q]=1; } } os_unfair_lock_unlock(&lk); }
#define OFF (!atomic_load_explicit(&ready,memory_order_relaxed)||BUSY)
#define W(T,e) if(OFF) return e; SETB(1); void*p=e; SETB(0); add(p); return p;
static void *m_(size_t n){W(void*,malloc(n))}
static void *c_(size_t a,size_t b){W(void*,calloc(a,b))}
static void *r_(void*o,size_t n){if(OFF) return realloc(o,n); del(o);W(void*,realloc(o,n))}
static void f_(void*p){if(OFF){free(p);return;} del(p);SETB(1);free(p);SETB(0);}
static int pm_(void**o,size_t a,size_t n){if(OFF) return posix_memalign(o,a,n);SETB(1);int r=posix_memalign(o,a,n);SETB(0);if(!r)add(*o);return r;}
static void *aa_(size_t a,size_t n){W(void*,aligned_alloc(a,n))}
static void *tm_(size_t n,tid_t_ t){W(void*,malloc_type_malloc(n,t))}
static void *tc_(size_t a,size_t b,tid_t_ t){W(void*,malloc_type_calloc(a,b,t))}
static void *tr_(void*o,size_t n,tid_t_ t){if(OFF) return malloc_type_realloc(o,n,t); del(o);W(void*,malloc_type_realloc(o,n,t))}
static void tf_(void*p,tid_t_ t){if(OFF){malloc_type_free(p,t);return;} del(p);SETB(1);malloc_type_free(p,t);SETB(0);}
static int tpm_(void**o,size_t a,size_t n,tid_t_ t){if(OFF) return malloc_type_posix_memalign(o,a,n,t);SETB(1);int r=malloc_type_posix_memalign(o,a,n,t);SETB(0);if(!r)add(*o);return r;}
static void *taa_(size_t a,size_t n,tid_t_ t){W(void*,malloc_type_aligned_alloc(a,n,t))}
#define I(n,o) __attribute__((used,section("__DATA,__interpose"))) static struct{const void*a,*b;} i_##o={(const void*)n,(const void*)o};
I(m_,malloc) I(c_,calloc) I(r_,realloc) I(f_,free) I(pm_,posix_memalign) I(aa_,aligned_alloc)
I(tm_,malloc_type_malloc) I(tc_,malloc_type_calloc) I(tr_,malloc_type_realloc) I(tf_,malloc_type_free) I(tpm_,malloc_type_posix_memalign) I(taa_,malloc_type_aligned_alloc)
static void dump(void){ atomic_store(&ready,0); const char*o=getenv("MEMAUDIT_OUT"); if(!o) return; FILE*f=fopen(o,"w"); if(!f) return;
  fprintf(f,"PEAK %lld SMALL %lld END %lld\n",peak_all,small_at_peak,live_all);
  for(int i=0;i<NSTACK;i++) if(st[i].hash&&(st[i].peak>0||st[i].live>0)){ fprintf(f,"S %lld %lld %lld",st[i].peak,st[i].peakcnt,st[i].live);
    for(int k=0;k<st[i].n;k++){ Dl_info d; if(dladdr(st[i].pc[k],&d)&&d.dli_sname) fprintf(f,"\t%s",d.dli_sname); else fprintf(f,"\t?%s",(d.dli_fname?strrchr(d.dli_fname,'/'):0)?:""); } fputc('\n',f);} fclose(f);}
__attribute__((constructor)) static void init(void){ if(!getenv("MEMAUDIT_OUT")) return; const char*m=getenv("MEMAUDIT_MIN"); if(m) minsz=atoi(m); void*b[4]; backtrace(b,4); pthread_key_create(&bk,0);
  st=calloc(NSTACK,sizeof(St)); pk=calloc(NPTR,8); pv=calloc(NPTR,4); atexit(dump); signal(SIGUSR1,on1); atomic_store(&ready,1);}
