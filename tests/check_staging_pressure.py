"""Run the renderer's staging allocator with a simulated device budget."""
from pathlib import Path
import subprocess
import tempfile

src = (Path(__file__).resolve().parents[1] / "port/live/rt/gfx/vk_backend.c").read_text()
arena = src[src.index("typedef struct { VkBuffer buf; VkDeviceMemory mem; uint8_t *map;"):
            src.index("// ---------------------------------------------------------------- command buffer and the deferred")]
test = r"""
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
typedef uint64_t VkBuffer, VkDeviceMemory;
typedef int VkResult;
#define VK_SUCCESS 0
#define VK_ERROR_OUT_OF_DEVICE_MEMORY -2
#define rt_log(...)
#define rt_fatal(...) abort()
#define vkUnmapMemory(...)
#define vkDestroyBuffer(...)
#define vkFreeMemory(dev,mem,alloc) (freed += (mem))
#define M (1ull << 20)
static uint64_t limit = 24*M, freed, calls;
static uint8_t bytes[24*M];
struct {uint64_t staged_bytes;} ff_perf;
static int cj_threads, recovered, recover_ran, room_after;   // mem_recover's stand-in
#define cj_start(mem,size)
#define plat_getenv(k) ((const char *)0)
#define vkAllocateMemory(...) VK_SUCCESS
typedef struct {int s; const void *p; uint64_t n; uint32_t t;} VkMemoryAllocateInfo;
#define VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO 0
#define VK_NULL_HANDLE 0
struct {uint64_t dev;} g;
""" + arena[:arena.index("static VkResult chunk_new")] + r"""
static VkResult chunk_new(Chunk *c, uint64_t n) {
    calls++;
    if (g_stage_fixed || n > limit) return -2;
    stage_reserved += n;
    *c = (Chunk){0};
    c->buf = calls, c->mem = n, c->map = bytes, c->size = c->bytes = n;
    return 0;
}
""" + arena[arena.index("static void stage_reserve"):arena.index("// FF: device memory the back end holds")] + r"""
""" + arena[arena.index("static void stage_reset"):] + r"""
static int mem_recover(uint64_t want, int for_staging) {   // between two operations the arenas come back (cb_flush)
    assert(for_staging);
    recovered++;
    if (room_after) limit = 8*M;
    if (!g_in_op) stage_reset();
    return recover_ran;
}
int main(void) {
    VkBuffer b;
    uint64_t off;
    stage_reserve();   // 24 + 8 MiB held, 9 spare
    assert(g_nchunks == 2 && stage_reserved == 41*M && g_spare.map);
    for (int i=0; i<5; ++i) stage(8*M,&b,&off);
    assert(stage_active == 40*M && g_nchunks == 3 && !recovered);
    stage_reset();
    assert(!stage_active && !freed);
    for (int i=0; i<60; ++i) {
        stage(1,&b,&off);
        assert(b==1 && off==0);
        stage_al(16,256,&b,&off);
        assert(off==256);
        stage_reset();
    }
    assert(freed==8*M && stage_reserved==41*M && g_nchunks==2);   // the ones held stay, idle or not
    // memory out, between two operations: what is recorded runs and the blocks are empty again
    limit = 0, recover_ran = 1;
    for (int i=0; i<4; ++i) stage(8*M,&b,&off);
    stage(1*M,&b,&off);
    assert(recovered==1 && b==1 && off==0 && g_nchunks==2 && !g_stage_short);
    // inside one: the blocks keep what it has, the spare one takes the rest, front to back
    stage_reset();
    for (int i=0; i<4; ++i) stage(8*M,&b,&off);
    g_in_op = 1, g_op_no = 7;
    uint64_t spare = g_spare.buf;
    stage(3*M,&b,&off); assert(b==spare && off==0 && g_stage_short);
    stage(3*M,&b,&off); assert(b==spare && off==3*M);
    assert(!stage_try(3*M,16,&b,&off));      // no room: the caller leaves the draw out
    stage_try(2*M,16,&b,&off); assert(off==6*M);
    assert(!stage_try(M/2,16,&b,&off));
    stage(M/2,&b,&off); assert(b==spare && off==8*M);   // the last MiB is for what a draw cannot go without
    g_op_no++;                               // the next record: everything before has run
    stage(3*M,&b,&off); assert(b==spare && off==0);
    assert(!stage_try(9*M,16,&b,&off));      // larger than the spare block
    // room again: a new block
    room_after = 1;
    stage(8*M,&b,&off); assert(b!=spare && g_nchunks==3);
    g_in_op = 0;
    stage_reset(); assert(!g_stage_short && !g_spare.used);
}
"""
with tempfile.TemporaryDirectory() as folder:
    binary = Path(folder) / "staging"
    subprocess.run(["cc", "-O2", "-std=c11", "-x", "c", "-", "-o", str(binary)],
                   input=test, text=True, check=True)
    subprocess.run([str(binary)], check=True)
    print("Staging reserve, reuse, alignment, trimming and the spare block passed")
