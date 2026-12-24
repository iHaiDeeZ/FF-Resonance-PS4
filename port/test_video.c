// Host test. Build with clang-21 -std=gnu2x -idirafter $OO_PS4_TOOLCHAIN/include
#include <pthread.h>
#include <assert.h>
#include <stdio.h>
#include "../homebrew/ps4/video.c"

static int fail,slot,closed,released,presented;
static int64_t tag;
enum { slot_bytes=scan_width==1920?8388608:4194304 };
static _Alignas(16) unsigned char src[frame_total][scan_width*scan_height*4],mem[2*slot_bytes];
const void *ff_surface(unsigned n){assert(n<frame_total);return src[n];}
int record_status(const char *name,int value){
    if (!strcmp(name,"VideoOut presented slot")) assert(value==(presented++&1));
    return value;
}
int32_t sceVideoOutOpen(OrbisUserServiceUserId u,int32_t b,int32_t n,const void *p){return fail==1?-1:7;}
int32_t sceVideoOutClose(int32_t h){assert(h==7);++closed;return 0;}
size_t sceKernelGetDirectMemorySize(void){return sizeof(mem);}
int32_t sceKernelAllocateDirectMemory(off_t a,off_t b,size_t n,size_t align,int32_t type,off_t *off){
    assert(n==sizeof(mem));*off=0;return fail==2?-1:0;
}
int32_t sceKernelMapDirectMemory(void **out,size_t n,int32_t prot,int32_t flags,off_t addr,size_t align){
    if (fail==3)return -1;
    *out=mem;return 0;
}
int32_t sceKernelMunmap(void *addr,size_t n){assert(addr==mem && closed);return 0;}
int32_t sceKernelReleaseDirectMemory(off_t addr,size_t n){assert(closed);++released;return 0;}
void sceVideoOutSetBufferAttribute(void *a,uint32_t fmt,uint32_t t,uint32_t ar,uint32_t w,uint32_t h,uint32_t pitch){
    assert(w==scan_width && h==scan_height && pitch==w && t==1);
}
int32_t sceVideoOutRegisterBuffers(int32_t p,int32_t first,void *const *frames,int32_t n,const OrbisVideoOutBufferAttribute *attr){
    assert(n==2 && first==0);
    for(int i=0;i<n;i++)assert(!memcmp(frames[i],src[i],sizeof(src[i])));
    return fail==4?-1:0;
}
int32_t sceVideoOutSubmitFlip(int32_t p,int32_t i,uint32_t mode,int64_t id){
    assert(i==(presented&1) && !memcmp(mem+i*slot_bytes,src[presented],sizeof(src[0])));
    slot=i;tag=id;return fail==5?-1:0;
}
int32_t sceVideoOutGetFlipStatus(int32_t p,OrbisVideoOutFlipStatus *s){
    s->currentBuffer=fail==6?1-slot:slot;
    s->flipArg=fail==7?tag-1:tag;
    return fail==8?-1:0;
}
int32_t sceKernelUsleep(uint32_t us){return 0;}
int main(void){
    memset(src[0],0x57,sizeof(src[0]));
    memset(src[1],0x93,sizeof(src[1]));
    memset(src[2],0xac,sizeof(src[2]));
#ifdef FF_HD
    memset(src[3],0x12,sizeof(src[3]));
    memset(src[4],0x45,sizeof(src[4]));
    memset(src[5],0x84,sizeof(src[5]));
    src[0][1280*720*4-1]=0xef;
    assert(stage_frame(mem,0) && mem[1920*1080*4-1]==0xef);
    src[0][1280*720*4-1]=0x57;
#endif
    for(fail=0;fail<=8;fail++){
        closed=released=presented=0;
        assert(ff_present_startup()==(fail==0));
        assert(closed==(fail!=1) && released==(fail!=1 && fail!=2));
        assert(presented==(fail?0:frame_total));
    }
    printf("PASS: VideoOut %dx%d, %d frames, failure paths, stale flip and timeout\n",scan_width,scan_height,frame_total);
}
