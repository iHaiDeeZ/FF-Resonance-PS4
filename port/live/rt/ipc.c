// In-process Horizon IPC: SVCs 0x15, 0x1F, 0x21, 0x22, the sm: service manager, CMIF control requests and domains.
// Adapted from TotK Recomp runtime/ipc.c (MIT; itself from MacNativeGames games/totk/runtime/ipc.c @ b75be8c, MIT;
// message framing per libnx sf/hipc.h, cmif.h, tipc.h, ISC, read for the layout only). Added here: CMIF domains
// (ConvertCurrentObjectToDomain, domain requests, object ids in and out, CloseVirtualHandle), which FF's SDK uses for
// lm, appletOE, pctl, time:u, fsp-srv, nifm:u, bsd:s and acc:u0. Reply sizes follow the recorded Switch replies
// (build/live-linux/ipc_ref/services.md): data words = out words + 10, + 14 on a domain.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ipc.h"

#define CMIF_IN_MAGIC 0x49434653u    // "SFCI"
#define CMIF_OUT_MAGIC 0x4f434653u   // "SFCO"
#define POINTER_BUFFER_SIZE 0x400    // what every recorded QueryPointerBufferSize returned
#define MAX_DOMAIN_OBJ 256

enum { T_CLOSE = 2, T_REQUEST = 4, T_CONTROL = 5, T_REQUEST_CTX = 6, T_CONTROL_CTX = 7, T_TIPC_CLOSE = 15,
       T_TIPC_BASE = 16 };

typedef struct Domain {
    IpcObject *obj[MAX_DOMAIN_OBJ];   // index = object id; 0 unused
    int refs;
    PlatMutex lock;
} Domain;

struct IpcSession {
    IpcObject *obj;    // the object a non-domain session talks to
    Domain *dom;       // non-NULL once converted to a domain
    int refs;          // handles to this session (clones share it)
};

static PlatMutex g_lock;
static int g_lock_ready;
static uint64_t g_requests;
static _Thread_local const Cpu *t_req;
static int g_lenient = -1;

static void glock(void) {
    if (!g_lock_ready) {   // first use comes from the guest main thread before any other guest thread exists
        plat_mutex_init(&g_lock);
        g_lock_ready = 1;
    }
    plat_mutex_lock(&g_lock);
}
static void gunlock(void) { plat_mutex_unlock(&g_lock); }

uint64_t ipc_requests(void) { return __atomic_load_n(&g_requests, __ATOMIC_RELAXED); }

// ---- objects and sessions
IpcObject *ipc_object_new(const char *name, IpcHandler handler, void *state, void (*close)(void *state)) {
    IpcObject *o = calloc(1, sizeof *o);
    if (!o) rt_fatal("ipc: object allocation");
    *o = (IpcObject){name, handler, state, close, 0};
    return o;
}

static void obj_ref(IpcObject *o) { __atomic_add_fetch(&o->refs, 1, __ATOMIC_ACQ_REL); }
static void obj_unref(IpcObject *o) {
    if (__atomic_sub_fetch(&o->refs, 1, __ATOMIC_ACQ_REL)) return;
    if (rt_trace & RT_TRACE_IPC) rt_log("ipc: %s released", o->name);
    if (o->close) o->close(o->state);
    free(o);
}

uint32_t ipc_session_new(IpcObject *o) {
    IpcSession *s = calloc(1, sizeof *s);
    if (!s) rt_fatal("ipc: session allocation");
    obj_ref(o);
    s->obj = o;
    s->refs = 1;
    return kern_handle_new(KERN_SESSION, s);
}

static uint32_t session_clone(IpcSession *s) {
    __atomic_add_fetch(&s->refs, 1, __ATOMIC_ACQ_REL);
    return kern_handle_new(KERN_SESSION, s);
}

static void domain_unref(Domain *d) {
    if (__atomic_sub_fetch(&d->refs, 1, __ATOMIC_ACQ_REL)) return;
    for (int i = 1; i < MAX_DOMAIN_OBJ; i++)
        if (d->obj[i]) obj_unref(d->obj[i]);
    free(d);
}

