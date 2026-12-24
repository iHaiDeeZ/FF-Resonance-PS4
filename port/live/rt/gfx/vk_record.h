// FF Resonance, the recording thread: the replay's Vulkan commands recorded by a second thread
// (gfx_record_thread, FF_GFX_RECORD_THREAD, default on). Included by vk_backend.c only.
//
// The replay thread decides what is drawn (state, staging, hazards, layouts, pipelines); turning that into the driver's
// command stream and descriptor sets needs none of its state and was about a third of its time. Every vkCmd* call on the
// replay's command buffer g_cb puts a packet into a ring instead (the macros at the end), and so do its vkBegin /
// vkEndCommandBuffer, its submissions and the descriptor set of a draw or dispatch (dset_bind); the "nvn-record" thread
// makes the calls in the same order. The commands a submission holds and their order are the same with the thread on and
// off.
//   - Only the holder of g_lock writes packets, and nothing is left in the ring when a run ends: cb_run ends with
//     rc_drain before it waits for the GPU, so whatever happens between runs (readbacks, presents, resets of command
//     buffers, pools and staging, vkQueueWaitIdle) finds the recorder idle.
//   - Descriptor pools and sets, the command pool and (while a run is recorded) the queue belong to the recorder.
//   - What a packet names (images, views, buffers, pipelines) lives until the run it is in has ended, as the GPU needs.
//   - A call that records into g_cb by itself (framegen_pass_end) goes through rc_call.
#define RC_BYTES (2u << 20)      // the ring
#define RC_BATCH 2048u           // bytes written before the recorder is told of them (the index's cache line changes cores)
#define RC_SPIN_NS 200000ull     // the recorder looks for more packets this long before it sleeps (waking it is a system call)
typedef struct { void (*run)(const void *pkt); uint64_t bytes; } RcHdr;
static struct {
    // the replay thread's
    _Alignas(64) uint8_t *mem;
    uint64_t at, told, room;      // written so far; ... the recorder knows of; `at` may go up to here before `tail` is read again
    int on;                       // -1 not started, 0 off (every call at once)
    _Alignas(64) uint64_t head;   // = told
    _Alignas(64) uint64_t tail;   // done so far
    _Alignas(64) int sleeping;
    // the recorder's
    _Alignas(64) VkCommandBuffer cb;
    VkDescriptorSet ds;           // bound for graphics in cb, with layout pl
    VkPipelineLayout pl;
    uint64_t busy_ns, sets, recycled, set_hits, set_misses;   // (its counters: rc_drain adds them to the others)
} RC = {.on = -1};
static PlatMutex rc_lock = PLAT_MUTEX_INIT;
static PlatCond rc_more;

