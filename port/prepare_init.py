"""Prepare relocated guest images and SDK startup or isolated main DT_INIT checkpoints for this build."""
import json
import re
import struct
import sys
from pathlib import Path

import unicorn
from unicorn import arm64_const as reg

sys.path.insert(0, "references/totk/recomp")
from romfs import RomFS
from nso import Nso
from lifter import Lifter

out = Path(sys.argv[1])
out.mkdir(parents=True, exist_ok=True)
exefs = Path("input/extracted/0100606026F12000/exefs")
layout = json.loads(Path("build/lifted/layout.json").read_text())
modules = [(r["name"], int(r["base"], 16), Nso(exefs/r["name"])) for r in layout]
exports = {}
for strength in (1, 2):  # Strong symbols take precedence over weak ones.
    for name, base, module in modules:
        for sym, info, section, value, size in module.syms:
            if section and sym and info >> 4 == strength:
                exports.setdefault(sym, value if section == 0xfff1 else base + value)

emu = unicorn.Uc(unicorn.UC_ARCH_ARM64, unicorn.UC_MODE_ARM)
for name, base, module in modules:
    weak = set()
    for offset, kind, index, addend in module.relocs:
        if offset + 8 > len(module.image):
            raise ValueError((name, offset))
        if kind == 1027:
            value = base + addend
        elif kind in (257, 1025, 1026):
            sym, info, section, value, _ = module.syms[index]
            if section:
                value += 0 if section == 0xfff1 else base
            elif sym in exports:
                value = exports[sym]
            elif info >> 4 == 2:
                value = 0
                weak.add(sym)
            else:
                raise ValueError(f"Unresolved {name}: {sym}")
            value += addend
        else:
            raise ValueError((name, kind))
        struct.pack_into("<Q", module.image, offset, value & ((1 << 64)-1))
    (out/name).write_bytes(module.image)
    emu.mem_map(base, len(module.image))
    emu.mem_write(base, bytes(module.image))
    print(name, len(module.relocs), "relocations;", len(weak), "absent weak symbols")

name, base, module = modules[0]
startup = "--main-only" not in sys.argv
entry = exports["_ZN2nn4init5StartEmmPFvvES2_S2_"] if startup else base + module.dyn[12]
# Synthetic callback addresses and deterministic GetInfo values for this probe only.
initial = {0: 0x101, 2: 0x30000000, 3: 0x30000004, 4: 0x30000008, 30: 0x3000000c} if startup else {}
for i, value in initial.items():
    emu.reg_write(getattr(reg, f"UC_ARM64_REG_X{i}"), value)
regions = {0: 7, 2: 0x1000000000, 3: 0x1000000000, 4: 0x80000000, 5: 0x40000000,
           12: 0x8000000, 13: 0x7ff8000000, 14: 0x20000000, 15: 0x10000000}
entropy = {0:0x23456789,1:0xabcdef01,2: 0x12345678, 3: 0x87654321}
stack = 0x20000000
stack_size, = struct.unpack_from("<I",(exefs/"main.npdm").read_bytes(),0x1c)
assert 0 < stack_size <= 0x1000000 and not stack_size%4096
emu.mem_map(stack, stack_size)
emu.reg_write(reg.UC_ARM64_REG_SP, stack+stack_size)
# Discover the executed blocks using the original instructions. Every translated
# branch still computes its own destination at runtime.
tlr = 0x31000000
thread = tlr + 0x200
handle = 0x101
emu.mem_map(tlr, 4096)
if not startup:
    emu.mem_write(tlr + 0x1f8, struct.pack("<Q", thread))
    emu.mem_write(thread + 0x1b0, struct.pack("<I", handle))
emu.reg_write(reg.UC_ARM64_REG_TPIDRRO_EL0, tlr)
sites = {}
changed = set()
service = []
tls_reads = []
info_reply = {}
info_types = []
# Modeled process budget for this startup fixture.
guest_budget = 1 << 30
npdm = (exefs/"main.npdm").read_bytes()
if len(npdm) < 0x80 or npdm[:4] != b"META":
    raise ValueError("Invalid process metadata")
priority = npdm[0xe]
if priority >= 64:
    raise ValueError("Invalid main thread priority")
resource_budget, = struct.unpack_from("<I", npdm, 0x14)
print("NPDM resource budget", resource_budget)
# Describe guest ranges only. Querying a gap must never map it.
limit = regions[12] + regions[13]
mapped = [(stack, stack+stack_size, 11, 3), (tlr, tlr+4096, 12, 3)]
if startup:
    emu.mem_map(initial[2], 4096, unicorn.UC_PROT_EXEC)
    # Relocation is complete. loader_ready only returns to the SDK.
    emu.mem_write(initial[2], struct.pack("<I", 0xd65f03c0))
    mapped.append((initial[2], initial[2]+4096, 16, 0))
for _, start, m in modules:
    ro, rw = start+m.rodata[0], start+m.data[0]
    mapped.extend([(start, ro, 3, 5), (ro, rw, 3, 1), (rw, start+len(m.image), 4, 3)])
mapped.sort()
last = 0
for lo, hi, state, perm in mapped:
    assert last <= lo < hi <= limit and not ((lo | hi) & 4095)
    last = hi

def query_region(address):
    end = 0
    for lo, hi, state, perm in mapped:
        if address < lo:
            return end, lo-end, 0, 0
        if address < hi:
            return lo, hi-lo, state, perm
        end = hi
    if address < limit:
        return end, limit-end, 0, 0
    return limit, (1 << 64)-limit, 16, 0

queries = []
loader_returns = []
ticks = []
pending_counter = None
ipc_calls = []
closed = []
extra_names = [b"aoc:u",b"ectx:aw",b"pctl",b"pctl:s",b"pctl:a",b"pctl:r",b"time:u"]
opened = {}
def extra_reply(h,m):
    # Only the startup interfaces actually requested by this executable.
    magic, out = 0x49434653, 0x4f434653
    if h==0x110 and m[0]==6 and m[5]==2 and m[10]==0:
        assert m[1]==12 and m[8]==magic
        return [0,23,0,0,0,0,0,0,out,0,0,0,0x435455]+[0]*8
    if h==0x110 and m[0] in (0x1000006,0x100006):
        dst=m[3]|((m[4]>>2&7)<<36)|((m[4]>>28)<<32)
        assert m[2]==0x4000 and m[9]==2 and m[12]==magic
        assert main_base+main_image.data[0]<=dst<=main_base+len(main_image.image)-16384
        if m[0]==0x1000006:
            assert m[14]==4 and m[16]==0x435455
            emu.mem_write(dst,struct.pack("<iii",0,1,4).ljust(16384,bytes(1)))
            changed.update(range(dst&~4095,dst+16384,4096))
            return [0,14,0,0,0,0,0,0,out,0,0,0]
        assert m[14]==100 and m[16:18]==(0,0)
        import datetime
        t=datetime.datetime.fromtimestamp(0,datetime.timezone.utc)
        raw=struct.pack("<H6BII8sIi",t.year,t.month,t.day,t.hour,t.minute,t.second,0,(t.weekday()+1)%7,t.timetuple().tm_yday-1,b"UTC",0,0)
        return [0,22,0,0,0,0,0,0,out,0,0,0,*struct.unpack("<8I",raw)]
    if h == 0x102:
        assert m[:2] == (17,2)
        name = struct.pack("<II",*m[2:4]).rstrip(bytes(1))
        assert name == extra_names[len(opened)]
        new = 0x10a + len(opened)
        opened[new] = name
        return [0,0x80000001,32,new,0]
    assert h in opened and h not in closed
    if m[:2] == (7,8):
        assert m[4:6] == (magic,1) and m[6] in (3,0)
        return [0,11,0,0,out,0,0,0,1024 if m[6]==3 else 1]
    if m[0] == 2 or (m[:2]==(6,8) and m[4]==2):
        assert h in (0x10d,0x10e,0x10f)
        return []
    if m[:2] == (6,0x8000000e):
        assert 0x10c <= h <= 0x10f and m[2]==1 and m[8:10]==(0x180001,1)
        assert m[12:15]==(magic,1,1)
        return [0,15,0,0,1,0,0,0,out,0,0,0,2]
    assert m[:2]==(6,12) and m[4]==0x100001 and m[8:10]==(magic,1)
    if h == 0x10c:
        assert m[5]==2 and m[10]==1
        return [0,14,0,0,0,0,0,0,out,0,0,0]
    assert h==0x110 and m[5]==1 and m[10] in (3,20)
    if m[10]==3: return [0,15,0,0,1,0,0,0,out,0,0,0,2]
    return [0,0x8000000c,2,0x111,0,0,0,0,out,0,0,0]

physical = {}
worker = {}
proxy_requests = [(2,20,3),(2,11,4),(2,0,5),(2,1,6),(2,2,7),(7,1,0),
                  (2,3,8),(2,4,9),(2,1000,10),(5,900,0),(6,91,0),(3,130,0)]
def ipc_reply(uc):
    h = uc.reg_read(reg.UC_ARM64_REG_X0)
    m = struct.unpack("<64I", uc.mem_read(tlr,256))
    magic = 0x49434653
    out = 0x4f434653
    i = len(ipc_calls)
    if i == 0:
        assert h == 0x102 and m[:3] == (16,0x80000000,1)
        reply = [0,1,0]
    elif i >= 28:
        reply = extra_reply(h,m)
    elif i >= 26:
        assert h==0x105 and m[:2]==(6,13) and m[5]==6 and m[8:10]==(magic,1)
        assert (m[4],m[10],m[12]) == [(0x130001,13,65536),(0x110001,16,0)][i-26]
        reply = [0,14,0,0,0,0,0,0,out,0,0,0]
    elif i >= 22:
        obj,cmd = [(5,0),(5,1),(5,9),(7,10)][i-22]
        assert h == 0x105 and m[:2] == (6,12) and m[4:6] == (0x100001,obj)
        assert m[8:11] == (magic,1,cmd)
        reply = [0,14,0,0,0,0,0,0,out,0,0,0]
        if i == 22:
            reply[1:4] = [0x8000000c,2,0x109]
        elif i < 25:
            reply[1] = 15
            reply.append(15 if i == 23 else 1)
    elif i >= 10:
        obj,cmd,child = proxy_requests[i-10]
        assert h == 0x105 and m[:2] == (6,12) and m[4:6] == (0x100001,obj)
        assert m[8:11] == (magic,1,cmd)
        reply = [0,14,0,0,0,0,0,0,out,0,0,0]
        if child:
            reply[1],reply[4] = 15,1
            reply.append(child)
        elif obj == 7:
            reply[1] = 16
            reply.extend([1,0])
        elif obj in (6,3):
            reply[1:4] = [0x8000000c,2,0x106 if obj==6 else 0x107]
    elif i in (1,5,6):
        name, session = {1:(b"lm",0x103),5:(b"apm",0x104),6:(b"appletOE",0x105)}[i]
        assert h == 0x102 and m[:2] == (17,2) and uc.mem_read(tlr+8,8) == name.ljust(8,bytes(1))
        reply = [0,0x80000001,32,session,0]
    else:
        assert h == (0x103 if i < 5 else 0x105)
        if i in (2,3,7,8):
            cmd = 3 if i in (2,7) else 0
            assert m[:2] == (7,8) and m[4:7] == (magic,1,cmd)
            reply = [0,11,0,0,out,0,0,0,1024 if cmd else 1]
        else:
            assert m[:3] == (6,0x8000000e,1 if i==4 else 3)
            assert m[8:10] == (0x180001,1) and m[12:15] == (magic,1,0)
            if i == 9: assert m[5] == 0xffff8001
            reply = [0,15,0,0,1,0,0,0,out,0,0,0,2]
    if len(ipc_calls)>=66: print("extra IPC",hex(h),m[:18])
    ipc_calls.append(h)
    uc.mem_write(tlr,struct.pack("<64I",*(reply+[0]*(64-len(reply)))))
    changed.add(tlr)
    uc.reg_write(reg.UC_ARM64_REG_X0,0)