void ipc_handle_closed(int kind, void *obj) {
    if (kind == KERN_TMEM) {
        free(obj);
        return;
    }
    IpcSession *s = obj;
    if (__atomic_sub_fetch(&s->refs, 1, __ATOMIC_ACQ_REL)) return;
    if (rt_trace & RT_TRACE_IPC) rt_log("ipc: session on %s closed", s->obj->name);
    if (s->dom) domain_unref(s->dom);
    obj_unref(s->obj);
    free(s);
}

static uint32_t domain_add(Domain *d, IpcObject *o) {
    plat_mutex_lock(&d->lock);
    for (uint32_t i = 1; i < MAX_DOMAIN_OBJ; i++)
        if (!d->obj[i]) {
            obj_ref(o);
            d->obj[i] = o;
            plat_mutex_unlock(&d->lock);
            return i;
        }
    rt_fatal("ipc: domain full (%d objects)", MAX_DOMAIN_OBJ);
}

static IpcObject *domain_get(Domain *d, uint32_t id) {
    plat_mutex_lock(&d->lock);
    IpcObject *o = id < MAX_DOMAIN_OBJ ? d->obj[id] : NULL;
    plat_mutex_unlock(&d->lock);
    return o;
}

static void domain_close(Domain *d, uint32_t id) {
    plat_mutex_lock(&d->lock);
    IpcObject *o = id < MAX_DOMAIN_OBJ ? d->obj[id] : NULL;
    if (o) d->obj[id] = NULL;
    plat_mutex_unlock(&d->lock);
    if (o) obj_unref(o);
    else rt_log("ipc: domain close of unknown object %u", id);
}

// ---- helpers for services
void ipc_backtrace(void) {
    if (t_req) kern_backtrace(t_req);
}

void *ipc_guest(uint64_t addr, uint64_t size) {
    if ((!addr && size) || addr + size < addr || addr + size > RT_ADDRESS_LIMIT) {
        ipc_backtrace();
        rt_fatal("ipc: client buffer %#llx+%#llx", (unsigned long long)addr, (unsigned long long)size);
    }
    return (void *)(uintptr_t)addr;
}

const void *ipc_arg(const IpcRequest *rq, uint32_t off, uint32_t n) {
    static const uint8_t zero[64];
    if (off + n > rq->data_size) {
        rt_log("ipc: command %u argument %u+%u beyond %u bytes (read as zero)", rq->cmd, off, n, rq->data_size);
        return zero;
    }
    return rq->data + off;
}

void ipc_out(IpcResponse *rs, const void *p, uint32_t n) {
    if (rs->data_size + n > sizeof rs->data) rt_fatal("ipc: response larger than %u bytes", (unsigned)sizeof rs->data);
    memcpy(rs->data + rs->data_size, p, n);
    rs->data_size += n;
}

void ipc_out_copy(IpcResponse *rs, uint32_t h) {
    if (rs->ncopy == 8) rt_fatal("ipc: more than 8 copy handles");
    rs->copy[rs->ncopy++] = h;
}

void ipc_out_move(IpcResponse *rs, uint32_t h) {
    if (rs->nmove == 8) rt_fatal("ipc: more than 8 move handles");
    rs->move[rs->nmove++] = h;
}

void ipc_out_object(IpcResponse *rs, IpcObject *o) {
    if (rs->session && rs->session->dom) {
        if (rs->nobj == IPC_MAX_OBJ) rt_fatal("ipc: more than %d out objects", IPC_MAX_OBJ);
        rs->obj[rs->nobj++] = domain_add(rs->session->dom, o);
    } else {
        ipc_out_move(rs, ipc_session_new(o));
    }
}

IpcObject *ipc_in_object(const IpcRequest *rq, int i) {
    return i < (int)rq->nobj && rq->session && rq->session->dom ? domain_get(rq->session->dom, rq->obj[i]) : NULL;
}