static void rc_tell(void) {   // the packets written so far are the recorder's
    if (RC.told == RC.at) return;
    _mm_sfence();   // (staging is write-combined on the PS4: a submission in the packets needs it to be there)
    __atomic_store_n(&RC.head, RC.told = RC.at, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);   // (the head is seen before `sleeping` is read)
    if (!__atomic_load_n(&RC.sleeping, __ATOMIC_SEQ_CST)) return;
    plat_mutex_lock(&rc_lock);
    plat_cond_signal(&rc_more);
    plat_mutex_unlock(&rc_lock);
    ff_perf.rec_wakes++;
}
static void rc_until(uint64_t want) {   // until the recorder has done the packets up to `want`
    uint64_t t0 = plat_now_ns();
    for (int i = 0; __atomic_load_n(&RC.tail, __ATOMIC_ACQUIRE) < want; i++) {
        if (i < 4000) plat_pause();
        else plat_yield();
    }
    ff_perf.rec_wait_ns += plat_now_ns() - t0;
}
static void rc_drain(void) {   // every packet is done when this returns
    if (RC.on <= 0) return;
    rc_tell();
    if (__atomic_load_n(&RC.tail, __ATOMIC_ACQUIRE) != RC.at) rc_until(RC.at);
    ff_perf.rec_busy_ns += RC.busy_ns, RC.busy_ns = 0;
}
static void rc_run_skip(const void *p) { (void)p; }
// Room for a packet (with its header, the size in it rounded up), to be filled and then finished with rc_done
static void *rc_new(void (*run)(const void *), uint64_t bytes) {
    bytes = (bytes + 15) & ~15ull;
    uint64_t left = RC_BYTES - (RC.at & (RC_BYTES - 1)), need = bytes <= left ? bytes : bytes + left;
    if (RC.at + need > RC.room) {
        RC.room = __atomic_load_n(&RC.tail, __ATOMIC_ACQUIRE) + RC_BYTES;
        if (RC.at + need > RC.room) {   // (full)
            rc_tell();
            rc_until(RC.at + need - RC_BYTES);
            RC.room = __atomic_load_n(&RC.tail, __ATOMIC_ACQUIRE) + RC_BYTES;
        }
    }
    if (need != bytes) {   // (a packet is in one piece; sizes are multiples of 16, so a header fits before the end)
        *(RcHdr *)(RC.mem + (RC.at & (RC_BYTES - 1))) = (RcHdr){rc_run_skip, left};
        RC.at += left;
    }
    RcHdr *h = (RcHdr *)(RC.mem + (RC.at & (RC_BYTES - 1)));
    h->run = run, h->bytes = bytes;
    return h;
}
static void rc_done(const void *pkt) {
    RC.at += ((const RcHdr *)pkt)->bytes;
    if (RC.at - RC.told >= RC_BATCH) rc_tell();
}

static void rc_thread(void *arg) {
    (void)arg;
    plat_fault_nowait();   // (the replay thread waits for it)
    const uint8_t *mem = RC.mem;   // (what the replay thread writes with every packet stays out of here)
    uint64_t tail = 0;
    for (;;) {
        uint64_t head = __atomic_load_n(&RC.head, __ATOMIC_ACQUIRE), t0 = plat_now_ns(), t = t0;
        while (head == tail && t - t0 < RC_SPIN_NS) {
            for (int i = 0; i < 32 && head == tail; i++) plat_pause(), head = __atomic_load_n(&RC.head, __ATOMIC_ACQUIRE);
            t = plat_now_ns();
            if (head == tail && t - t0 > 20000) plat_yield();   // (a game thread may need this core)
        }
        if (head == tail) {
            plat_mutex_lock(&rc_lock);
            __atomic_store_n(&RC.sleeping, 1, __ATOMIC_SEQ_CST);
            while (__atomic_load_n(&RC.head, __ATOMIC_SEQ_CST) == tail) plat_cond_wait(&rc_more, &rc_lock);
            __atomic_store_n(&RC.sleeping, 0, __ATOMIC_SEQ_CST);
            plat_mutex_unlock(&rc_lock);
            continue;
        }
        t0 = plat_now_ns();
        while (tail != head) {
            const RcHdr *h = (const RcHdr *)(mem + (tail & (RC_BYTES - 1)));
            h->run(h);
            tail += h->bytes;
            if (tail - __atomic_load_n(&RC.tail, __ATOMIC_RELAXED) >= RC_BYTES / 16) __atomic_store_n(&RC.tail, tail, __ATOMIC_RELEASE);
        }
        RC.busy_ns += plat_now_ns() - t0;
        __atomic_store_n(&RC.tail, tail, __ATOMIC_RELEASE);
    }
}

static void rc_start(void) {   // before the first vkBeginCommandBuffer
    RC.on = 0;
    if (ff_cfg_on("gfx_record_thread", 1) && (RC.mem = malloc(RC_BYTES))) {
        memset(RC.mem, 0, RC_BYTES);
        plat_cond_init(&rc_more);
        // (the driver compiles its own shaders for some commands: as much stack as the pipeline threads have)
        RC.on = plat_thread_start(rc_thread, NULL, "nvn-record", 64u << 20) != NULL;
    }
    rt_log("vk: command recording %s (FF_GFX_RECORD_THREAD)", RC.on ? "on its own thread" : "on the replay thread");
}
#define RC_TO(c) (RC.on > 0 && (c) == g_cb)

