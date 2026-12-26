// In-process Horizon IPC for host services: requests from the lifted SDK's sf/hipc client, answered in place in the
// caller's message buffer. Adapted from TotK Recomp runtime/ipc.h (MIT), with CMIF domains added.
#pragma once
#include "rt.h"

#define IPC_MSG_BYTES 0x100
#define IPC_MAX_BUF 8
#define IPC_MAX_OBJ 8
#define IPC_R_BAD_HANDLE 0xE401u

typedef struct { uint64_t addr, size; uint32_t index; } IpcBuffer;

typedef struct IpcObject IpcObject;
typedef struct IpcSession IpcSession;

typedef struct {
    uint32_t type, cmd;
    uint32_t nx, na, nb, nw, nc;
    IpcBuffer x[IPC_MAX_BUF], a[IPC_MAX_BUF], b[IPC_MAX_BUF], w[IPC_MAX_BUF], c[IPC_MAX_BUF];
    int has_pid;
    uint64_t pid;
    uint32_t ncopy, nmove, copy[8], move[8];
    uint32_t nobj, obj[IPC_MAX_OBJ];       // domain input objects
    IpcSession *session;                   // the one the request came on (ipc_in_object)
    const uint8_t *data;                   // command arguments (after the CMIF header)
    uint32_t data_size;
} IpcRequest;

typedef struct {
    uint32_t result;
    uint32_t ncopy, nmove, copy[8], move[8];
    uint32_t nobj, obj[IPC_MAX_OBJ];       // domain output objects
    uint8_t data[0xC0];
    uint32_t data_size;
    // set by the framework: where new sub-objects go
    IpcSession *session;
} IpcResponse;

typedef void (*IpcHandler)(IpcObject *o, const IpcRequest *rq, IpcResponse *rs);

// A service object: the root of a session, or a sub-object returned by a command (a domain object or a session).
struct IpcObject {
    const char *name;
    IpcHandler handler;
    void *state;
    void (*close)(void *state);
    int refs;
};

IpcObject *ipc_object_new(const char *name, IpcHandler handler, void *state, void (*close)(void *state));
uint32_t ipc_session_new(IpcObject *o);           // a handle to a new session on o (takes a reference)
// Returns a sub-object from the command being served: a domain object id on a domain session, else a move handle.
void ipc_out_object(IpcResponse *rs, IpcObject *o);
// Input object i of the command being served (domain sessions only), NULL if there is none. It belongs to its session.
IpcObject *ipc_in_object(const IpcRequest *rq, int i);
void ipc_out_copy(IpcResponse *rs, uint32_t h);   // copy handle
void ipc_out_move(IpcResponse *rs, uint32_t h);   // move handle
void ipc_out(IpcResponse *rs, const void *p, uint32_t n);
#define IPC_OUT(rs, v) ipc_out(rs, &(v), sizeof(v))
static inline void ipc_out_u32(IpcResponse *rs, uint32_t v) { IPC_OUT(rs, v); }
static inline void ipc_out_u64(IpcResponse *rs, uint64_t v) { IPC_OUT(rs, v); }
const void *ipc_arg(const IpcRequest *rq, uint32_t off, uint32_t n);
static inline uint32_t ipc_u32(const IpcRequest *rq, uint32_t off) { uint32_t v; memcpy(&v, ipc_arg(rq, off, 4), 4); return v; }
static inline uint64_t ipc_u64(const IpcRequest *rq, uint32_t off) { uint64_t v; memcpy(&v, ipc_arg(rq, off, 8), 8); return v; }
void *ipc_guest(uint64_t addr, uint64_t size);    // checked guest pointer of a client buffer
// The client buffer of a "Auto" buffer (A/X or B/C pair): the first non-empty of the two.
IpcBuffer ipc_in_buf(const IpcRequest *rq, int i);
IpcBuffer ipc_out_buf(const IpcRequest *rq, int i);
// Unknown command: logged with its shape and the guest backtrace; fatal unless FF_IPC_LENIENT=1 (then result 0).
void ipc_unimplemented(IpcObject *o, const IpcRequest *rq, IpcResponse *rs);
void ipc_backtrace(void);
uint64_t ipc_requests(void);

// Services (services.c, fs.c): the sm: name -> root object factory.
IpcObject *services_open(const char *name);
void services_init(void);
IpcObject *fs_open_service(void);

// Host-side IPC for tests (test_ipc_conformance.c): a 0x100-byte message on a session handle, answered in place
// (-1: not a session); a new session on sm:.
int ipc_host_request(uint32_t handle, uint32_t *msg);
uint32_t ipc_sm_connect(void);