hid_base=0
clock_base = 0
clock_reads = []
clock_data = bytearray(4096)
# Stable epoch and source ID in both copies of the user/network contexts.
for offset in (0x40,0x60,0x88,0xa8):
    struct.pack_into("<qqQQ",clock_data,offset,1704067200,0,1,0)
main_base, main_image = modules[0][1:]
main_init = main_base + main_image.dyn[12]
ctor_goal=main_image.dyn[27]//8
constructors=struct.unpack(f"<{ctor_goal}Q",emu.mem_read(main_base+main_image.dyn[25],8*(ctor_goal)))
ctor_ids={addr:i for i,addr in enumerate(constructors)}
assert len(ctor_ids)==len(constructors)
ctor_trace = []
ctor_returns = 0
extra_calls = {}
extra_done = [0,0]
extra_inits = []
for j, (_,b,m) in enumerate(modules[1:]):
    extra_inits.append(b+m.dyn[12])
    arr = struct.unpack(f"<{m.dyn[27]//8}Q",emu.mem_read(b+m.dyn[25],m.dyn[27]))
    extra_calls[(0x7009c00168,0x700a400548)[j]]=(j,arr)

target = initial[3] if startup else 0x700a546c60
fast="--fast" in sys.argv
bulk_stage="--bulk-recomp" in sys.argv
input_stage=bulk_stage or "--input-recomp" in sys.argv
pool_stage=input_stage or "--pool-recomp" in sys.argv
stream_stage=pool_stage or "--stream-recomp" in sys.argv
media_stage=stream_stage or "--media-recomp" in sys.argv
audio_stage=media_stage or "--audio-recomp" in sys.argv
account=audio_stage or "--account-recomp" in sys.argv
assets=account or "--trace-services" in sys.argv or "--asset-recomp" in sys.argv or "--trace-assets" in sys.argv
viewport=assets or any(arg in sys.argv for arg in ("--trace-display","--viewport-recomp","--trace-flip"))
def on_code(uc, pc, size, unused):
    global pending_counter, ctor_returns
    # Match rt_ticks for all CNTVCT_EL0 and CNTPCT_EL0 reads, including workers.
    if pending_counter is not None:
        ticks.append(19200 * (len(ticks)+1))
        if pending_counter < 31:
            uc.reg_write(getattr(reg, f"UC_ARM64_REG_X{pending_counter}"), ticks[-1])
        pending_counter = None
    if pc == info_reply.get("return_pc"):
        assert uc.reg_read(reg.UC_ARM64_REG_X0) == 0
        assert struct.unpack("<Q", uc.mem_read(info_reply["output"], 8))[0] == info_reply["value"]
        info_reply.clear()
    if startup and pc == initial[2]:
        loader_returns.append(uc.reg_read(reg.UC_ARM64_REG_LR))
    if startup and pc==0x7005922208:
        ctor_returns+=1
        assert ctor_returns==len(ctor_trace)
    if startup and pc in ctor_ids:
        assert uc.reg_read(reg.UC_ARM64_REG_LR)==0x7005922208
        assert ctor_ids[pc]==len(ctor_trace)
        ctor_trace.append(pc)
        if len(ctor_trace)%100==0: print("constructor",len(ctor_trace),len(sites),len(physical),sum(physical.values()),flush=True)
    if startup and pc+4 in extra_calls:
        j,arr=extra_calls[pc+4]
        assert uc.reg_read(reg.UC_ARM64_REG_X8)==arr[extra_done[j]]
    if startup and pc in extra_calls:
        j,arr=extra_calls[pc]
        extra_done[j]+=1
        assert extra_done[j]<=len(arr)
    if startup and pc==0x700a575604:
        a,b=struct.unpack("<QQ",uc.mem_read(uc.reg_read(reg.UC_ARM64_REG_SP),16))
        assert uc.mem_read(a,4)==struct.pack("<I",game["core"])
        assert uc.mem_read(b,8)==struct.pack("<Q",game["mask"])
    if pc == target:
        uc.emu_stop()
        return
    word = sites.get(pc) or int.from_bytes(uc.mem_read(pc,4),"little")
    if word & 0xffffffe0 in (0xd53be020,0xd53be040):
        if fast: trace.observe(pc,1)
        pending_counter = word & 31
    if word & 0xffffffe0 == 0xd53bd060:  # MRS Xt, TPIDRRO_EL0
        if fast: trace.observe(pc,0)
        tls_reads.append((pc, uc.reg_read(reg.UC_ARM64_REG_LR)))
    if word & 0xffe0001f == 0xd4000001:
        if fast: trace.observe(pc,0)
        if startup and (word >> 5) & 0xffff in (5,9,10,11,13,14,21,23,24,25,26,27,28,29,45):
            sites[pc] = word
            uc.emu_stop()
            return
        service.append((pc, (word >> 5) & 0xffff))
        if service[-1][1] in (2, 3, 4, 6, 8, 15, 12, 0x13, 0x16, 0x1f, 0x21, 0x2c, 0x25, 0x29):
            sites[pc] = word
        else:
            uc.emu_stop()
    else:
        sites[pc] = word

def on_write(uc, access, address, size, value, unused):
    if not stack <= address < stack + stack_size:
        changed.update((address & ~4095, (address+size-1) & ~4095))

code_hook=emu.hook_add(unicorn.UC_HOOK_CODE, on_code)
write_hook=emu.hook_add(unicorn.UC_HOOK_MEM_WRITE, on_write)
if fast:
    # Optional Unicorn 2.1.4 binding adapter. Preserve its callback exception handling.
    import ctypes as ct, subprocess
    so=out/"trace_filter.so"
    subprocess.run(["cc","-O3","-shared","-fPIC","port/trace_filter.c","-o",str(so)],check=True)
    trace=ct.CDLL(str(so.resolve()))
    trace.observe.argtypes=[ct.c_uint64,ct.c_int]
    trace.set_target.argtypes=[ct.c_uint64]
    callbacks=[emu._callbacks[h] for h in (code_hook,write_hook)]
    trace.setup(*callbacks)
    for h in (code_hook,write_hook): emu.hook_del(h)
    emu._Uc__do_hook_add(unicorn.UC_HOOK_CODE,trace.trace_code,1,0)
    emu._Uc__do_hook_add(unicorn.UC_HOOK_MEM_WRITE,trace.trace_write,1,0)
    for addr in [*ctor_ids,*extra_calls,*(k-4 for k in extra_calls),0x7005922208,0x700a575604]:
        trace.observe(addr,0)
    run_unicorn=emu.emu_start
    def trace_start(*args,**kwargs):
        trace.set_target(target)
        run_unicorn(*args,**kwargs)
    emu.emu_start=trace_start
def compact_trace():
    global emu,callbacks,run_unicorn
    # Rebuild only the host memory map, leaving guest mappings and permissions intact.
    if not fast or "--compact" not in sys.argv or len(list(emu.mem_regions()))<1000:return
    assert clock_base
    import time
    stamp=time.time()
    old_uc=emu
    saved=emu.context_save()
    regions2=[]
    for lo,hi,perms in sorted(emu.mem_regions()):
        if regions2 and regions2[-1][1]+1==lo and regions2[-1][2]==perms:regions2[-1][1]=hi
        else:regions2.append([lo,hi,perms])
    print("coalescing",len(regions2))
    emu=unicorn.Uc(unicorn.UC_ARCH_ARM64,unicorn.UC_MODE_ARM)
    for lo,hi,perms in regions2:
        emu.mem_map(lo,hi+1-lo,perms)
        for a in range(lo,hi+1,4194304):
            emu.mem_write(a,bytes(old_uc.mem_read(a,min(4194304,hi+1-a))))
    emu.context_restore(saved)
    hooks=[emu.hook_add(unicorn.UC_HOOK_CODE,on_code),emu.hook_add(unicorn.UC_HOOK_MEM_WRITE,on_write)]
    callbacks=[emu._callbacks[h] for h in hooks]
    trace.setup(*callbacks)
    for h in hooks:emu.hook_del(h)
    emu._Uc__do_hook_add(unicorn.UC_HOOK_CODE,trace.trace_code,1,0)
    emu._Uc__do_hook_add(unicorn.UC_HOOK_MEM_WRITE,trace.trace_write,1,0)
    emu.hook_add(unicorn.UC_HOOK_INTR,handle_permission)
    emu.hook_add(unicorn.UC_HOOK_MEM_READ,lambda u,a,p,n,v,d:clock_reads.append(p-clock_base),begin=clock_base,end=clock_base+4095)
    run_unicorn=emu.emu_start
    emu.emu_start=trace_start
    print('combined',time.time()-stamp)
    
    import gc
    del old_uc
    gc.collect()

engine_threads=[]
def map_engine_stack(dst,src,n):
    assert n and not ((dst|src|n)&4095)
    assert regions[14]<=dst and dst+n<=regions[14]+regions[15]
    base,size,kind,perm=query_region(src)
    module_stack=(audio_stage or "--trace-services" in sys.argv) and kind==4 and perm==3 and src+n<=base+size
    assert module_stack or any(a<=src and src+n<=a+l for a,l in physical.items())
    for t in [game]+engine_threads:
        if t.get("exited"):continue
        for addr,key in [(dst,"dst"),(src,"src")]:
            assert addr+n<=t[key] or t[key]+t["length"]<=addr
    emu.mem_map(dst,n)
    emu.mem_write(dst,bytes(emu.mem_read(src,n)))
    emu.mem_protect(src,n,0)
    engine_threads.append(dict(dst=dst,src=src,length=n,handle=0x12f if not engine_threads else 0x130+len(engine_threads)))