// ---- the calls: rc_X as vkCmdX, a packet when its command buffer is g_cb and the thread is on
// RC_CALL(X, parameters, arguments, the arguments out of packet p, the packet's fields)
#define RC_CALL(N, PARAMS, ARGS, FROM, ...)                                                                          \
    typedef struct { RcHdr h; __VA_ARGS__ } Rc##N;                                                                   \
    static void rc_run_##N(const void *pkt) {                                                                        \
        const Rc##N *p = pkt;                                                                                        \
        (void)p;                                                                                                     \
        RC_X(vkCmd##N, RC.cb, RC_LIST FROM);                                                                         \
    }                                                                                                                \
    static void rc_##N(RC_LIST PARAMS) {                                                     \
        if (!RC_TO(cb)) { RC_X(vkCmd##N, cb, RC_LIST ARGS); return; }                                                \
        Rc##N *p = rc_new(rc_run_##N, sizeof *p);                                                                    \
        RC_FILL_##N                                                                                                  \
        rc_done(p);                                                                                                  \
    }
#define RC_LIST(...) __VA_ARGS__
#define RC_X(f, ...) f(__VA_ARGS__)
#define RC_ONE if (n != 1) rt_fatal("vk: a recorded call with %u parts", n);

#define RC_FILL_Draw p->a = a, p->b = b, p->c = c, p->d = d;
RC_CALL(Draw, (VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, uint32_t d), (a, b, c, d), (p->a, p->b, p->c, p->d),
        uint32_t a, b, c, d;)
#define RC_FILL_DrawIndexed p->a = a, p->b = b, p->c = c, p->d = d, p->e = e;
RC_CALL(DrawIndexed, (VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, int32_t d, uint32_t e), (a, b, c, d, e),
        (p->a, p->b, p->c, p->d, p->e), uint32_t a, b, c; int32_t d; uint32_t e;)
#define RC_FILL_BindIndexBuffer p->b = b, p->o = o, p->t = t;
RC_CALL(BindIndexBuffer, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkIndexType t), (b, o, t), (p->b, p->o, p->t),
        VkBuffer b; VkDeviceSize o; VkIndexType t;)
#define RC_FILL_BindPipeline p->b = b, p->p = pipe;
RC_CALL(BindPipeline, (VkCommandBuffer cb, VkPipelineBindPoint b, VkPipeline pipe), (b, pipe), (p->b, p->p),
        VkPipelineBindPoint b; VkPipeline p;)
#define RC_FILL_Dispatch p->x = x, p->y = y, p->z = z;
RC_CALL(Dispatch, (VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z), (x, y, z), (p->x, p->y, p->z), uint32_t x, y, z;)
#define RC_FILL_DispatchIndirect p->b = b, p->o = o;
RC_CALL(DispatchIndirect, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o), (b, o), (p->b, p->o), VkBuffer b; VkDeviceSize o;)
#define RC_FILL_FillBuffer p->b = b, p->o = o, p->n = n, p->v = v;
RC_CALL(FillBuffer, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkDeviceSize n, uint32_t v), (b, o, n, v),
        (p->b, p->o, p->n, p->v), VkBuffer b; VkDeviceSize o, n; uint32_t v;)

