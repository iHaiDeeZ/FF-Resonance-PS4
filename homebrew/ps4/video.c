#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <orbis/VideoOut.h>
#include <orbis/libkernel.h>

extern const void *ff_surface(unsigned);
extern int record_status(const char *,int);

#ifdef FF_HD
enum { scan_width=1920, scan_height=1080, frame_total=6 };
#else
enum { scan_width=1280, scan_height=720, frame_total=3 };
#endif
static int stage_frame(void *dst,unsigned frame) {
    const uint32_t *src=ff_surface(frame);
    if (!src) return 0;
#ifdef FF_HD
    // Keep the output mode fixed while the game replaces its producer.
    if (frame<3) {
        uint32_t *out=dst;
        for (unsigned y=0;y<1080;y++)
            for (unsigned x=0;x<1920;x++)
                out[y*1920+x]=src[(y*2/3)*1280+x*2/3];
        return 1;
    }
#endif
    memcpy(dst,src,scan_width*scan_height*4);
    return 1;
}

// Submit the completed guest surfaces. The shell owns cleanup of
// display memory on exit if the driver still has a flip in flight.
int ff_present_startup(void) {
    const size_t alignment=2*1024*1024, stride=(scan_width*scan_height*4+alignment-1)/alignment*alignment, bytes=2*stride;
    const int port=sceVideoOutOpen(ORBIS_VIDEO_USER_MAIN,ORBIS_VIDEO_OUT_BUS_MAIN,0,NULL);
    if (port<0) {record_status("VideoOut open failed",port);return 0;}
    int complete=0,allocated=0,rc;
    void *mapped=NULL;
    off_t offset=0;
    rc=sceKernelAllocateDirectMemory(0,sceKernelGetDirectMemorySize(),bytes,alignment,3,&offset);
    if (rc<0) goto done;
    allocated=1;
    rc=sceKernelMapDirectMemory(&mapped,bytes,0x33,0,offset,alignment);
    if (rc<0) {mapped=NULL;goto done;}
    void *frames[2]={mapped,(unsigned char *)mapped+stride};
    for (unsigned i=0;i<2;i++) {
        if (!stage_frame(frames[i],i)) {rc=-1;goto done;}
    }
    __builtin_ia32_sfence();
    OrbisVideoOutBufferAttribute attr={0};
    sceVideoOutSetBufferAttribute(&attr,ORBIS_VIDEO_OUT_PIXEL_FORMAT_A8B8G8R8_SRGB,
        ORBIS_VIDEO_OUT_TILING_MODE_LINEAR,ORBIS_VIDEO_OUT_ASPECT_RATIO_16_9,scan_width,scan_height,scan_width);
    rc=sceVideoOutRegisterBuffers(port,0,frames,2,&attr);
    if (rc<0) goto done;
    for (int i=0;i<frame_total;i++) {
        int slot=i&1;
        // The previous flip must be confirmed before reusing the other slot.
        if (i>=2) {
            if (!stage_frame(frames[slot],i)) {rc=-1;goto done;}
            __builtin_ia32_sfence();
        }
        int64_t tag=0x46460001+i;
        rc=sceVideoOutSubmitFlip(port,slot,ORBIS_VIDEO_OUT_FLIP_VSYNC,tag);
        if (rc<0) goto done;
        for (int tries=0;tries<1000;tries++) {
            OrbisVideoOutFlipStatus status={0};
            rc=sceVideoOutGetFlipStatus(port,&status);
            if (rc<0) goto done;
            if (status.flipArg==tag && status.currentBuffer==slot) {
                record_status("VideoOut presented slot",slot);
                ++complete;
                break;
            }
            sceKernelUsleep(2000);
        }
        if (complete!=i+1) {rc=-2;goto done;}
    }
done:
    if (rc<0) record_status("VideoOut error",rc);
    int closed=sceVideoOutClose(port);
    if (closed<0) {record_status("VideoOut close failed",closed); return 0;}
    if (mapped && sceKernelMunmap(mapped,bytes)<0) return 0;
    if (allocated && sceKernelReleaseDirectMemory(offset,bytes)<0) return 0;
    return complete==frame_total;
}