IpcBuffer ipc_in_buf(const IpcRequest *rq, int i) {
    if (i < (int)rq->na && rq->a[i].size) return rq->a[i];
    if (i < (int)rq->nx && rq->x[i].size) return rq->x[i];
    return (IpcBuffer){0, 0, 0};
}

IpcBuffer ipc_out_buf(const IpcRequest *rq, int i) {
    if (i < (int)rq->nb && rq->b[i].size) return rq->b[i];
    if (i < (int)rq->nc && rq->c[i].size) return rq->c[i];
    return (IpcBuffer){0, 0, 0};
}

void ipc_unimplemented(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    if (g_lenient < 0) {
        const char *e = plat_getenv("FF_IPC_LENIENT");
        g_lenient = e && *e == '1';
    }
    rt_logf("ipc: %s command %u is not implemented (data %u bytes:", o->name, rq->cmd, rq->data_size);
    for (uint32_t i = 0; i < rq->data_size && i < 32; i += 4) {
        uint32_t w = 0;
        memcpy(&w, rq->data + i, rq->data_size - i >= 4 ? 4 : rq->data_size - i);
        rt_logf(" %08x", w);
    }
    rt_logf("; x%u a%u b%u w%u c%u, pid %d, copy %u move %u, objects %u)\n", rq->nx, rq->na, rq->nb, rq->nw, rq->nc,
            rq->has_pid, rq->ncopy, rq->nmove, rq->nobj);
    ipc_backtrace();
    if (!g_lenient) rt_fatal("ipc: %s command %u is not implemented", o->name, rq->cmd);
    rs->result = 0;
}

// ---- HIPC framing
static uint64_t static_addr(const uint32_t *d) {
    return d[1] | ((uint64_t)((d[0] >> 12) & 0xf) << 32) | ((uint64_t)((d[0] >> 6) & 0x3f) << 36);
}
static uint64_t buffer_addr(const uint32_t *d) {
    return d[1] | ((uint64_t)((d[2] >> 28) & 0xf) << 32) | ((uint64_t)((d[2] >> 2) & 0x3fffff) << 36);
}
static uint64_t buffer_size(const uint32_t *d) { return d[0] | ((uint64_t)((d[2] >> 24) & 0xf) << 32); }

static void parse(const uint32_t *m, IpcRequest *rq, const uint32_t **data_words, unsigned *ndata) {
    memset(rq, 0, sizeof *rq);
    rq->type = m[0] & 0xffff;
    rq->nx = (m[0] >> 16) & 0xf;
    rq->na = (m[0] >> 20) & 0xf;
    rq->nb = (m[0] >> 24) & 0xf;
    rq->nw = (m[0] >> 28) & 0xf;
    *ndata = m[1] & 0x3ff;
    unsigned recv_mode = (m[1] >> 10) & 0xf, special = m[1] >> 31;
    if (rq->nx > IPC_MAX_BUF || rq->na > IPC_MAX_BUF || rq->nb > IPC_MAX_BUF || rq->nw > IPC_MAX_BUF)
        rt_fatal("ipc: too many buffers (x%u a%u b%u w%u)", rq->nx, rq->na, rq->nb, rq->nw);
    const uint32_t *p = m + 2;
    if (special) {
        uint32_t h = *p++;
        rq->has_pid = h & 1;
        rq->ncopy = (h >> 1) & 0xf;
        rq->nmove = (h >> 5) & 0xf;
        if (rq->ncopy > 8 || rq->nmove > 8) rt_fatal("ipc: too many handles (copy %u move %u)", rq->ncopy, rq->nmove);
        if (rq->has_pid) {
            memcpy(&rq->pid, p, 8);
            p += 2;
        }
        for (unsigned i = 0; i < rq->ncopy; i++) rq->copy[i] = *p++;
        for (unsigned i = 0; i < rq->nmove; i++) rq->move[i] = *p++;
    }
    for (unsigned i = 0; i < rq->nx; i++, p += 2) rq->x[i] = (IpcBuffer){static_addr(p), p[0] >> 16, p[0] & 0x3f};
    IpcBuffer *lists[3] = {rq->a, rq->b, rq->w};
    unsigned counts[3] = {rq->na, rq->nb, rq->nw};
    for (unsigned k = 0; k < 3; k++)
        for (unsigned i = 0; i < counts[k]; i++, p += 3) lists[k][i] = (IpcBuffer){buffer_addr(p), buffer_size(p), i};
    *data_words = p;
    const uint32_t *recv = p + *ndata;
    rq->nc = recv_mode == 2 ? 1 : recv_mode > 2 ? recv_mode - 2 : 0;
    if (rq->nc > IPC_MAX_BUF) rt_fatal("ipc: %u receive buffers", rq->nc);
    for (unsigned i = 0; i < rq->nc; i++, recv += 2)
        rq->c[i] = (IpcBuffer){recv[0] | ((uint64_t)(recv[1] & 0xffff) << 32), recv[1] >> 16, i};
}