// dynamic state
#define RC_FILL_SetViewport RC_ONE p->i = i, p->v = *v;
RC_CALL(SetViewport, (VkCommandBuffer cb, uint32_t i, uint32_t n, const VkViewport *v), (i, n, v), (p->i, 1, &p->v), uint32_t i; VkViewport v;)
#define RC_FILL_SetScissor RC_ONE p->i = i, p->v = *v;
RC_CALL(SetScissor, (VkCommandBuffer cb, uint32_t i, uint32_t n, const VkRect2D *v), (i, n, v), (p->i, 1, &p->v), uint32_t i; VkRect2D v;)
#define RC_FILL1 p->v = v;
#define RC_STATE1(N, T) RC_CALL(N, (VkCommandBuffer cb, T v), (v), (p->v), T v;)
#define RC_FILL_SetPrimitiveTopology RC_FILL1
#define RC_FILL_SetPrimitiveRestartEnable RC_FILL1
#define RC_FILL_SetCullMode RC_FILL1
#define RC_FILL_SetFrontFace RC_FILL1
#define RC_FILL_SetDepthTestEnable RC_FILL1
#define RC_FILL_SetDepthWriteEnable RC_FILL1
#define RC_FILL_SetDepthCompareOp RC_FILL1
#define RC_FILL_SetDepthBoundsTestEnable RC_FILL1
#define RC_FILL_SetStencilTestEnable RC_FILL1
#define RC_FILL_SetDepthBiasEnable RC_FILL1
#define RC_FILL_SetRasterizerDiscardEnable RC_FILL1
RC_STATE1(SetPrimitiveTopology, VkPrimitiveTopology)
RC_STATE1(SetPrimitiveRestartEnable, VkBool32)
RC_STATE1(SetCullMode, VkCullModeFlags)
RC_STATE1(SetFrontFace, VkFrontFace)
RC_STATE1(SetDepthTestEnable, VkBool32)
RC_STATE1(SetDepthWriteEnable, VkBool32)
RC_STATE1(SetDepthCompareOp, VkCompareOp)
RC_STATE1(SetDepthBoundsTestEnable, VkBool32)
RC_STATE1(SetStencilTestEnable, VkBool32)
RC_STATE1(SetDepthBiasEnable, VkBool32)
RC_STATE1(SetRasterizerDiscardEnable, VkBool32)
#define RC_FILL_SetDepthBounds p->a = a, p->b = b;
RC_CALL(SetDepthBounds, (VkCommandBuffer cb, float a, float b), (a, b), (p->a, p->b), float a, b;)
#define RC_FILL_SetDepthBias p->a = a, p->b = b, p->c = c;
RC_CALL(SetDepthBias, (VkCommandBuffer cb, float a, float b, float c), (a, b, c), (p->a, p->b, p->c), float a, b, c;)
#define RC_FILL_SetBlendConstants memcpy(p->v, v, sizeof p->v);
RC_CALL(SetBlendConstants, (VkCommandBuffer cb, const float v[4]), (v), (p->v), float v[4];)
#define RC_FILL_SetStencilOp p->f = f, p->a = a, p->b = b, p->c = c, p->d = d;
RC_CALL(SetStencilOp, (VkCommandBuffer cb, VkStencilFaceFlags f, VkStencilOp a, VkStencilOp b, VkStencilOp c, VkCompareOp d),
        (f, a, b, c, d), (p->f, p->a, p->b, p->c, p->d), VkStencilFaceFlags f; VkStencilOp a, b, c; VkCompareOp d;)
#define RC_FILL2 p->f = f, p->v = v;
#define RC_STATE2(N) RC_CALL(N, (VkCommandBuffer cb, VkStencilFaceFlags f, uint32_t v), (f, v), (p->f, p->v), VkStencilFaceFlags f; uint32_t v;)
#define RC_FILL_SetStencilCompareMask RC_FILL2
#define RC_FILL_SetStencilWriteMask RC_FILL2
#define RC_FILL_SetStencilReference RC_FILL2
RC_STATE2(SetStencilCompareMask)
RC_STATE2(SetStencilWriteMask)
RC_STATE2(SetStencilReference)

// queries
#define RC_FILL_BeginQuery p->q = q, p->i = i, p->f = f;
RC_CALL(BeginQuery, (VkCommandBuffer cb, VkQueryPool q, uint32_t i, VkQueryControlFlags f), (q, i, f), (p->q, p->i, p->f),
        VkQueryPool q; uint32_t i; VkQueryControlFlags f;)