def handle_permission(uc, interrupt, unused):
    global clock_base,hid_base
    if service[-1][1]==0x13 and x(0)==0x192:
        assert not hid_base and not x(1)%4096 and x(2)==0x40000 and x(3)==1
        hid_base=x(1)
        assert query_region(hid_base)[2]==0 and hid_base+0x40000<=sum(query_region(hid_base)[:2])
        uc.mem_map(hid_base,0x40000,unicorn.UC_PROT_READ)
        uc.reg_write(reg.UC_ARM64_REG_X0,0)
        return
    if service[-1][1] == 0x13:
        assert not clock_base and x(0)==0x111 and not x(1)%4096 and x(2)==4096 and x(3)==1
        clock_base=x(1)
        assert query_region(clock_base)[2]==0
        uc.mem_map(clock_base,4096,unicorn.UC_PROT_READ)
        uc.mem_write(clock_base,bytes(clock_data))
        uc.hook_add(unicorn.UC_HOOK_MEM_READ,lambda u,a,p,n,v,d:clock_reads.append(p-clock_base),begin=clock_base,end=clock_base+4095)
        uc.reg_write(reg.UC_ARM64_REG_X0,0)
        return
    pc = uc.reg_read(reg.UC_ARM64_REG_PC)
    if game_phase and game.get("entry") and uc.reg_read(reg.UC_ARM64_REG_TPIDRRO_EL0)>=tlr+8192 and service[-1][1] in (4,8,15,0x25):
        n=service[-1][1]
        print("engine svc",n,[hex(x(i)) for i in range(6)])
        if n==4:
            map_engine_stack(x(0),x(1),x(2))
        elif n==8:
            t=engine_threads[-1]
            assert "entry" not in t and x(3)==t["dst"]+t["length"]-32 and x(4)<64
            t.update(entry=x(1),arg=x(2),sp=x(3),priority=x(4),core=x(5))
            uc.reg_write(reg.UC_ARM64_REG_X1,t["handle"])
        elif n==0x25:
            t=next(t for t in engine_threads if t["handle"]==x(1))
            uc.reg_write(reg.UC_ARM64_REG_X1,engine_threads.index(t)+4)
        else:
            t=game if x(0)==0x112 else next(t for t in engine_threads if t["handle"]==x(0))
            t.update(core=x(1),mask=x(2))
        uc.reg_write(reg.UC_ARM64_REG_X0,0)
        return
    if game_phase and service[-1][1] in (4,8,15,0x25):
        n=service[-1][1]
        print("game svc",n,[hex(x(i)) for i in range(6)])
        if n==4:
            dst,src,length=x(0),x(1),x(2)
            assert any(a<=src and src+length<=a+l for a,l in physical.items())
            assert not game and length==0x100000 and not ((src|dst)&4095)
            assert query_region(dst)[2]==0
            game.update(dst=dst,src=src,length=length)
            uc.mem_map(dst,length)
            uc.mem_write(dst,bytes(uc.mem_read(src,length)))
            uc.mem_protect(src,length,0)
        elif n==8:
            assert x(3)==game["dst"]+game["length"]-32 and (x(4),x(5))==(44,0xfffffffe)
            game.update(entry=x(1),arg=x(2),sp=x(3),priority=x(4),core=x(5))
            uc.reg_write(reg.UC_ARM64_REG_X1,0x112)
        elif n==0x25:
            assert x(1)==0x112
            uc.reg_write(reg.UC_ARM64_REG_X1,3)
        else:
            assert x(0)==0x112
        uc.reg_write(reg.UC_ARM64_REG_X0,0)
        return
    if service[-1][1] in (4,8,15):
        args = [uc.reg_read(getattr(reg, f"UC_ARM64_REG_X{i}")) for i in range(6)]
        print("worker svc",service[-1][1],list(map(hex,args)))
        if service[-1][1] == 4:
            dst,src,n = args[:3]
            assert not worker and n == 4096 and not ((dst|src)&4095)
            assert query_region(dst)[2] == 0 and query_region(src)[2] == 4
            worker.update(dst=dst,src=src)
            uc.mem_map(dst,n)
            uc.mem_write(dst,bytes(uc.mem_read(src,n)))
            uc.mem_protect(src,n,0)
        elif service[-1][1] == 8:
            assert args[3] == worker["dst"]+4096-32 and args[4:] == [28,2]
            worker.update(entry=args[1],arg=args[2])
            uc.reg_write(reg.UC_ARM64_REG_X1,0x108)
        else:
            assert args[:3] == [0x108,2,4]
        uc.reg_write(reg.UC_ARM64_REG_X0,0)
        return
    if service[-1] == (pc-4, 0x16):
        if game_phase:
            assert x(0)==(0x117,0x11a,0x12d,0x195,0x1b1,0x1b3,0x13d,0x1b6,0x1b7,0x1b8,*range(0x132,0x138),0x151)[len(closed)-3]
        else:
            assert x(0)==0x10d+len(closed) and x(0) in opened
        closed.append(x(0))
        uc.reg_write(reg.UC_ARM64_REG_X0,0)
        return
    if service[-1] == (pc-4, 0x21):
        return ipc_reply(uc)
    if service[-1] == (pc-4, 0x2c):
        addr, length = uc.reg_read(reg.UC_ARM64_REG_X0), uc.reg_read(reg.UC_ARM64_REG_X1)
        assert length and not ((addr|length)&4095)
        assert regions[2] <= addr and addr+length <= regions[2]+regions[3]
        assert sum(physical.values())+length <= guest_budget
        assert all(addr+length<=a or a+n<=addr for a,n in physical.items())
        uc.mem_map(addr,length)
        physical[addr]=length
        uc.reg_write(reg.UC_ARM64_REG_X0,0)
        return
    if service[-1] == (pc-4, 0x1f):
        if uc.mem_read(uc.reg_read(reg.UC_ARM64_REG_X1), 4) != b"sm:\0":
            raise ValueError("Unexpected named port")
        uc.reg_write(reg.UC_ARM64_REG_X0, 0)
        uc.reg_write(reg.UC_ARM64_REG_X1, 0x102)
        return
    if service[-1] == (pc-4, 6):
        out_addr, page, address = [uc.reg_read(getattr(reg, f"UC_ARM64_REG_X{i}")) for i in range(3)]
        lo,n=(game["dst"],game["length"]) if game and uc.reg_read(reg.UC_ARM64_REG_TPIDRRO_EL0)==tlr+8192 else (stack,stack_size)
        tid=uc.reg_read(reg.UC_ARM64_REG_TPIDRRO_EL0)
        if tid>=tlr+12288:
            t=engine_threads[(tid-tlr)//4096-3]
            lo,n=t["dst"],t["length"]
        if not (lo <= out_addr <= lo+n-40 and lo <= page <= lo+n-4):
            raise ValueError("Unexpected stack query")
        base_addr, length, state, perm = query_region(address)
        # Split free ranges at both dynamic mappings, preserving static image data.
        dynamic = [(addr,5) for addr in physical]
        if worker: dynamic.append((worker["dst"],11))
        if game: dynamic.append((game["dst"],11))
        dynamic.extend((t["dst"],11) for t in engine_threads if not t.get("exited"))
        if clock_base: dynamic.append((clock_base,6))
        if hid_base: dynamic.append((hid_base,6))
        for lo,kind in dynamic:
            if state or not base_addr <= lo < base_addr+length: continue
            span=game["length"] if game and lo==game["dst"] else physical.get(lo,4096)
            if lo==hid_base: span=0x40000
            if kind==11: span=next((t["length"] for t in engine_threads if t["dst"]==lo),span)
            if address < lo: length = lo-base_addr
            elif address >= lo+span: base_addr,length = lo+span,base_addr+length-lo-span
            else: base_addr,length,state,perm = lo,span,kind,1 if kind==6 else 3
        queries.append(address)
        uc.mem_write(out_addr, struct.pack("<QQ6I", base_addr, length, state, 0, perm, 0, 0, 0))
        uc.reg_write(reg.UC_ARM64_REG_X0, 0)
        uc.reg_write(reg.UC_ARM64_REG_X1, 0)
        return
    if service[-1] in ((pc-4, 12), (pc-4, 0x25)):
        if service[-1][1] == 0x25 and "entry" in worker and uc.reg_read(reg.UC_ARM64_REG_X1) == 0x108:
            uc.reg_write(reg.UC_ARM64_REG_X0,0)
            uc.reg_write(reg.UC_ARM64_REG_X1,2)
            return
        if uc.reg_read(reg.UC_ARM64_REG_X1) != handle:
            raise ValueError("Unexpected thread handle")
        uc.reg_write(reg.UC_ARM64_REG_X0, 0)
        uc.reg_write(reg.UC_ARM64_REG_X1, priority if service[-1][1] == 12 else 1)
        return
    if service[-1] == (pc-4, 0x29):
        output, kind, process, subtype = [uc.reg_read(getattr(reg, f"UC_ARM64_REG_X{i}")) for i in range(4)]
        if startup and kind == 11 and process == 0:
            value = entropy[subtype]
        elif (process, subtype) == (0xffff8001, 0):
            used = sum(len(m.image) for _, _, m in modules) + stack_size + 4096 + sum(physical.values())
            value = {**regions, 16: resource_budget, 17: 0, 21: guest_budget, 22: used, 28: 0}[kind]
        else:
            raise ValueError("Unexpected GetInfo arguments")
        info_types.append(kind)
        if fast: trace.observe(uc.reg_read(reg.UC_ARM64_REG_LR),0)
        info_reply.update(return_pc=uc.reg_read(reg.UC_ARM64_REG_LR), output=output, value=value)
        uc.reg_write(reg.UC_ARM64_REG_X0, 0)
        uc.reg_write(reg.UC_ARM64_REG_X1, value)
        return
    if service[-1] == (pc-4, 3):
        address, length, mask, value = [uc.reg_read(getattr(reg, f"UC_ARM64_REG_X{i}")) for i in range(4)]
        module_hint=(mask,value)==(16,16) and any(b<=address and address+length<=b+len(m.image) for _,b,m in modules)
        uncached=mask==8 and value in (0,8) and any(b<=address and address+length<=b+n for b,n in physical.items())
        if not length or (address | length) & 4095 or not (module_hint or uncached):
            raise ValueError("Unexpected memory attribute request")
        attributes.append((address,length,value))
        uc.reg_write(reg.UC_ARM64_REG_X0, 0)
        return
    if service[-1] != (pc-4, 2):
        raise ValueError("Unexpected interrupt")
    address, length, permission = [uc.reg_read(r) for r in
        (reg.UC_ARM64_REG_X0, reg.UC_ARM64_REG_X1, reg.UC_ARM64_REG_X2)]
    if permission != 1 or not length or (address | length) & 4095:
        raise ValueError("Unexpected permission request")
    uc.mem_protect(address, length, unicorn.UC_PROT_READ)
    uc.reg_write(reg.UC_ARM64_REG_X0, 0)
    protected.append((address, length))

game_phase=False
game={}
protected = []
attributes = []
emu.hook_add(unicorn.UC_HOOK_INTR, handle_permission)
worker_tlr = tlr+4096
child_regs = [0]*31
child_vectors = [0]*64
child_sp = 0
def x(i):
    return emu.reg_read(getattr(reg, f"UC_ARM64_REG_X{i}"))
def at_svc(n):
    pc = emu.reg_read(reg.UC_ARM64_REG_PC)
    assert emu.mem_read(pc,4) == struct.pack("<I",0xd4000001 | (n<<5)), (hex(pc),n)
def resume(context, result=0, value=None):
    emu.context_restore(context)
    emu.reg_write(reg.UC_ARM64_REG_X0,result)
    if value is not None: emu.reg_write(reg.UC_ARM64_REG_X1,value)
    emu.emu_start(emu.reg_read(reg.UC_ARM64_REG_PC)+4,0,count=2000000)

emu.emu_start(entry, 0, count=2000000)
if startup:
    at_svc(9)
    assert x(0)==0x108
    parent=emu.context_save()
    emu.mem_map(worker_tlr,4096)
    for i in range(31): emu.reg_write(getattr(reg,f"UC_ARM64_REG_X{i}"),0)
    for i in range(32): emu.reg_write(getattr(reg,f"UC_ARM64_REG_Q{i}"),0)
    emu.reg_write(reg.UC_ARM64_REG_NZCV,0)
    emu.reg_write(reg.UC_ARM64_REG_X0,worker["arg"])
    emu.reg_write(reg.UC_ARM64_REG_SP,worker["dst"]+4064)
    emu.reg_write(reg.UC_ARM64_REG_TPIDRRO_EL0,worker_tlr)
    emu.emu_start(worker["entry"],0,count=2000000)
    at_svc(26)
    mutex=x(1)
    assert (x(0),x(2)) == (handle,0x108)
    child=emu.context_save()
    resume(parent)
    at_svc(27)
    assert x(0)==mutex and emu.mem_read(mutex,4)==struct.pack("<I",handle|0x40000000)
    emu.mem_write(mutex,struct.pack("<I",0x108))
    changed.add(mutex & ~4095)
    parent=emu.context_save()
    resume(child)
    at_svc(24)
    assert x(2)==0 and x(3)==2**64-1
    child=emu.context_save()
    resume(parent)
    at_svc(25)
    assert x(0)==0x108
    # The main thread releases its lock before the cancelled worker runs again.
    resume(emu.context_save())
    at_svc(24)
    assert x(2)==1 and emu.mem_read(x(1),4)==struct.pack("<I",0x109)
    parent=emu.context_save()
    resume(child,0xec01,0xffffffff)
    at_svc(24)
    assert x(2)==1 and emu.mem_read(x(1),4)==struct.pack("<I",0x107)
    child_regs=[x(i) for i in range(31)]
    child_sp=emu.reg_read(reg.UC_ARM64_REG_SP)
    child_vectors=struct.unpack("<64Q",b"".join(emu.reg_read(getattr(reg,f"UC_ARM64_REG_Q{i}")).to_bytes(16,"little") for i in range(32)))
    print("Worker waits on 0x107, main receives focus event 0x109")
    resume(parent,0,0)
    print("sessions",opened,"closed",closed,"IPC",len(ipc_calls),"pc",hex(emu.reg_read(reg.UC_ARM64_REG_PC)), "queries",len(queries))
    assert closed == [0x10d,0x10e,0x10f] and len(ipc_calls)==63
    print("clock",clock_reads,"info",info_types,"next",hex(x(0)),hex(x(1)))
    assert exports["nninitStartup"] in sites and 0x70000137d8 in sites
    assert clock_reads == [0x38,0x40,0x48,0x50,0x58,0x38,0x80,0x88,0x90,0x98,0xa0,0x80]
    assert emu.reg_read(reg.UC_ARM64_REG_PC)==initial[3]
    assert len(physical)==3 and physical[0x19c0000000]==0x13a000
    sdk_return=x(30)
    assert sdk_return==0x700a510ee0
    target=0x30000010
    emu.reg_write(reg.UC_ARM64_REG_LR,0x30000010)
    initial_sp=emu.reg_read(reg.UC_ARM64_REG_SP)
    try:
        emu.emu_start(main_init,0,count=200000000)
    finally:
        print("Stop",hex(emu.reg_read(reg.UC_ARM64_REG_PC)),len(ctor_trace),[hex(x(i)) for i in range(4)],len(queries),len(ipc_calls),len(info_types),service[-4:],emu.mem_read(tlr,64).hex())
    assert emu.reg_read(reg.UC_ARM64_REG_SP)==initial_sp
    print("Main constructors",main_image.dyn[27]//8,"reached",len(ctor_trace),"maps",len(physical),"bytes",sum(physical.values()),"pc",hex(emu.reg_read(reg.UC_ARM64_REG_PC)))
    assert ctor_trace==list(constructors) and ctor_returns==ctor_goal
    print("main DT_INIT returned",ctor_returns,"state",int.from_bytes(emu.mem_read(0x70077a3aec,4),"little"),"clock reads",len(clock_reads))
    for j,addr in enumerate(extra_inits):
        emu.reg_write(reg.UC_ARM64_REG_LR,target)
        try:
            emu.emu_start(addr,0,count=10000000)
        finally:
            print("extra",j,extra_done,hex(emu.reg_read(reg.UC_ARM64_REG_PC)),len(protected),len(attributes),info_types[35:],len(ipc_calls),len(queries),len(clock_reads),service[-3:])
        assert emu.reg_read(reg.UC_ARM64_REG_PC)==target and emu.reg_read(reg.UC_ARM64_REG_SP)==initial_sp
    assert extra_done==[45,83] and not info_reply
    assert info_types[-4:]==[16,17,11,11] and len(info_types)==35 and len(ipc_calls)==68
    game_phase=True
    target=0x700a5756bc
    emu.reg_write(reg.UC_ARM64_REG_LR,sdk_return)
    emu.emu_start(sdk_return,0,count=3000000)
    assert exports["nnMain"] in sites and x(0)==0x112
    at_svc(9)
    assert x(0)==0x112
    main_wait=emu.context_save()
    game_tlr=tlr+8192
    emu.mem_map(game_tlr,4096)
    for i in range(31): emu.reg_write(getattr(reg,f"UC_ARM64_REG_X{i}"),0)
    for i in range(32): emu.reg_write(getattr(reg,f"UC_ARM64_REG_Q{i}"),0)
    emu.reg_write(reg.UC_ARM64_REG_NZCV,0)
    emu.reg_write(reg.UC_ARM64_REG_X0,game["arg"])
    emu.reg_write(reg.UC_ARM64_REG_SP,game["sp"])
    emu.reg_write(reg.UC_ARM64_REG_TPIDRRO_EL0,game_tlr)
    emu.emu_start(game["entry"],0,count=2000000)
    at_svc(26)
    mutex=x(1)
    assert (x(0),x(2))==(handle,0x112)
    game_wait=emu.context_save()
    resume(main_wait)
    at_svc(27)
    assert x(0)==mutex and emu.mem_read(mutex,4)==struct.pack("<I",handle|0x40000000)
    emu.mem_write(mutex,struct.pack("<I",0x112))
    changed.add(mutex & ~4095)
    main_wait=emu.context_save()
    resume(game_wait)
    at_svc(0x21)
    assert x(0)==0x102 and 0x700352f1f0 in sites
    assert emu.mem_read(game_tlr,16)==struct.pack("<II8s",17,2,b"fsp-srv")
    vol=RomFS(exefs.parent/"romfs")
    command=(vol.root/"UECommandLine.txt").read_bytes()
    command_offset, = [off for off,n,path in vol.extents if path==vol.root/"UECommandLine.txt"]
    for i in range(18):
        at_svc(0x21)
        h=x(0)
        m=struct.unpack("<64I",emu.mem_read(game_tlr,256))
        ok=0x4f434653
        reply=[0,14,0,0,0,0,0,0,ok,0,0,0]
        if i==0:
            reply=[0,0x80000001,32,0x113,0]
        elif i<=4:
            assert h==(0x114 if i==4 else 0x113)
            assert m[:2]==(7,8) and m[4:7]==(0x49434653,1,(3,0,2,2)[i-1])
            if i<3: reply=[0,11,0,0,ok,0,0,0,1024 if i==1 else 1]
            else: reply=[0,0x8000000a,32,h+1,ok,0,0,0]
        else:
            assert h==0x115
            if i==5:
                assert m[:3]==(6,0x8000000e,1) and m[8:10]==(0x180001,1) and m[12:15]==(0x49434653,1,1)
            elif i==9:
                assert m[:2]==(6,8) and m[4:6]==(2,2)
            elif m[0]==0x1000006:
                assert m[1]==16 and m[8:10]==(0x200001,2) and m[12:15]==(0x49434653,1,0)
                addr=m[3]|((m[4]>>2&7)<<36)|((m[4]>>28)<<32)
                offset=m[16]|m[17]<<32
                size=m[18]
                assert m[2]==size and 0<size<=4096 and not m[19]
                emu.mem_write(addr,vol.read(offset,size))
                changed.update(range(addr&~4095,addr+size,4096))
                if offset==command_offset:
                    assert i==17 and size==len(command) and emu.mem_read(addr,size)==command
            else:
                assert m[:2]==(6,12) and m[4]==0x100001 and m[8:10]==(0x49434653,1)
                if m[5]==1 and m[10]==1005: reply[1]=15
                elif m[5]==1 and m[10]==200:
                    reply[1]=15
                    reply[4]=1
                    reply.append(2)
                elif m[5]==2 and m[10]==4:
                    reply[1]=16
                    reply.extend([vol.end&0xffffffff,vol.end>>32])
                else: raise ValueError(m[:16])
        emu.mem_write(game_tlr,struct.pack("<64I",*(reply+[0]*(64-len(reply)))))
        changed.add(game_tlr)
        ipc_calls.append(h)
        resume(emu.context_save())
    at_svc(0x21)
    assert x(0)==0x10a and len(ipc_calls)==86 and len(vol.reads)==7
    # Offline service fixture. No DLC or launch parameter, no host sockets.
    startup_ipc=[]
    ok=0x4f434653
    magic=0x49434653
    names={2:(b"nifm:u",0x116),6:(b"bsd:s",0x117),9:(b"bsd:s",0x11a),30:(b"acc:u0",0x12e)}
    for j in range(36):
        if j==27:
            at_svc(0x15)
            assert [x(i) for i in range(1,4)]==[0x7007cc2000,0x5e0000,0]
            resume(emu.context_save(),0,0x12d)
            continue
        at_svc(0x21)
        h=x(0)
        m=struct.unpack("<64I",emu.mem_read(game_tlr,256))
        r=[0,14,0,0,0,0,0,0,ok,0,0,0]
        if j in (0,1):
            assert h==0x10a and m[8:11]==(magic,1,2+j)
            if j==0: assert m[:3]==(6,0x8000000a,1)
            else:
                assert m[:3]==(0x1000006,0x8000000c,1) and m[5]==1024 and m[12:14]==(0,256)
                assert game["dst"]<=m[6]<=game["dst"]+game["length"]-1024 and m[7]==0
            r=[0,11,0,0,ok,0,0,0,0]
        elif j in names:
            name,session=names[j]
            assert h==0x102 and m[:2]==(17,2) and struct.pack("<II",*m[2:4]).rstrip(bytes(1))==name
            r=[0,0x80000001,32,session,0]
        elif j in (3,4,12,13,31,32):
            assert h==(0x116 if j<5 else 0x11b if j<14 else 0x12e)
            cmd=3 if j in (3,12,31) else 0
            assert m[:2]==(7,8) and m[4:7]==(magic,1,cmd)
            r=[0,11,0,0,ok,0,0,0,1024 if cmd else 1]
        elif j in (5,33):
            assert h==(0x116 if j==5 else 0x12e) and m[:3]==(6,0x8000000e,1)
            assert m[8:10]==(0x180001,1) and m[12:15]==(magic,1,5 if j==5 else 160)
            if j==5: r=[0,15,0,0,1,0,0,0,ok,0,0,0,2]
        elif j in (7,10):
            assert h==(0x117 if j==7 else 0x11a) and m[:2]==(7,9) and m[4:7]==(magic,1,4)
            r=[0,0x8000000a,32,h+1,ok,0,0,0]
        elif j in (8,11):
            assert h==(0x117 if j==8 else 0x11a) and m[:2]==(2,0)
            r=[]
        elif 14<=j<=26:
            assert h==(0x11b if j==14 else 0x120+j-15) and m[:2]==(7,8) and m[4:7]==(magic,1,2)
            r=[0,0x8000000a,32,0x120+j-14,ok,0,0,0]
        elif j==28:
            assert h==0x12c and m[:3]==(6,0x80000018,3) and m[5]==0x12d
            assert m[8:10]==(0x400001,1) and m[12:15]==(magic,1,0)
            r[1]=16
        elif j==29:
            assert h==0x118 and m[:3]==(6,0x8000000a,1) and m[8:11]==(magic,1,1)
            r=[0,11,0,0,ok,0,0,0,0]
        elif j==34:
            assert h==0x105 and m[4:6]==(0x140001,3) and m[8:11]==(magic,1,1) and m[12]==2
            r[10]=0x480  # No launch parameter available.
        elif j==35:
            assert h==0x12e and m[4:6]==(0x100001,1) and m[8:11]==(magic,1,150)
            r[1]=15
            target=0x700a57556c
        else: raise AssertionError(j)
        startup_ipc.append((h,m,r))
        emu.mem_write(game_tlr,struct.pack("<64I",*(r+[0]*(64-len(r)))))
        ipc_calls.append(h)
        resume(emu.context_save())
    at_svc(4)
    assert (x(1),x(2))==(0x1a00a51000,0x100000)
    assert len(ipc_calls)==121 and closed[3:]==[0x117,0x11a,0x12d]
    assert 0x70013e93f0 in sites and emu.mem_read(0x7006057aa4,12)=="*.pak\0".encode("utf-16le")
    print("UE pak search, next thread stack",hex(x(0)),len(sites),len(queries))
    assert vol.reads[-1]==(command_offset,len(command))
    print("RomFS reads",vol.reads,"cached pages",sorted(vol.pages))
    assert queries
    map_engine_stack(x(0),x(1),x(2))
    target=0x700a5756bc
    resume(emu.context_save())
    at_svc(13)
    assert (x(0),x(1))==(0x12f,46)
    resume(emu.context_save())
    at_svc(9)
    t=engine_threads[0]
    assert x(0)==t["handle"]==0x12f
    owner=emu.context_save()
    etlr=tlr+12288
    emu.mem_map(etlr,4096)
    for i in range(31): emu.reg_write(getattr(reg,f"UC_ARM64_REG_X{i}"),0)
    for i in range(32): emu.reg_write(getattr(reg,f"UC_ARM64_REG_Q{i}"),0)
    emu.reg_write(reg.UC_ARM64_REG_NZCV,0)
    emu.reg_write(reg.UC_ARM64_REG_X0,t["arg"])
    emu.reg_write(reg.UC_ARM64_REG_SP,t["sp"])
    emu.reg_write(reg.UC_ARM64_REG_TPIDRRO_EL0,etlr)
    emu.emu_start(t["entry"],0,count=2000000)
    at_svc(26)
    assert (x(0),x(2))==(0x112,0x12f)
    lock=x(1)
    blocked=emu.context_save()
    resume(owner)
    at_svc(27)
    assert x(0)==lock and emu.mem_read(lock,4)==struct.pack("<I",0x40000112)
    emu.mem_write(lock,struct.pack("<I",0x12f))
    owner=emu.context_save()
    resume(blocked)
    assert bytes(emu.mem_read(t["arg"]+0x180,29))==b"Nintendo AddOnContent Thread\0"
    for cmd in (10,2,3):
        at_svc(0x21)
        m=struct.unpack("<64I",emu.mem_read(etlr,256))
        assert x(0)==0x10a and m[8:11]==(magic,1,cmd)
        reply=[0,0x8000000a,2,0x130,ok,0,0,0] if cmd==10 else [0,11,0,0,ok,0,0,0,0]
        emu.mem_write(etlr,struct.pack("<64I",*(reply+[0]*(64-len(reply)))))
        changed.add(etlr)
        ipc_calls.append(x(0))
        resume(emu.context_save())
    at_svc(24)
    assert x(2)==1 and x(3)==(1<<64)-1 and emu.mem_read(x(1),4)==struct.pack("<I",0x130)
    aoc_regs=[x(i) for i in range(31)]
    aoc_sp=emu.reg_read(reg.UC_ARM64_REG_SP)
    print("AddOnContent thread waiting",t)
    resume(owner)
    compact_trace()
    archive_reads=[]
    def read_archive():
        active_tls=emu.reg_read(reg.UC_ARM64_REG_TPIDRRO_EL0)
        at_svc(0x21)
        m=struct.unpack("<64I",emu.mem_read(active_tls,256))
        assert x(0)==0x115 and m[:2]==(0x1000006,16) and m[8:10]==(0x200001,2) and m[12:15]==(magic,1,0)
        addr=m[3]|((m[4]>>2&7)<<36)|((m[4]>>28)<<32)
        offset=m[16]|m[17]<<32
        size=m[18]
        assert size==m[2] and 0<size<=0x800000 and not m[19]
        base_off,path = next((off,p) for off,n,p in vol.extents
                             if isinstance(p,Path) and off<=offset and offset+size<=off+n)
        data=vol.read(offset,size)
        with path.open("rb") as f:
            f.seek(offset-base_off)
            assert f.read(size)==data
        archive_reads.append((addr,offset,size))
        print("archive",path.name,hex(offset-base_off),size,hex(addr))
        emu.mem_write(addr,data)
        changed.update(range(addr&~4095,addr+size,4096))
        emu.mem_write(active_tls,struct.pack("<64I",0,14,0,0,0,0,0,0,ok,*([0]*55)))
        ipc_calls.append(x(0))
        emu.reg_write(reg.UC_ARM64_REG_X0,0)
        emu.emu_start(target+4,0,count=120000000)
        return path.name
    for index in range(15):
        expected=["global.utoc","FFRS-Switch.pak","FFRS-Switch.utoc","FFRS-Switch.ucas"][(index>=5)+(index>=8)+(index>=14)]
        actual=read_archive()
        assert actual==expected
    at_svc(13)
    target=emu.reg_read(reg.UC_ARM64_REG_PC)
    assert (x(0),x(1))==(0x112,43) and len(ipc_calls)==139
    for offset in range(0,t["length"],4096):
        changed.discard(t["src"]+offset)
        changed.add(t["dst"]+offset)
    # Continue the game thread and dispatch each new worker until it yields.
    target=0x700a5756bc
    game["priority"]=x(1)
    resume(emu.context_save())
    def start_engine(set_priority=True):
        t=engine_threads[-1]
        if set_priority:
            at_svc(13)
            assert x(0)==t["handle"] and x(1)==t["priority"]
            resume(emu.context_save())
        at_svc(9)
        assert x(0)==t["handle"]
        t["name"]=bytes(emu.mem_read(t["arg"]+0x180,32)).split(bytes(1))[0].decode("ascii")
        print("started",t["name"],hex(t["handle"]))
        owner=emu.context_save()
        etlr=tlr+(len(engine_threads)+2)*4096
        emu.mem_map(etlr,4096)
        for i in range(31): emu.reg_write(getattr(reg,f"UC_ARM64_REG_X{i}"),0)
        for i in range(32): emu.reg_write(getattr(reg,f"UC_ARM64_REG_Q{i}"),0)
        emu.reg_write(reg.UC_ARM64_REG_NZCV,0)
        emu.reg_write(reg.UC_ARM64_REG_X0,t["arg"])
        emu.reg_write(reg.UC_ARM64_REG_SP,t["sp"])
        emu.reg_write(reg.UC_ARM64_REG_TPIDRRO_EL0,etlr)
        emu.emu_start(t["entry"],0,count=2000000)
        at_svc(26)
        assert (x(0),x(2))==(0x112,t["handle"])
        lock=x(1)
        blocked=emu.context_save()
        resume(owner)
        at_svc(27)
        assert x(0)==lock and emu.mem_read(lock,4)==struct.pack("<I",0x40000112)
        emu.mem_write(lock,struct.pack("<I",t["handle"]))
        owner=emu.context_save()
        resume(blocked)
        return owner
    for index in range(1,10):
        owner=start_engine()
        task=engine_threads[index]
        assert task["mask"]==7 and task["core"]==0xffffffff
        assert emu.reg_read(reg.UC_ARM64_REG_TPIDRRO_EL0)==tlr+(index+3)*4096
        if index==1:
            at_svc(11)
            assert x(0)==500000000
        else:
            at_svc(28)
            assert x(2)==task["handle"] and x(3)==(1<<64)-1 and x(1)==x(0)+4
            assert emu.mem_read(x(0),4)==struct.pack("<I",x(2))
            emu.mem_write(x(0),bytes(4))
            changed.add(x(0)&~4095)
        task["context"]=emu.context_save()
        task["regs"]=[x(i) for i in range(31)]
        task["saved_sp"]=emu.reg_read(reg.UC_ARM64_REG_SP)
        emu.context_restore(owner)
        emu.reg_write(reg.UC_ARM64_REG_X0,0)
        emu.emu_start(emu.reg_read(reg.UC_ARM64_REG_PC)+4,0,count=60000000)
        if index==1:
            path=read_archive()
            assert path=="FFRS-Switch.pak"
    for t in engine_threads[1:]:
        for pos in range(0,t["length"],4096):
            changed.discard(t["src"]+pos)
            changed.add(t["dst"]+pos)
    for _ in range(3):
        path=read_archive()
        assert path=="FFRS-Switch.pak"
    print("Worker checkpoint",hex(emu.reg_read(reg.UC_ARM64_REG_PC)),len(queries),len(ipc_calls),len(physical),len(clock_reads))
    while len(archive_reads)<55:
        at_svc(0x21)
        m=struct.unpack("<64I",emu.mem_read(game_tlr,256))
        if x(0)==0x115:
            path=read_archive()
            assert path=="FFRS-Switch.pak"
            continue
        if x(0)==0x105:
            assert len(archive_reads) in (27,31,41) and exports["_ZN2nn2oe18GetDesiredLanguageEv"] in sites
            assert m[:2]==(6,12) and m[4:6]==(0x100001,3) and m[8:11]==(magic,1,21)
            reply=struct.pack("<12I8s",0,16,0,0,0,0,0,0,ok,0,0,0,b"en-US").ljust(256,bytes(1))
        elif x(0)==0x110:
            assert len(archive_reads)==41 and m[14]==100 and not m[16] and not m[17]
            response=extra_reply(0x110,m)
            reply=struct.pack("<64I",*(response+[0]*(64-len(response))))
        else: raise ValueError((x(0),m[:16]))
        emu.mem_write(game_tlr,reply)
        ipc_calls.append(x(0))
        emu.reg_write(reg.UC_ARM64_REG_X0,0)
        emu.emu_start(target+4,0,count=120000000)
    at_svc(0x21)
    assert x(0)==0x115 and len(ipc_calls)==183 and len(engine_threads)==10
    while len(archive_reads)<118:
        read_archive()
    at_svc(14)
    assert x(2)==0x112 and len(ipc_calls)==246
    # Continue past core-mask request using the live GameThread affinity.
    assert len(engine_threads)==11 and (game["core"],game["mask"])==(1,7)
    emu.reg_write(reg.UC_ARM64_REG_X2,game["mask"])
    resume(emu.context_save(),value=game["core"])
    assert 0x700a575604 in sites
    owner=start_engine(set_priority=False)
    task=engine_threads[-1]
    assert (task["core"],task["mask"])==(game["core"],game["mask"])
    at_svc(28)
    assert x(2)==task["handle"] and x(3)==(1<<64)-1 and x(1)==x(0)+4
    assert emu.mem_read(x(0),4)==struct.pack("<I",x(2))
    emu.mem_write(x(0),bytes(4))
    changed.add(x(0)&~4095)
    task["context"]=emu.context_save()
    task["regs"]=[x(i) for i in range(31)]
    task["saved_sp"]=emu.reg_read(reg.UC_ARM64_REG_SP)
    resume(owner)
    for pos in range(0,task["length"],4096):
        changed.discard(task["src"]+pos)
        changed.add(task["dst"]+pos)
    at_svc(0x21)
    assert x(0)==0x102 and emu.mem_read(game_tlr,16)==struct.pack("<II8s",17,2,b"ssl:s")
    # Offline SSL setup and Unreal HTTP event processing.
    def message(h):
        at_svc(33)
        assert x(0)==h
        return struct.unpack("<64I",emu.mem_read(emu.reg_read(reg.UC_ARM64_REG_TPIDRRO_EL0),256))
    def answer(*r):
        current=emu.reg_read(reg.UC_ARM64_REG_TPIDRRO_EL0)
        ipc_calls.append(x(0))
        emu.mem_write(current,struct.pack("<64I",*r,*([0]*(64-len(r)))))
        resume(emu.context_save())
    answer(0,0x80000001,32,0x180,0)
    for cmd in (3,0,2):
        m=message(0x180)
        assert m[:2]==(7,8) and m[4:7]==(magic,1,cmd)
        if cmd==2: answer(0,0x8000000a,32,0x181,ok,0,0,0)
        else: answer(0,11,0,0,ok,0,0,0,1024 if cmd else 1)
    m=message(0x181)
    assert m[:2]==(6,13) and m[4:6]==(0x140001,1) and m[8:11]==(magic,1,5) and m[12]==4
    answer(0,14,0,0,0,0,0,0,ok,0,0,0)
    owner=start_engine()
    http_task=engine_threads[11]
    assert http_task["name"]=="HttpManagerThread"
    def bsd_reply(value):
        answer(0,16,0,0,0,0,0,0,ok,0,0,0,value,0)
    m=message(0x12c)
    assert m[:2]==(6,16) and m[4:6]==(0x200001,1) and m[8:11]==(magic,1,31)
    assert m[12]==4 and m[14:16]==(0,0)
    bsd_reply(3)
    def event_write(h,t):
        m=message(h)
        assert m[:3]==(0x110006,13,0x80000) and not m[4] and m[8:10]==(0x140001,1)
        assert m[12:15]==(magic,1,24) and m[16]==3
        assert t["dst"]<=m[3]<=t["dst"]+t["length"]-8
        assert emu.mem_read(m[3],8)==struct.pack("<Q",1)
        bsd_reply(8)
    def event_poll():
        m=message(0x12c)
        assert m[:3]==(0x1110006,0xc0f,0x80000) and m[12:14]==(0x180001,1)
        assert m[16:19]==(magic,1,6) and m[20]==1 and m[24:27]==(8,m[3],0x80000)
        assert emu.mem_read(m[3],8)==struct.pack("<IHH",3,1,0)
        return m[3]
    def drain(count):
        p=event_poll()
        emu.mem_write(p+6,struct.pack("<H",1))
        changed.add(p&~4095)
        bsd_reply(1)
        m=message(0x12c)
        assert m[:2]==(0x1000006,0xc0e) and m[8:10]==(0x140001,1)
        assert m[12:15]==(magic,1,25) and m[16]==3 and m[18]==8 and m[20]==0x80000
        emu.mem_write(m[19],struct.pack("<Q",count))
        changed.add(m[19]&~4095)
        bsd_reply(8)
    for _ in range(3): event_write(0x12c,http_task)
    drain(3)
    event_poll()
    http=emu.context_save()
    resume(owner)
    for _ in range(2): event_write(0x12b,game)
    owner=emu.context_save()
    emu.context_restore(http)
    drain(2)
    event_poll()
    assert message(0x12c)[21]==100
    def save_engine_state(t):
        t["context"]=emu.context_save()
        t["regs"]=[x(i) for i in range(31)]
        t["saved_sp"]=emu.reg_read(reg.UC_ARM64_REG_SP)
        for pos in range(0,t["length"],4096):
            changed.discard(t["src"]+pos)
            changed.add(t["dst"]+pos)
    save_engine_state(http_task)
    emu.context_restore(owner)
    owner=start_engine()
    online=engine_threads[12]
    at_svc(28)
    assert x(2)==online["handle"] and 0<x(3)<20000000 and x(1)==x(0)+4
    assert emu.mem_read(x(0),4)==struct.pack("<I",x(2))
    emu.mem_write(x(0),bytes(4))
    changed.add(x(0)&~4095)
    save_engine_state(online)
    emu.context_restore(owner)
    at_svc(27)
    target=emu.reg_read(reg.UC_ARM64_REG_PC)
    assert len(engine_threads)==13 and len(ipc_calls)==261
    print("Offline HTTP checkpoint",hex(target),online["name"],online["regs"][3])
    compact_trace()
    # Continue past the online worker handoff and the engine's long initialization pass.
    target=0x700a5756bc
    emu.reg_write(reg.UC_ARM64_REG_X0,0)
    emu.emu_start(emu.reg_read(reg.UC_ARM64_REG_PC)+4,0,count=300000000)
    def launch_waiting(delta):
        owner=start_engine()
        t=engine_threads[-1]
        at_svc(28)
        assert x(1)==x(0)+delta and x(2)==t["handle"] and x(3)==(1<<64)-1
        assert emu.mem_read(x(0),4)==struct.pack("<I",x(2))
        emu.mem_write(x(0),bytes(4))
        changed.add(x(0)&~4095)
        save_engine_state(t)
        emu.context_restore(owner)
        emu.reg_write(reg.UC_ARM64_REG_X0,0)
        emu.emu_start(emu.reg_read(reg.UC_ARM64_REG_PC)+4,0,count=300000000)
    launch_waiting(8)
    launch_waiting(4)
    launch_waiting(4)
    assert [t["name"] for t in engine_threads[13:]]==["OutputDeviceRedirector","IOThreadPool #0","IOThreadPool #1"]
    m=message(0x105)
    assert m[:2]==(6,13) and m[4:6]==(0x140001,5) and m[8:11]==(magic,1,66) and m[12]==1
    assert exports["_ZN2nn6applet15SetCpuBoostModeEi"] in sites
    print("CPU boost request",len(queries),len(physical))
    answer(0,14,0,0,0,0,0,0,ok,0,0,0)
    # Start the IO service and dispatcher before continuing archive access.
    launch_waiting(4)
    launch_waiting(4)
    assert [t["name"] for t in engine_threads[16:18]]==["IoService","IoDispatcher"]
    assert len(engine_threads)==18 and len(ipc_calls)==262
    while len(archive_reads)<191:
        read_archive()
    assert len(ipc_calls)==335
    compact_trace()
    # Model the observed single-player HID and applet setup in docked mode.
    platform_ipc=[]
    def exchange(h,*reply):
        m=message(h)
        platform_ipc.append((h,m,reply))
        ipc_calls.append(h)
        tls=emu.reg_read(reg.UC_ARM64_REG_TPIDRRO_EL0)
        emu.mem_write(tls,struct.pack("<64I",*reply,*([0]*(64-len(reply)))))
        emu.reg_write(reg.UC_ARM64_REG_X0,0)
        emu.emu_start(target+4,0,count=300000000)
    def open_service(name,h):
        assert message(0x102)[:4]==struct.unpack("<4I",struct.pack("<II8s",17,2,name))
        exchange(0x102,0,0x80000001,32,h,0)
    def domain_call(obj,cmd,value=None,output=None):
        m=message(0x105)
        assert m[0]==6 and m[5]==obj and m[8:11]==(magic,1,cmd)
        if value is not None: assert m[12]==value
        if output is None: exchange(0x105,0,14,0,0,0,0,0,0,ok,0,0,0)
        else: exchange(0x105,0,15,0,0,0,0,0,0,ok,0,0,0,output)
    open_service(b"hid",0x190)
    m=message(0x190)
    assert m[:3]==(6,0x8000000a,1) and m[8:11]==(magic,1,0) and m[12]==1
    exchange(0x190,0,0x8000000a,32,0x191,ok,0,0,0)
    m=message(0x191)
    assert m[:2]==(6,8) and m[4:7]==(magic,1,0)
    exchange(0x191,0,0x8000000a,2,0x192,ok,0,0,0)
    assert hid_base
    for cmd in (31,21):
        m=message(0x190)
        assert m[:3]==(6,0x8000000a,1) and m[8:11]==(magic,1,cmd) and m[12]==1
        exchange(0x190,0,10,0,0,ok,0,0,0)
    domain_call(5,9,output=1)
    for cmd,value in [(12,1),(11,1),(13,65537),(16,0),(14,1),(13,257),(16,0)]:
        domain_call(6,cmd,value)
    m=message(0x105)
    assert m[5]==3 and m[8:11]==(magic,1,210)
    exchange(0x105,0,0x8000000c,2,0x193,0,0,0,0,ok,0,0,0)
    domain_call(5,5,output=1)
    at_svc(24)
    assert x(2)==1 and not x(3) and emu.mem_read(x(1),4)==struct.pack("<I",0x193)
    resume(emu.context_save(),0xea01)
    m=message(0x104)
    assert m[:2]==(6,8) and m[4:7]==(magic,1,0)
    exchange(0x104,0,0x8000000a,32,0x194,ok,0,0,0)
    for mode,config in [(0,0x20004),(1,0x10001)]:
        m=message(0x194)
        assert m[:2]==(6,10) and m[4:7]==(magic,1,0) and m[8:10]==(mode,config)
        exchange(0x194,0,10,0,0,ok,0,0,0)
    assert len(ipc_calls)==353
    # Continue to the GPU transfer region and the first driver requests.
    while len(archive_reads)<209:
        read_archive()
    at_svc(21)
    assert (x(1),x(2),x(3))==(0x70082d7000,0x800000,0)
    resume(emu.context_save(),value=0x195)
    open_service(b"nvdrv",0x196)
    m=message(0x196)
    assert m[:5]==(6,0x80000009,4,0xffff8001,0x195) and m[8:11]==(magic,1,3) and m[12]==0x800000
    def nv_ok():
        exchange(0x196,0,11,0,0,ok,0,0,0,0)
    nv_ok()
    assert closed[-1]==0x195
    m=message(0x196)
    assert m[:2]==(7,9) and m[4:7]==(magic,1,4) and m[8]==1
    exchange(0x196,0,0x8000000a,32,0x197,ok,0,0,0)
    m=message(0x196)
    assert m[8:11]==(magic,1,8) and m[12]==1
    nv_ok()
    m=message(0x196)
    assert m[4:7]==(magic,1,13) and m[8]==1
    nv_ok()
    from gpu_boot import GpuBoot
    gpu=GpuBoot()
    gpu_effects=[]
    def dma_write(a,b):
        emu.mem_write(a,b)
        changed.update(range(a&~4095,a+len(b),4096))
    def gpu_step():
        h=x(0)
        assert h in (0x196,0x197)
        m=message(h)
        def read(a,n): return bytes(emu.mem_read(a,n))
        if h==0x197 and m[0]==0x1220006:
            reply,actions=gpu.submit(m,read,dma_write,len(ticks))
        else:
            reply,actions=gpu.dispatch(m,read,len(ticks))
        for addr,before,after in actions:
            assert 0<len(before)<=256 and len(after)==len(before)
            gpu_effects.append((len(platform_ipc),addr,before,after))
            if before!=after:
                emu.mem_write(addr,after)
                changed.update(range(addr&~4095,addr+len(after),4096))
        exchange(h,*reply)
    while len(platform_ipc)<53:
        gpu_step()
    assert len(ipc_calls)==406 and exports["nvnBootstrapLoader"] in sites
    print("GPU devices",gpu.devices,"mappings",gpu.mappings)
    while len(platform_ipc)<130:
        gpu_step()
    assert gpu.count==3610 and gpu.fence==1
    launch_waiting(4)
    assert engine_threads[18]["name"]=="RHIInterruptThread"
    while len(platform_ipc)<164:
        gpu_step()
    assert len(ipc_calls)==517 and x(0)==0x115
    print("RHI",len(gpu.mappings),gpu.count,len(sites))
    # Schedule only SDK events that the translated code has actually signaled.
    active=-1
    parked={i:t["context"] for i,t in enumerate(engine_threads) if "context" in t}
    schedule=[]
    def read_until(end):
        while len(archive_reads)<end:
            read_archive()
    pending_rhi_key=0
    signaled_rhi_key=0
    def switch_to(i):
        global active,pending_rhi_key,signaled_rhi_key
        at_svc(28)
        if viewport and active==19 and x(1)==x(0)+8:
            assert x(3)>1000000 and not pending_rhi_key and not signaled_rhi_key
            pending_rhi_key=x(1)
            dma_write(x(1),struct.pack("<I",1))
        else:
            assert x(1)==x(0)+4 and (x(3)==(1<<64)-1 or (i==20 and x(3)==52))
        assert x(2)==(0x112 if active==-1 else engine_threads[active]["handle"])
        assert emu.mem_read(x(0),4)==struct.pack("<I",x(2))
        parked[active]=emu.context_save()
        emu.mem_write(x(0),bytes(4))
        changed.add(x(0)&~4095)
        schedule.append((active,i,len(archive_reads),x(0)))
        active=i
        emu.context_restore(parked[i])
        at_svc(28)
        assert emu.mem_read(x(0)-12,1)==b"\x01" and not any(emu.mem_read(x(0),4))
        emu.mem_write(x(0),struct.pack("<I",x(2)))
        changed.add(x(0)&~4095)
        emu.reg_write(reg.UC_ARM64_REG_X0,0)
        emu.emu_start(emu.reg_read(reg.UC_ARM64_REG_PC)+4,0,count=80000000)
        if viewport and emu.reg_read(reg.UC_ARM64_REG_PC)==0x700a57569c:
            at_svc(29)
            assert active==18 and x(0)==pending_rhi_key and x(1)==1
            signaled_rhi_key=pending_rhi_key
            pending_rhi_key=0
            dma_write(x(0),bytes(4))
            resume(emu.context_save())
    compact_trace()
    read_until(219)
    switch_to(2)
    read_until(4015)
    switch_to(17)
    switch_to(16)
    read_until(4017)
    switch_to(17)
    switch_to(-1)
    compact_trace()
    read_until(4046)
    print("Resumed GameThread",schedule,len(archive_reads))
    # Apply the block-linear uploads before the render workers resume.
    gpu_step()
    if emu.reg_read(reg.UC_ARM64_REG_PC)!=target:
        emu.emu_start(emu.reg_read(reg.UC_ARM64_REG_PC),0,count=100000000)
    gpu_step()
    print("Second submission",gpu.copies,gpu.copy_bytes,gpu.count,gpu.fence)
    assert gpu.copies==81 and gpu.copy_bytes==122040 and gpu.fence==3
    launch_waiting(4)
    launch_waiting(4)
    assert [t["name"] for t in engine_threads[19:]]==["RHIThread","RenderThread 0"]
    parked[20]=engine_threads[20]["context"]
    parked[19]=engine_threads[19]["context"]
    switch_to(20)
    switch_to(-1)
    owner=start_engine()
    heartbeat=engine_threads[-1]
    assert heartbeat["name"]=="RTHeartBeat 0"
    at_svc(11)
    assert x(0)==6250000
    save_engine_state(heartbeat)
    resume(owner)
    compact_trace()
    read_until(4267)
    for svc,h in ((b"vi:m",0x1a0),(b"vi:s",0x1a1),(b"vi:u",0x1a2)):
        open_service(svc,h)
    for h,cmd,obj in ((0x1a0,2,0x1a3),(0x1a3,102,0x1a4),(0x1a3,101,0x1a5),(0x1a3,100,0x1a6)):
        assert message(h)[4:7]==(magic,1,cmd)
        exchange(h,0,0x8000000a,32,obj,ok,0,0,0)
    assert message(0x1a3)[6]==1010
    exchange(0x1a3,0,12,0,0,ok,0,0,0,1,0)
    assert message(0x1a3)[6]==5202
    exchange(0x1a3,0,0x8000000a,2,0x1a7,ok,0,0,0)
    m=message(0x105)
    assert m[5]==6 and m[10]==44
    exchange(0x105,0,16,0,0,0,0,0,0,ok,0,0,0,2,0)
    m=message(0x1a3)
    assert m[5]==0x100 and m[28:32]==(2,0,1,0)
    parcel=struct.pack("<10I8s12x",40,16,4,56,2,0,1,0,0,0,b"dispdrv")
    addr=m[6]
    gpu_effects.append((len(platform_ipc),addr,bytes(emu.mem_read(addr,len(parcel))),parcel))
    emu.mem_write(addr,parcel)
    changed.add(addr&~4095)
    exchange(0x1a3,0,12,0,0,ok,0,0,0,len(parcel),0)
    for kind in (0,1):
        m=message(0x1a6)
        assert m[6]==1 and m[8:11]==(1,1,kind)
        exchange(0x1a6,0,10,0,0,ok,0,0,0)
    assert message(0x1a6)[6]==2
    exchange(0x1a6,0,0x8000000a,2,0x1a8,ok,0,0,0)
    at_svc(28)
    assert x(2)==0x112 and x(3)==52
    if "--render-uploads" in sys.argv or viewport:
        assert len(platform_ipc)==180
        for i,end in ((20,4267),(18,4267),(17,4267),(16,4299),(17,4299),
                      (16,4309),(17,4309),(16,4309),(4,4309),(19,4309)):
            switch_to(i)
            read_until(end)
        while len(platform_ipc)<197:
            gpu_step()
        at_svc(28)
        assert active==19 and gpu.count==5898 and gpu.copies==103
        assert gpu.copy_bytes==1762124 and gpu.fence==5 and len(gpu.buffers)==12
        # Retain the address map in effect when the RHI submitted commands.
        submission_maps=list(gpu.mappings)
        switch_to(20)
        switch_to(18)
        while len(platform_ipc)<205:
            gpu_step()
        assert len(submission_maps)==35 and len(gpu.mappings)==29
        at_svc(28)
        assert x(2)==0x142 and len(ipc_calls)==4658
        if viewport:
            compact_trace()
            from viewport_trace import trace_viewport
            queue=trace_viewport(globals())
            if assets:
                from asset_trace import advance_assets
                assert active==16 and len(queue.frames)==3 and len(platform_ipc)==269
                advance_assets(globals())
                assert len(ipc_calls)==4734 and len(archive_reads)==4321
                if account or "--trace-services" in sys.argv:
                    from service_trace import trace_services
                    trace_services(globals())
                    if audio_stage and "--save-audio" in sys.argv:
                        from trace_cache import save
                        save(globals(),out/"audio.cache")
                    if media_stage:trace_services(globals(),limit=2500,after_audio=True)
                    if stream_stage:
                        from stream_trace import trace_stream
                        trace_stream(globals())
                        if pool_stage:trace_stream(globals(),pool=True)
                        if input_stage:trace_stream(globals(),pool=True,inputs=True)
                        if bulk_stage:trace_stream(globals(),pool=True,inputs=True,bulk=True)
                    if not account:sys.exit(0)
                if "--trace-assets" in sys.argv: sys.exit(0)
                submission_maps=gpu.mapping_history
            else:
                if "--viewport-recomp" not in sys.argv: sys.exit(0)
                assert active==19 and len(queue.frames)==2 and len(platform_ipc)==244
                submission_maps.extend(row for row in gpu.mappings if row not in submission_maps)
    else:
        submission_maps=gpu.mappings
    # GPU endpoint
    if audio_stage:
        for t in engine_threads[25:]:
            if t.get("exited"):continue
            for pos in range(0,t["length"],4096):
                changed.discard(t["src"]+pos)
                changed.add(t["dst"]+pos)
    target=emu.reg_read(reg.UC_ARM64_REG_PC)
    print("Asset checkpoint",hex(emu.reg_read(reg.UC_ARM64_REG_PC)),len(ipc_calls),len(archive_reads),len(engine_threads))
    print("Archive checkpoint",len(sites),len(vol.pages),len(physical),len(clock_reads))
    for offset in range(0,game["length"],4096):
        changed.discard(game["src"]+offset)
        changed.add(game["dst"]+offset)
    print("GameThread requested fsp-srv",game)
    assert loader_returns==[0x700a510ecc]
    changed.discard(worker["src"])
    changed.add(worker["dst"])
    sdk_thread, = struct.unpack("<Q", emu.mem_read(tlr+0x1f8, 8))
    assert sdk_thread and emu.mem_read(sdk_thread+0x1b0, 4) == struct.pack("<I", handle)
    print("SDK main thread", hex(sdk_thread))
else:
    if [number for _, number in service] != [2, 3, 3] + [0x29]*6 or len(protected) != 1:
        raise ValueError(f"Unexpected first service: {service}")
    assert info_types == [22,21,22,21,16,17] and not info_reply
    assert emu.reg_read(reg.UC_ARM64_REG_X0) == 0x18
    assert tls_reads
assert emu.reg_read(reg.UC_ARM64_REG_PC) == target
# Count calls to guest platform APIs independently of service emulation.
api_labels=("NVN bootstrap", "Npad state", "audio renderer open")
api_entry={}
for sym,addr in exports.items():
    if sym=="nvnBootstrapLoader": api_entry[addr]=0
    elif sym.startswith("_ZN2nn3hid12GetNpadStateE"): api_entry[addr]=1
    elif sym.startswith("_ZN2nn5audio17OpenAudioRendererE"): api_entry[addr]=2
for idx,label in enumerate(api_labels):
    matches=[hex(addr) for addr,n in api_entry.items() if n==idx and addr in sites]
    print(label,"visited",matches)
yield_pcs={row[3] for row in service_events if row[0]=="YIELD"} if account else set()
lifter = Lifter(base, "c")
with (out/"entry.inc").open("w") as h:
    # Split by guest code page so the compiler can process units independently.
    chunks={}
    for pc, word in sorted(sites.items()):
        ins = lifter.lift(word, pc)
        next_pc = f"0x{pc+4:x}ull"
        code = ""
        dest = next_pc
        if ins.kind == "op":
            handlers = {4:"map_worker_stack(c);",8:"create_worker(c);",15:"set_worker_core(c);",0x16:"close_session(c);",0x21: "send_sync(c);", 0x13:"map_clock(c);",0x2c: "map_page(c);", 0x1f: "connect_named_port(c);", 0x25: "get_thread_id(c);", 6: "query_memory(c);", 12: "get_thread_priority(c);", 2: "apply_guest_readonly(c);", 3: "apply_guest_attribute(c);", 0x29: "get_memory_info(c);"}
            for n in (5,9,10,11,13,14,21,23,24,25,26,27,28,29,45): handlers[n] = "return;"
            code = handlers[(word >> 5) & 0xffff] if word & 0xffe0001f == 0xd4000001 else ins.code
        elif ins.kind in ("bl", "b"):
            dest = f"0x{ins.target:x}ull"
            if ins.kind == "bl": code = f"c->x[30] = {next_pc};"
        elif ins.kind == "bcond":
            dest = f"({ins.cond}) ? 0x{ins.target:x}ull : {next_pc}"
        elif ins.kind == "blr":
            code = f"uint64_t branch_address = {ins.target}; c->x[30] = {next_pc};"
            dest = "branch_address"
        elif ins.kind == "br":
            dest = ins.target
        elif ins.kind == "ret" and word == 0xd65f03c0:
            dest = "c->x[30]"
        else:
            raise ValueError((hex(pc), ins.kind))
        if startup and pc in api_entry:
            code=f"platform_call({api_entry[pc]}); "+code
        if startup and pc==0x700a575604:
            code="check_core_mask(c); "+code
        if startup and pc==0x70013e93f0:
            code="pak_search(c); "+code
        if startup and pc==0x700a57556c:
            assert word==0xd4000081
            code=f"if (c->tpidrro>={game_tlr:#x}ull && c->x[0]=={engine_threads[0]['dst']:#x}ull) {{c->pc={pc:#x}ull; return 1;}} " + code
        if startup and pc==0x700a5756bc:
            assert word==0xd4000421
            code=f"if (c->tpidrro>={game_tlr:#x}ull) {{c->pc={pc:#x}ull; return 1;}} " + code
        if startup and pc==0x700352f1f0:
            code="game_thread_entry(c); " + code
        if startup and pc == exports["nnMain"]:
            code = "game_entry(c); " + code
        if startup and pc == initial[2]:
            code = 'record_status("loader_ready returned", 0);'
        if startup and pc==0x7005922208:
            code = "ctor_returned(); " + code
        if startup and pc+4 in extra_calls:
            code = f"extra_enter({extra_calls[pc+4][0]},c->x[8]); " + code
        if startup and pc in extra_calls:
            code = f"extra_returned({extra_calls[pc][0]}); " + code
        if startup and pc in ctor_ids:
            code = f"visit_ctor({ctor_ids[pc]}); " + code
        if code=="return;": code=f"c->pc={pc:#x}ull; return 1;"
        if pc in yield_pcs:
            code=f"if (service_yield(c,{pc:#x}ull)) {{c->pc={pc:#x}ull; return 1;}} "+code
        chunks.setdefault(pc>>12,[]).append((pc,code,dest))
    parts=[]
    dispatch=[]
    remaining=0
    for page,rows in chunks.items():
        if remaining<=0:
            if parts: unit.close()
            parts.append(f"lift_{len(parts):03d}.c")
            unit=(out/parts[-1]).open("w")
            print('#include "probe_api.h"',file=unit)
            remaining=6000
        remaining-=len(rows)
        name=f"block_{page:x}"
        print(f"int {name}(Cpu *c);",file=h)
        dispatch.append(f"case {page:#x}ull: if ({name}(c)) return; break;")
        print(f"int {name}(Cpu *c) {{ switch(c->pc) {{",file=unit)
        for index,(pc,code,dest) in enumerate(rows):
            fall=index+1<len(rows) and rows[index+1][0]==pc+4 and dest==f"0x{pc+4:x}ull"
            end="" if fall else f"c->pc={dest}; return 0;"
            print(f"case {pc:#x}ull: {{ {code} {end} }}",file=unit)
        print('default: record_status("unknown guest PC",c->pc); memory_error=1; return 1;} }',file=unit)
    unit.close()
    (out/"parts.list").write_bytes(("\n".join(parts)+"\n").encode())
    print("static void init_entry(Cpu *c) { if (!c->pc) c->pc=INIT_PC;",file=h)
    print("for (unsigned step=0;step<300000000 && !memory_error;++step) {",file=h)
    print("if ((!SDK_START && c->pc==INIT_CHECKPOINT) || (SDK_START && (c->pc==initial_regs[3] || c->pc==0x30000010ull))) return;",file=h)
    print("switch(c->pc>>12) {",*dispatch,"default: record_status(\"unknown guest code page\",c->pc>>12); memory_error=1; return;} } if (!memory_error) record_status(\"dispatch limit at PC\",c->pc); memory_error=1;}",sep="\n",file=h)
regs = [emu.reg_read(getattr(reg, f"UC_ARM64_REG_X{i}")) for i in range(31)]
words = struct.unpack(f"<{stack_size//8}Q", emu.mem_read(stack,stack_size))
print("Checkpoint", hex(target), "modified pages", len(changed))
with (out/"init_layout.h").open("w") as h:
    print("static const unsigned char clock_data[4096]={"+",".join(map(str,clock_data))+"};",file=h)
    print(f"#define GAME_START {exports['nninitStartup']:#x}ull",file=h)
    print(f"#define INIT_PC {entry:#x}ull",file=h)
    print(f"#define CHILD_SP {child_sp:#x}ull",file=h)
    print(f"#define CHILD_TLR {worker_tlr:#x}ull",file=h)
    print(f"#define ADDRESS_LIMIT {limit:#x}ull", file=h)
    print("static const struct GuestRegion { uint64_t lo, hi; unsigned state, perm; } guest_regions[] = {", file=h)
    for lo, hi, state, perm in mapped:
        print(f"{{{lo:#x}ull,{hi:#x}ull,{state},{perm}}},", file=h)
    print("};",file=h)
    for key in ("dst","src","entry","arg"):
        print(f"#define WORKER_{key.upper()} {worker.get(key,0):#x}ull",file=h)
    for key in ("dst","src","entry","arg","length"):
        print(f"#define GAME_{key.upper()} {game.get(key,0):#x}ull",file=h)
    if account:
        if bulk_stage:
            print("#define BULK_STAGE 1",file=h)
            print("#define EXPECT_FILLS",gpu.fills,file=h)
            print("#define EXPECT_FILL_BYTES",gpu.fill_bytes,file=h)
            print("#define EXPECT_LINEAR",gpu.linear_copies,file=h)
            print("#define EXPECT_LINEAR_BYTES",gpu.linear_bytes,file=h)
            print("#define MAX_PACKET_WORDS",max(len(b)//4 for _,b in gpu.buffers),file=h)
        if input_stage:print("#define INPUT_STAGE 1",file=h)
        if pool_stage:
            print("#define POOL_STAGE 1",file=h)
            print("#define POOL_SUBMITS",sum(hnd==0x197 and m[0]==0x1220006 for hnd,m,_ in platform_ipc),file=h)
            print("#define POOL_WRITES",gpu.count,file=h)
            print("#define POOL_COPIES",gpu.copies,file=h)
            print("#define POOL_BYTES",gpu.copy_bytes,file=h)
        if stream_stage:print("#define STREAM_STAGE 1",file=h)
        if media_stage:print("#define MEDIA_STAGE 1",file=h)
        if audio_stage:print("#define AUDIO_STAGE 1",file=h)
        print("#define ACCOUNT_STAGE 1",file=h)
        print("enum EventKind {EV_READ,EV_IPC,EV_WAKE,EV_RESTORE,EV_YIELD,EV_DISPLAY,EV_PRIORITY,EV_CORE,EV_START,EV_WAIT,EV_SIGNAL,EV_JOIN,EV_MIXER,EV_SLEEP,EV_UNMAP,EV_POLL};",file=h)
        print("static const struct ServiceEvent {int kind,actor,index;uint64_t pc,a,b,lr,ticks;} service_events[]={",file=h)
        for op,actor,index,*values in service_events:
            print(f"{{EV_{op},{actor},{index},"+",".join(hex(v)+"ull" for v in values)+"},",file=h)
        print("};",file=h)
    if account:
        print("static const struct YieldPoint {unsigned step;uint64_t pc;unsigned visits;} yield_points[]={",file=h)
        for step,addr,n in yield_visits:
            print(f"{{{step},{addr:#x}ull,{n}}},",file=h)
        print("};",file=h)
    print(f"#define ENGINE_COUNT {len(engine_threads)}u",file=h)
    print("static const struct {uint64_t dst,src,length,entry,arg,sp,handle,priority,core,mask;} expected_tasks[]={",file=h)
    for t in engine_threads or [{}]:
        print("{"+",".join(f"{t.get(k,0):#x}ull" for k in ("dst","src","length","entry","arg","sp","handle","priority","core","mask"))+"},",file=h)
    print("};",file=h)
    print("static const struct {char name[33];uint64_t sp,regs[31];} parked_tasks[] = {",file=h)
    for item in engine_threads or [{}]:
        print("{"+json.dumps(item.get("name",""))+","+hex(item.get("saved_sp",0))+"ull,{"+",".join(hex(v)+"ull" for v in item.get("regs",[0]))+"}},",file=h)
    print("};",file=h)
    print(f"#define CHECK_QUERIES {len(queries)}u",file=h)
    print(f"#define CHECK_IPC {len(ipc_calls)}u",file=h)
    print(f"#define MAIN_PRIORITY {priority}u", file=h)
    print(f"#define SDK_START {int(startup)}",file=h)
    print("static const uint64_t initial_regs[31] = {" + ",".join(f"[{i}]={v:#x}ull" for i,v in initial.items()) + "};",file=h)
    print("static const uint64_t info_regions[16] = {" + ",".join(f"[{i}]={v:#x}ull" for i,v in regions.items()) + "};",file=h)
    print("static const uint64_t info_entropy[4] = {" + ",".join(f"[{i}]={v:#x}ull" for i,v in entropy.items()) + "};",file=h)
    print("static const unsigned info_order[] = {" + ",".join(map(str,info_types)) + "};",file=h)
    print(f"#define CTOR_GOAL {ctor_goal}u",file=h)
    print(f"#define STACK_BYTES {stack_size}u",file=h)
    print(f"#define MAIN_INIT {main_init:#x}ull",file=h)
    print(f"#define MAP_COUNT {len(physical)}u",file=h)
    print(f"#define MAP_BYTES {sum(physical.values())}ull",file=h)
    print("static const uint64_t expected_maps[][2] = {",file=h)
    for a,n in physical.items(): print(f"{{{a:#x}ull,{n:#x}ull}},",file=h)
    print("};",file=h)
    print(f"#define RESOURCE_BUDGET {resource_budget}ull",file=h)
    print(f"#define GUEST_BUDGET {guest_budget}ull",file=h)
    print(f"#define TLR_BASE {tlr:#x}ull\n#define THREAD_HANDLE {handle:#x}u",file=h)
    print("static const uint64_t expected_attributes[][3] = {",file=h)
    for a,l,v in attributes: print(f"{{{a:#x}ull,{l:#x}ull,{v}}},",file=h)
    print("};",file=h)
    print("static struct Image images[] = {",file=h)
    for n,b,m in modules:
        print(f'{{"{n}",0x{b:x}ull,{len(m.image)},0}},',file=h)
    print("};",file=h)
    page = emu.mem_read(regions[2],4096) if physical else bytes(4096)
    print("static const unsigned char expected_page[4096] = {" + ",".join(map(str,page)) + "};",file=h)
    vectors = b"".join(emu.reg_read(getattr(reg, f"UC_ARM64_REG_Q{i}")).to_bytes(16,"little") for i in range(32))
    for n,values in (("child_regs",child_regs),("child_vectors",child_vectors),("expected_regs",regs),("expected_frame",words),("expected_vectors",struct.unpack("<64Q", vectors))):
        print("static const uint64_t "+n+"[] = {"+",".join(hex(x)+"ull" for x in values)+"};",file=h)
    print(f"#define INIT_ENTRY init_entry\n#define INIT_CHECKPOINT 0x{target:x}ull",file=h)
    print("static const uint64_t expected_ro[][2] = {",file=h)
    for a,l in protected: print(f"{{{a:#x}ull,{l:#x}ull}},",file=h)
    print("};",file=h)
    print("static const uint64_t extra_modules[][3] = {",file=h)
    for _,b,m in modules[1:]:
        print(f"{{{b+m.dyn[12]:#x}ull,{b+m.dyn[25]:#x}ull,{m.dyn[27]//8}}},",file=h)
    print("};",file=h)
    print(f"#define EXPECTED_SP {emu.reg_read(reg.UC_ARM64_REG_SP):#x}ull",file=h)
    print(f"#define ROM_SIZE {vol.end if startup else 0}ull",file=h)
    print(f"#define COMMAND_OFFSET {command_offset if startup else 0}ull",file=h)
    print(f"#define COMMAND_SIZE {len(command) if startup else 0}u",file=h)
    print("static const uint64_t rom_pages[]={",file=h)
    rom_digest=14695981039346656037
    with (out/"rom.bin").open("wb") as blob:
        for address,page in (sorted(vol.pages.items()) if startup else [(0,bytes(4096))]):
            blob.write(page)
            for byte in page:
                rom_digest=((rom_digest^byte)*1099511628211)&0xffffffffffffffff
            print(f"{address:#x}ull,",file=h)
    print("};",file=h)
    print(f"#define ROM_DIGEST {rom_digest:#x}ull",file=h)
    print("static const uint64_t archive_reads[][3]={",file=h)
    for addr,off,size in (archive_reads if startup else [(0,0,0)]):
        print(f"{{{addr:#x}ull,{off:#x}ull,{size:#x}ull}},",file=h)
    print("};",file=h)
    print("static const uint64_t aoc_regs[31]={"+",".join(hex(v)+"ull" for v in (aoc_regs if startup else [0]))+"};",file=h)
    print(f"#define AOC_SP {aoc_sp if startup else 0:#x}ull",file=h)
    print("static const struct { unsigned handle, request[64], reply[64]; } offline_ipc[] = {",file=h)
    for hnd,request,response in (startup_ipc if startup else [(0,[0],[0])]):
        print("{"+hex(hnd)+",{"+",".join(map(hex,request))+"},{"+",".join(map(hex,response or [0]))+"}},",file=h)
    print("};",file=h)
    print(f"#define HID_BASE {hid_base:#x}ull",file=h)
    print("static const struct {unsigned handle,request[64],reply[64];} platform_ipc[]={",file=h)
    for hnd,request,response in (platform_ipc if startup else [(0,[0],[0])]):
        print("{"+hex(hnd)+",{"+",".join(map(hex,request))+"},{"+",".join(map(hex,response))+"}},",file=h)
    print("};",file=h)
    print("static const struct {unsigned step;uint64_t addr;unsigned n;unsigned char before[512],after[512];} gpu_effects[]={",file=h)
    for step,addr,pre,post in (gpu_effects if startup else [(0,0,bytes(1),bytes(1))]):
        print("{"+str(step)+","+hex(addr)+"ull,"+str(len(pre))+",{"+",".join(map(str,pre))+"},{"+",".join(map(str,post))+"}},",file=h)
    print("};",file=h)
    print("static const struct {uint64_t va,n,guest;unsigned kind;} gpu_maps[]={",file=h)
    for row in (submission_maps if startup else [(0,0,0,0)]):
        print("{"+",".join(hex(v)+"ull" for v in row)+"},",file=h)
    print("};",file=h)
    print("static const struct {uint64_t va,words,digest;} push_buffers[]={",file=h)
    for va,buffer in (gpu.buffers if startup else [(0,bytes(4)),(0,bytes(4))]):
        digest=14695981039346656037
        for byte in buffer: digest=((digest^byte)*1099511628211)&0xffffffffffffffff
        print(f"{{{va:#x}ull,{len(buffer)//4},{digest:#x}ull}},",file=h)
    print("};",file=h)
    full = changed
    print("static const struct {uint64_t addr,hash;} full_pages[] = {",file=h)
    if fast:
        trace.page_digest.argtypes=[ct.c_char_p]
        trace.page_digest.restype=ct.c_uint64
    for page in sorted(full):
        data=emu.mem_read(page,4096)
        if fast:
            digest=trace.page_digest(bytes(data))
        else:
            digest=14695981039346656037
            for byte in data:
                digest=((digest^byte)*1099511628211)&0xffffffffffffffff
        print(f"{{{page:#x}ull,{digest:#x}ull}},",file=h)
    print("};",file=h)
print(f"Reference entered {entry:#x} and reached {target:#x}")