static void respond(uint32_t *m, int tipc, int domain, const IpcResponse *rs) {
    uint32_t out[IPC_MSG_BYTES / 4];
    memset(out, 0, sizeof out);
    unsigned special = rs->ncopy || rs->nmove;
    uint32_t *p = out + 2;
    if (special) {
        *p++ = (rs->ncopy << 1) | (rs->nmove << 5);
        for (unsigned i = 0; i < rs->ncopy; i++) *p++ = rs->copy[i];
        for (unsigned i = 0; i < rs->nmove; i++) *p++ = rs->move[i];
    }
    uint8_t *words = (uint8_t *)p;
    unsigned nwords;
    if (tipc) {
        memcpy(words, &rs->result, 4);
        memcpy(words + 4, rs->data, rs->data_size);
        nwords = (4 + rs->data_size + 3) / 4;
    } else {
        uint8_t *payload = (uint8_t *)out + (((words - (uint8_t *)out) + 15) & ~15);
        if (domain) {
            uint32_t dh[4] = {rs->nobj, 0, 0, 0};
            memcpy(payload, dh, 16);
            payload += 16;
        }
        uint32_t h[4] = {CMIF_OUT_MAGIC, 0, rs->result, 0};
        memcpy(payload, h, 16);
        memcpy(payload + 16, rs->data, rs->data_size);
        uint32_t outw = (rs->data_size + 3) / 4;
        if (domain) memcpy(payload + 16 + outw * 4, rs->obj, rs->nobj * 4);
        nwords = outw + (domain ? 14 + rs->nobj : 10);
        if ((size_t)(payload - (uint8_t *)out) + 16 + (outw + rs->nobj) * 4 > IPC_MSG_BYTES)
            rt_fatal("ipc: response exceeds the message buffer");
    }
    out[0] = 0;
    out[1] = (nwords & 0x3ff) | (special ? 1u << 31 : 0);
    memcpy(m, out, IPC_MSG_BYTES);
}

static void control(IpcSession *s, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: {   // ConvertCurrentObjectToDomain -> object id
        if (s->dom) rt_fatal("ipc: %s is already a domain", s->obj->name);
        Domain *d = calloc(1, sizeof *d);
        if (!d) rt_fatal("ipc: domain allocation");
        plat_mutex_init(&d->lock);
        d->refs = 1;
        s->dom = d;
        uint32_t id = domain_add(d, s->obj);
        ipc_out_u32(rs, id);
        return;
    }
    case 1: {   // CopyFromCurrentDomain(object id) -> move handle to a session on that object
        IpcObject *o = s->dom ? domain_get(s->dom, ipc_u32(rq, 0)) : NULL;
        if (!o) rt_fatal("ipc: CopyFromCurrentDomain(%u) on %s", ipc_u32(rq, 0), s->obj->name);
        ipc_out_move(rs, ipc_session_new(o));
        return;
    }
    case 2: case 4: ipc_out_move(rs, session_clone(s)); return;   // CloneCurrentObject(Ex)
    case 3: ipc_out_u32(rs, POINTER_BUFFER_SIZE); return;          // QueryPointerBufferSize (u16 + pad on hardware)
    default:
        ipc_backtrace();
        rt_fatal("ipc: %s control command %u is not implemented", s->obj->name, rq->cmd);
    }
}