#define RC_FILL_EndQuery p->q = q, p->i = i;
RC_CALL(EndQuery, (VkCommandBuffer cb, VkQueryPool q, uint32_t i), (q, i), (p->q, p->i), VkQueryPool q; uint32_t i;)
#define RC_FILL_ResetQueryPool p->q = q, p->i = i, p->n = n;
RC_CALL(ResetQueryPool, (VkCommandBuffer cb, VkQueryPool q, uint32_t i, uint32_t n), (q, i, n), (p->q, p->i, p->n),
        VkQueryPool q; uint32_t i, n;)
#define RC_FILL_WriteTimestamp p->s = s, p->q = q, p->i = i;
RC_CALL(WriteTimestamp, (VkCommandBuffer cb, VkPipelineStageFlagBits s, VkQueryPool q, uint32_t i), (s, q, i),
        (p->s, p->q, p->i), VkPipelineStageFlagBits s; VkQueryPool q; uint32_t i;)

// copies, clears and barriers: with the one region, range or barrier every call here has
#define RC_FILL_CopyBuffer RC_ONE p->a = a, p->b = b, p->r = *r;
RC_CALL(CopyBuffer, (VkCommandBuffer cb, VkBuffer a, VkBuffer b, uint32_t n, const VkBufferCopy *r), (a, b, n, r),
        (p->a, p->b, 1, &p->r), VkBuffer a, b; VkBufferCopy r;)
#define RC_FILL_CopyBufferToImage RC_ONE p->a = a, p->b = b, p->l = l, p->r = *r;
RC_CALL(CopyBufferToImage, (VkCommandBuffer cb, VkBuffer a, VkImage b, VkImageLayout l, uint32_t n, const VkBufferImageCopy *r),
        (a, b, l, n, r), (p->a, p->b, p->l, 1, &p->r), VkBuffer a; VkImage b; VkImageLayout l; VkBufferImageCopy r;)
#define RC_FILL_CopyImageToBuffer RC_ONE p->a = a, p->l = l, p->b = b, p->r = *r;
RC_CALL(CopyImageToBuffer, (VkCommandBuffer cb, VkImage a, VkImageLayout l, VkBuffer b, uint32_t n, const VkBufferImageCopy *r),
        (a, l, b, n, r), (p->a, p->l, p->b, 1, &p->r), VkImage a; VkImageLayout l; VkBuffer b; VkBufferImageCopy r;)
#define RC_FILL_CopyImage RC_ONE p->a = a, p->la = la, p->b = b, p->lb = lb, p->r = *r;
RC_CALL(CopyImage, (VkCommandBuffer cb, VkImage a, VkImageLayout la, VkImage b, VkImageLayout lb, uint32_t n, const VkImageCopy *r),
        (a, la, b, lb, n, r), (p->a, p->la, p->b, p->lb, 1, &p->r), VkImage a, b; VkImageLayout la, lb; VkImageCopy r;)
#define RC_FILL_BlitImage RC_ONE p->a = a, p->la = la, p->b = b, p->lb = lb, p->r = *r, p->f = f;
RC_CALL(BlitImage, (VkCommandBuffer cb, VkImage a, VkImageLayout la, VkImage b, VkImageLayout lb, uint32_t n, const VkImageBlit *r, VkFilter f),
        (a, la, b, lb, n, r, f), (p->a, p->la, p->b, p->lb, 1, &p->r, p->f), VkImage a, b; VkImageLayout la, lb; VkImageBlit r; VkFilter f;)
#define RC_FILL_ClearColorImage RC_ONE p->a = a, p->l = l, p->v = *v, p->r = *r;
RC_CALL(ClearColorImage, (VkCommandBuffer cb, VkImage a, VkImageLayout l, const VkClearColorValue *v, uint32_t n, const VkImageSubresourceRange *r),
        (a, l, v, n, r), (p->a, p->l, &p->v, 1, &p->r), VkImage a; VkImageLayout l; VkClearColorValue v; VkImageSubresourceRange r;)
