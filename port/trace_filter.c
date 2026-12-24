#include <stdint.h>
// Guest text is immutable. Only the first visit needs decoding for ordinary operations.
#define BASE 0x7000000000ull
static unsigned char flags[0x10000000/4];
// Count executions only while collecting the cooperative scheduler checkpoint.
static uint32_t visits[sizeof(flags)];
static int counting;
void start_visits(void){counting=1;}
uint32_t prior_visits(uint64_t p){return p-BASE<sizeof(flags)*4ull?visits[(p-BASE)>>2]:0;}
static uint64_t last[16384], target;
static int next;
typedef void (*Code)(void *,uint64_t,uint32_t,void *);
typedef void (*Write)(void *,int,uint64_t,int,int64_t,void *);
static Code code;
static Write write_cb;
void setup(Code c,Write w){code=c; write_cb=w;}
void forget_writes(void){
    for (unsigned i=0;i<16384;i++)last[i]=0;
}
void set_target(uint64_t p){target=p;}
void observe(uint64_t p,int step){
    if (p-BASE<sizeof(flags)*4ull) flags[(p-BASE)>>2]=step?3:2;
}
void restore_site(uint64_t p,uint32_t word,uint32_t count){
    if(p-BASE>=sizeof(flags)*4ull)return;
    unsigned i=(p-BASE)>>2;
    visits[i]=count;
    if((word&0xffffffe0)==0xd53be020 || (word&0xffffffe0)==0xd53be040)flags[i]=3;
    else if((word&0xffffffe0)==0xd53bd060 || (word&0xffe0001f)==0xd4000001)flags[i]=2;
    else if(!flags[i])flags[i]=1;
}
void trace_code(void *u,uint64_t p,uint32_t size,void *ctx){
    unsigned f=2;
    if (p-BASE<sizeof(flags)*4ull){
        unsigned i=(p-BASE)>>2;
        if(counting) ++visits[i];
        f=flags[i];
        if(!f) flags[i]=1;
    }
    if(f!=1 || next || p==target){
        next=0;
        code(u,p,size,ctx);
        if(p-BASE<sizeof(flags)*4ull && flags[(p-BASE)>>2]==3) next=1;
    }
}
void trace_write(void *u,int type,uint64_t p,int n,int64_t v,void *ctx){
    uint64_t page=p>>12, end=(p+n-1)>>12;
    if(last[page%16384]==page && last[end%16384]==end) return;
    last[page%16384]=page;
    last[end%16384]=end;
    write_cb(u,type,p,n,v,ctx);
}

uint64_t page_digest(const unsigned char *p) {
    uint64_t h=UINT64_C(14695981039346656037);
    for (unsigned i=0;i<4096;i++) h=(h^p[i])*UINT64_C(1099511628211);
    return h;
}