static void trace(IpcObject *o, const char *kind, const IpcRequest *rq, const IpcResponse *rs) {
    char d[200];
    rt_log("ipc: %s %s %u -> %#x (out %u bytes, copy %u move %u obj %u) from %s", o->name, kind, rq->cmd, rs->result,
           rs->data_size, rs->ncopy, rs->nmove, rs->nobj, t_req ? ldr_describe(t_req->x[30], d, sizeof d) : "host");
}

static void dispatch(IpcSession *s, uint32_t *m) {
    IpcRequest rq;
    const uint32_t *words;
    unsigned ndata;
    parse(m, &rq, &words, &ndata);
    if (rq.type == T_CLOSE || rq.type == T_TIPC_CLOSE) return;
    __atomic_fetch_add(&g_requests, 1, __ATOMIC_RELAXED);
    IpcResponse rs;
    memset(&rs, 0, sizeof rs);
    rs.session = s;
    int tipc = rq.type >= T_TIPC_BASE;
    const uint8_t *bytes = (const uint8_t *)words, *end = bytes + ndata * 4;
    if (tipc) {
        rq.cmd = rq.type - T_TIPC_BASE;
        rq.data = bytes;
        rq.data_size = (uint32_t)(end - bytes);
        s->obj->handler(s->obj, &rq, &rs);
        if (rt_trace & RT_TRACE_IPC) trace(s->obj, "tipc", &rq, &rs);
        respond(m, 1, 0, &rs);
        return;
    }
    if (rq.type != T_REQUEST && rq.type != T_REQUEST_CTX && rq.type != T_CONTROL && rq.type != T_CONTROL_CTX) {
        rt_logf("ipc: %s message type %u:", s->obj->name, rq.type);
        for (unsigned i = 0; i < 16; i++) rt_logf(" %08x", m[i]);
        rt_log_raw("\n", 1);
        ipc_backtrace();
        rt_fatal("ipc: %s message type %u is not implemented", s->obj->name, rq.type);
    }
    const uint8_t *payload = (const uint8_t *)m + (((bytes - (const uint8_t *)m) + 15) & ~15);
    int control_msg = rq.type == T_CONTROL || rq.type == T_CONTROL_CTX;
    IpcObject *target = s->obj;
    int domain = s->dom && !control_msg;
    if (domain) {
        // Domain header: u8 type (1 request, 2 close), u8 input objects, u16 data size, u32 object id, pad, token.
        uint8_t dtype = payload[0], nin = payload[1];
        uint16_t dsize;
        uint32_t id;
        memcpy(&dsize, payload + 2, 2);
        memcpy(&id, payload + 4, 4);
        if (dtype == 2) {
            if (rt_trace & RT_TRACE_IPC) rt_log("ipc: %s domain close of object %u", s->obj->name, id);
            domain_close(s->dom, id);
            respond(m, 0, 1, &rs);
            return;
        }
        if (dtype != 1) rt_fatal("ipc: %s domain message type %u", s->obj->name, dtype);
        target = domain_get(s->dom, id);
        if (!target) {
            ipc_backtrace();
            rt_fatal("ipc: %s: domain object %u does not exist", s->obj->name, id);
        }
        const uint8_t *cmif = payload + 16;
        rq.session = s;
        rq.nobj = nin > IPC_MAX_OBJ ? IPC_MAX_OBJ : nin;
        memcpy(rq.obj, cmif + dsize, rq.nobj * 4);
        payload = cmif;
        end = cmif + dsize;
    }
    uint32_t h[4];
    memcpy(h, payload, 16);
    if (h[0] != CMIF_IN_MAGIC) {
        ipc_backtrace();
        rt_fatal("ipc: %s: CMIF magic %#x", target->name, h[0]);
    }
    rq.cmd = h[2];
    rq.data = payload + 16;
    rq.data_size = payload + 16 <= end ? (uint32_t)(end - payload - 16) : 0;
    if (control_msg) control(s, &rq, &rs);
    else target->handler(target, &rq, &rs);
    if (rt_trace & RT_TRACE_IPC) trace(target, control_msg ? "control" : domain ? "domain" : "cmd", &rq, &rs);
    respond(m, 0, domain, &rs);
}