#define RC_FILL_ClearDepthStencilImage RC_ONE p->a = a, p->l = l, p->v = *v, p->r = *r;
RC_CALL(ClearDepthStencilImage, (VkCommandBuffer cb, VkImage a, VkImageLayout l, const VkClearDepthStencilValue *v, uint32_t n, const VkImageSubresourceRange *r),
        (a, l, v, n, r), (p->a, p->l, &p->v, 1, &p->r), VkImage a; VkImageLayout l; VkClearDepthStencilValue v; VkImageSubresourceRange r;)
#define RC_FILL_ClearAttachments RC_ONE if (m != 1) rt_fatal("vk: a recorded clear with %u rectangles", m); p->a = *a, p->r = *r;
RC_CALL(ClearAttachments, (VkCommandBuffer cb, uint32_t n, const VkClearAttachment *a, uint32_t m, const VkClearRect *r), (n, a, m, r),
        (1, &p->a, 1, &p->r), VkClearAttachment a; VkClearRect r;)
#define RC_FILL_BindVertexBuffers2 RC_ONE p->i = i, p->b = *b, p->o = *o, p->s = *s;
RC_CALL(BindVertexBuffers2, (VkCommandBuffer cb, uint32_t i, uint32_t n, const VkBuffer *b, const VkDeviceSize *o, const VkDeviceSize *z, const VkDeviceSize *s),
        (i, n, b, o, z, s), (p->i, 1, &p->b, &p->o, NULL, &p->s), uint32_t i; VkBuffer b; VkDeviceSize o, s;)
#define RC_FILL_PushConstants p->l = l, p->f = f, p->o = o, p->n = n; memcpy(p->v, v, n);
RC_CALL(PushConstants, (VkCommandBuffer cb, VkPipelineLayout l, VkShaderStageFlags f, uint32_t o, uint32_t n, const void *v), (l, f, o, n, v),
        (p->l, p->f, p->o, p->n, p->v), VkPipelineLayout l; VkShaderStageFlags f; uint32_t o, n; uint8_t v[128];)

typedef struct {
    RcHdr h;
    VkPipelineStageFlags src, dst;
    VkDependencyFlags dep;
    uint32_t nm, ni;
    VkMemoryBarrier m;
    VkImageMemoryBarrier i;   // (left out when ni is 0)
} RcBarrier;
static void rc_run_barrier(const void *pkt) {
    const RcBarrier *p = pkt;
    vkCmdPipelineBarrier(RC.cb, p->src, p->dst, p->dep, p->nm, &p->m, 0, NULL, p->ni, p->ni ? &p->i : NULL);
}
static void rc_PipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkDependencyFlags dep,
                               uint32_t nm, const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *b, uint32_t ni,
                               const VkImageMemoryBarrier *i) {
    if (!RC_TO(cb) || nm > 1 || nb || ni > 1) {
        if (RC_TO(cb)) rc_drain();
        vkCmdPipelineBarrier(cb, src, dst, dep, nm, m, nb, b, ni, i);
        return;
    }
    RcBarrier *p = rc_new(rc_run_barrier, ni ? sizeof *p : offsetof(RcBarrier, i));
    p->src = src, p->dst = dst, p->dep = dep, p->nm = nm, p->ni = ni;
    if (nm) p->m = *m;
    if (ni) p->i = *i;
    rc_done(p);
}