// ---- sm: (TIPC as the SDK speaks it since 12.0.0, and CMIF)
static void sm_handler(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: return;   // RegisterClient(pid)
    case 1: {         // GetServiceHandle(name)
        char name[9] = {0};
        memcpy(name, ipc_arg(rq, 0, 8), 8);
        IpcObject *svc = services_open(name);
        if (!svc) {
            ipc_backtrace();
            rt_fatal("sm: service \"%s\" is not implemented", name);
        }
        ipc_out_move(rs, ipc_session_new(svc));
        rt_log("sm: opened %s", name);
        return;
    }
    default: ipc_unimplemented(o, rq, rs);
    }
}

// ---- SVCs
int ipc_svc(Cpu *c, uint32_t imm) {
    uint64_t *x = c->x;
    switch (imm) {
    case 0x1F: {   // ConnectToNamedPort(x1 name -> w1 handle)
        char name[13] = {0};
        const char *p = (const char *)(uintptr_t)x[1];
        for (int i = 0; i < 12 && p[i]; i++) name[i] = p[i];
        if (strcmp(name, "sm:")) {
            t_req = c;
            ipc_backtrace();
            rt_fatal("ConnectToNamedPort(\"%s\"): only sm: is served", name);
        }
        x[0] = 0;
        x[1] = ipc_session_new(ipc_object_new("sm:", sm_handler, NULL, NULL));
        rt_log("ipc: connected to sm:");
        return 1;
    }
    case 0x21: case 0x22: {   // SendSyncRequest(w0 handle) / WithUserBuffer(x0 buffer, x1 size, w2 handle)
        uint32_t h = (uint32_t)(imm == 0x21 ? x[0] : x[2]);
        IpcSession *s = kern_handle_get(h, KERN_SESSION);
        if (!s) {
            rt_log("ipc: svc %#x on %#x, not a session handle", imm, h);
            x[0] = IPC_R_BAD_HANDLE;
            return 1;
        }
        uint32_t *m = (uint32_t *)(uintptr_t)(imm == 0x21 ? c->tpidrro : x[0]);
        const Cpu *outer = t_req;
        t_req = c;
        dispatch(s, m);
        t_req = outer;
        x[0] = 0;
        return 1;
    }
    case 0x15: {   // CreateTransferMemory(x1 address, x2 size, w3 permission -> w1 handle)
        if ((x[1] & 0xfff) || x[1] + x[2] < x[1] || x[1] + x[2] > RT_ADDRESS_LIMIT) {
            x[0] = KERN_R_INVALID_ADDRESS;
            return 1;
        }
        if (!x[2] || (x[2] & 0xfff)) {
            x[0] = KERN_R_INVALID_SIZE;
            return 1;
        }
        IpcTransferMemory *t = malloc(sizeof *t);
        if (!t) rt_fatal("ipc: transfer memory allocation");
        *t = (IpcTransferMemory){x[1], x[2], (uint32_t)x[3]};
        x[0] = 0;
        x[1] = kern_handle_new(KERN_TMEM, t);
        return 1;
    }
    }
    return 0;
}

// ---- host-side requests (test_ipc_conformance.c): a message on a session handle, as a guest SendSyncRequest would
// send it, from a host thread.
int ipc_host_request(uint32_t handle, uint32_t *msg) {
    IpcSession *s = kern_handle_get(handle, KERN_SESSION);
    if (!s) return -1;
    dispatch(s, msg);
    return 0;
}

uint32_t ipc_sm_connect(void) { return ipc_session_new(ipc_object_new("sm:", sm_handler, NULL, NULL)); }