typedef struct { RcHdr h; VkRenderingInfo ri; uint32_t has; VkRenderingAttachmentInfo a[10]; } RcPass;   // colour, depth, stencil
static void rc_run_pass(const void *pkt) {
    const RcPass *p = pkt;
    VkRenderingInfo ri = p->ri;
    uint32_t n = ri.colorAttachmentCount;
    ri.pColorAttachments = n ? p->a : NULL;
    ri.pDepthAttachment = p->has & 1 ? &p->a[n++] : NULL;
    ri.pStencilAttachment = p->has & 2 ? &p->a[n++] : NULL;
    vkCmdBeginRendering(RC.cb, &ri);
}
static void rc_BeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri) {
    if (!RC_TO(cb)) { vkCmdBeginRendering(cb, ri); return; }
    uint32_t n = ri->colorAttachmentCount, all = n + (ri->pDepthAttachment != NULL) + (ri->pStencilAttachment != NULL);
    RcPass *p = rc_new(rc_run_pass, offsetof(RcPass, a) + all * sizeof p->a[0]);
    p->ri = *ri;
    p->has = (ri->pDepthAttachment ? 1u : 0) | (ri->pStencilAttachment ? 2u : 0);
    if (n) memcpy(p->a, ri->pColorAttachments, n * sizeof p->a[0]);
    if (ri->pDepthAttachment) p->a[n++] = *ri->pDepthAttachment;
    if (ri->pStencilAttachment) p->a[n++] = *ri->pStencilAttachment;
    rc_done(p);
}
static void rc_run_end_pass(const void *pkt) { (void)pkt; vkCmdEndRendering(RC.cb); }
static void rc_EndRendering(VkCommandBuffer cb) {
    if (!RC_TO(cb)) { vkCmdEndRendering(cb); return; }
    rc_done(rc_new(rc_run_end_pass, sizeof(RcHdr)));
}

// ---- the command buffer itself, and its submission
typedef struct { RcHdr h; VkCommandBuffer cb; VkFence fence; } RcCb;
static void rc_cb_begin(VkCommandBuffer cb) {
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                   VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    VKCHECK(vkBeginCommandBuffer(cb, &bi));
    RC.cb = cb, RC.ds = VK_NULL_HANDLE, RC.pl = VK_NULL_HANDLE;
}
static void rc_cb_end(VkCommandBuffer cb, VkFence fence) {
    VKCHECK(vkEndCommandBuffer(cb));
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    VKCHECK((vkQueueSubmit)(g.queue, 1, &si, fence));   // (not the macro: the copies were waited for, on the replay thread)
}
static void rc_run_begin(const void *pkt) { rc_cb_begin(((const RcCb *)pkt)->cb); }
static void rc_run_submit(const void *pkt) { rc_cb_end(((const RcCb *)pkt)->cb, ((const RcCb *)pkt)->fence); }
static void rc_begin(VkCommandBuffer cb) {
    if (RC.on < 0) rc_start();
    if (!RC.on) { rc_cb_begin(cb); return; }
    RcCb *p = rc_new(rc_run_begin, sizeof *p);
    p->cb = cb;
    rc_done(p);
}
// Ends and submits cb. The staging copies it reads are finished first; with the thread on, the submission itself may
// still be ahead when this returns (rc_drain).
static void rc_submit(VkCommandBuffer cb, VkFence fence) {
    cj_wait();
    if (RC.on <= 0) { rc_cb_end(cb, fence); return; }
    RcCb *p = rc_new(rc_run_submit, sizeof *p);
    p->cb = cb, p->fence = fence;
    rc_done(p);
    rc_tell();
}

// fn(command buffer, a copy of the n bytes at arg), in order with the packets
typedef struct { RcHdr h; void (*fn)(VkCommandBuffer, const void *); _Alignas(16) uint8_t arg[]; } RcFn;
static void rc_run_fn(const void *pkt) { ((const RcFn *)pkt)->fn(RC.cb, ((const RcFn *)pkt)->arg); }
static void rc_call(void (*fn)(VkCommandBuffer, const void *), const void *arg, size_t n) {
    if (RC.on <= 0) { fn(g_cb, arg); return; }
    RcFn *p = rc_new(rc_run_fn, offsetof(RcFn, arg) + n);
    p->fn = fn;
    memcpy(p->arg, arg, n);
    rc_done(p);
}

#define vkCmdDraw(...) rc_Draw(__VA_ARGS__)
#define vkCmdDrawIndexed(...) rc_DrawIndexed(__VA_ARGS__)
#define vkCmdBindIndexBuffer(...) rc_BindIndexBuffer(__VA_ARGS__)
#define vkCmdBindPipeline(...) rc_BindPipeline(__VA_ARGS__)
#define vkCmdDispatch(...) rc_Dispatch(__VA_ARGS__)
#define vkCmdDispatchIndirect(...) rc_DispatchIndirect(__VA_ARGS__)
#define vkCmdFillBuffer(...) rc_FillBuffer(__VA_ARGS__)
#define vkCmdSetViewport(...) rc_SetViewport(__VA_ARGS__)
#define vkCmdSetScissor(...) rc_SetScissor(__VA_ARGS__)
#define vkCmdSetPrimitiveTopology(...) rc_SetPrimitiveTopology(__VA_ARGS__)
#define vkCmdSetPrimitiveRestartEnable(...) rc_SetPrimitiveRestartEnable(__VA_ARGS__)
#define vkCmdSetCullMode(...) rc_SetCullMode(__VA_ARGS__)
#define vkCmdSetFrontFace(...) rc_SetFrontFace(__VA_ARGS__)
#define vkCmdSetDepthTestEnable(...) rc_SetDepthTestEnable(__VA_ARGS__)
#define vkCmdSetDepthWriteEnable(...) rc_SetDepthWriteEnable(__VA_ARGS__)
#define vkCmdSetDepthCompareOp(...) rc_SetDepthCompareOp(__VA_ARGS__)
#define vkCmdSetDepthBoundsTestEnable(...) rc_SetDepthBoundsTestEnable(__VA_ARGS__)
#define vkCmdSetStencilTestEnable(...) rc_SetStencilTestEnable(__VA_ARGS__)
#define vkCmdSetDepthBiasEnable(...) rc_SetDepthBiasEnable(__VA_ARGS__)
#define vkCmdSetRasterizerDiscardEnable(...) rc_SetRasterizerDiscardEnable(__VA_ARGS__)
#define vkCmdSetDepthBounds(...) rc_SetDepthBounds(__VA_ARGS__)
#define vkCmdSetDepthBias(...) rc_SetDepthBias(__VA_ARGS__)
#define vkCmdSetBlendConstants(...) rc_SetBlendConstants(__VA_ARGS__)
#define vkCmdSetStencilOp(...) rc_SetStencilOp(__VA_ARGS__)
#define vkCmdSetStencilCompareMask(...) rc_SetStencilCompareMask(__VA_ARGS__)
#define vkCmdSetStencilWriteMask(...) rc_SetStencilWriteMask(__VA_ARGS__)
#define vkCmdSetStencilReference(...) rc_SetStencilReference(__VA_ARGS__)
#define vkCmdBeginQuery(...) rc_BeginQuery(__VA_ARGS__)
#define vkCmdEndQuery(...) rc_EndQuery(__VA_ARGS__)
#define vkCmdResetQueryPool(...) rc_ResetQueryPool(__VA_ARGS__)
#define vkCmdWriteTimestamp(...) rc_WriteTimestamp(__VA_ARGS__)
#define vkCmdCopyBuffer(...) rc_CopyBuffer(__VA_ARGS__)
#define vkCmdCopyBufferToImage(...) rc_CopyBufferToImage(__VA_ARGS__)
#define vkCmdCopyImageToBuffer(...) rc_CopyImageToBuffer(__VA_ARGS__)
#define vkCmdCopyImage(...) rc_CopyImage(__VA_ARGS__)
#define vkCmdBlitImage(...) rc_BlitImage(__VA_ARGS__)
#define vkCmdClearColorImage(...) rc_ClearColorImage(__VA_ARGS__)
#define vkCmdClearDepthStencilImage(...) rc_ClearDepthStencilImage(__VA_ARGS__)
#define vkCmdClearAttachments(...) rc_ClearAttachments(__VA_ARGS__)
#define vkCmdBindVertexBuffers2(...) rc_BindVertexBuffers2(__VA_ARGS__)
#define vkCmdPushConstants(...) rc_PushConstants(__VA_ARGS__)
#define vkCmdPipelineBarrier(...) rc_PipelineBarrier(__VA_ARGS__)
#define vkCmdBeginRendering(...) rc_BeginRendering(__VA_ARGS__)
#define vkCmdEndRendering(...) rc_EndRendering(__VA_ARGS__)
