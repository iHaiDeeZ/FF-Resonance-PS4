"""Local ARM64 replay cache at a quiescent service boundary. Never packaged."""
import ast
import hashlib
import marshal
from pathlib import Path
import sys
import zlib

from unicorn import arm64_const as reg
from gpu_boot import GpuBoot
from display_boot import BufferQueue
from romfs import RomFS

_REGS = [getattr(reg,"UC_ARM64_REG_"+name) for name in (
    ["X%d"%i for i in range(31)]+["Q%d"%i for i in range(32)]+
    ["SP","PC","NZCV","FPCR","FPSR","TPIDRRO_EL0","TPIDR_EL0"])]
_KEYS = """target initial game_phase game game_tlr worker clock_base hid_base clock_data
    protected attributes child_regs child_vectors child_sp service ticks pending_counter
    ipc_calls closed opened info_types info_reply queries loader_returns ctor_trace ctor_returns
    physical changed extra_done tls_reads clock_reads engine_threads active command_offset
    command archive_reads schedule platform_ipc startup_ipc gpu_effects pending_rhi_key
    signaled_rhi_key service_events yield_visits magic ok priority handle regions
    command_length aoc_regs aoc_sp mapped info_count worker_tlr sites""".split()

def identity(s):
    files=[s["exefs"]/n for n,_,_ in s["modules"]]
    files += sorted(p for p in (s["exefs"].parent/"romfs").rglob("*") if p.is_file())
    return (2,s["unicorn"].__version__,sys.version_info[:2],
            [(str(p),p.stat().st_size,p.stat().st_mtime_ns) for p in files])

def registers(ctx):
    return [ctx.reg_read(r) for r in _REGS]

def set_regs(ctx,values):
    for r,v in zip(_REGS,values,strict=True):ctx.reg_write(r,v)

def parked_registers(s):
    # The generic Unicorn context accessor truncates Q registers on some bindings.
    # Read through the architecture-specific CPU accessor for full 128-bit values.
    uc=s["emu"]
    original=uc.context_save()
    result={}
    try:
        for i,ctx in s["parked"].items():
            uc.context_restore(ctx)
            result[i]=registers(uc)
    finally:uc.context_restore(original)
    return result

def digest(s):
    """Compare every mapped byte and the execution registers of each saved thread."""
    uc=s["emu"]
    result=hashlib.sha256()
    for lo,hi,flags in sorted(uc.mem_regions()):
        for pos in range(lo,hi+1,1<<22):
            result.update(uc.mem_read(pos,min(1<<22,hi-pos+1)))
    threads=parked_registers(s)
    for values in [registers(uc)]+[threads[i] for i in sorted(threads)]:
        result.update(repr(values).encode())
    return result.hexdigest()

def save(s,path):
    uc=s["emu"]
    assert s["active"]==-1 and s["pending_counter"] is None
    s["at_svc"]({s["target"]:33,0x700a575668:24}.get(uc.reg_read(s["reg"].UC_ARM64_REG_PC),13))
    state={k:s[k] for k in _KEYS if k in s}
    state["engine_threads"]=[{k:v for k,v in t.items() if k!="context"} for t in s["engine_threads"]]
    state["game"]={k:v for k,v in s["game"].items() if k!="context"}
    for k,v in state.items():
        if k=="sites":continue
        try:marshal.dumps(v)
        except ValueError as e:raise ValueError(("unsupported state",k,type(v))) from e
    extra=(vars(s["gpu"]),vars(s["queue"]),s["vol"].pages,s["vol"].reads)
    contexts=parked_registers(s)
    temp=path.with_suffix(".partial")
    with temp.open("wb") as f:
        marshal.dump(identity(s),f)
        marshal.dump((state,extra,registers(uc),contexts),f)
        prior=s["trace"].prior_visits
        prior.argtypes=[s["ct"].c_uint64]
        marshal.dump({p:n for p in s["sites"] if (n:=prior(p))},f)
        regions=list(uc.mem_regions())
        marshal.dump(regions,f)
        for lo,hi,flags in regions:
            for pos in range(lo,hi+1,1<<22):
                data=uc.mem_read(pos,min(1<<22,hi+1-pos))
                marshal.dump(zlib.compress(data,1),f)
        marshal.dump(("complete",digest(s)),f)
    temp.replace(path)
    print("Saved CPU and worker cache",path,path.stat().st_size)

def restore(s,path):
    # Run only loader setup and the helper definitions from the project.
    src=Path("port/prepare_init.py").read_text()
    prefix,remaining=src.split("emu.emu_start(entry, 0, count=2000000)",1)
    exec(compile(prefix,"port/prepare_init.py","exec"),s)
    tree=ast.parse(remaining)
    helpers=[n for n in ast.walk(tree) if isinstance(n,ast.FunctionDef) and n.col_offset==4]
    exec(compile(ast.Module(body=helpers,type_ignores=[]),"port/prepare_init.py","exec"),s)
    uc=s["emu"]
    with path.open("rb") as f:
        if marshal.load(f)!=identity(s):raise ValueError("Guest files or emulator version changed")
        state,extra,current,contexts=marshal.load(f)
        s.update(state)
        gpu,queue,pages,reads=extra
        s["gpu"]=GpuBoot()
        vars(s["gpu"]).update(gpu)
        s["queue"]=BufferQueue()
        vars(s["queue"]).update(queue)
        s["submission_maps"]=s["gpu"].mapping_history
        s["vol"]=RomFS(s["exefs"].parent/"romfs")
        s["vol"].pages=pages
        s["vol"].reads=reads
        trace=s["trace"]
        trace.restore_site.argtypes=[s["ct"].c_uint64,s["ct"].c_uint32,s["ct"].c_uint32]
        counts=marshal.load(f)
        for pc,w in s["sites"].items():
            trace.restore_site(pc,w,counts.get(pc,0))
        trace.start_visits()
        for lo,hi,_ in list(uc.mem_regions()):uc.mem_unmap(lo,hi-lo+1)
        for lo,hi,flags in marshal.load(f):
            uc.mem_map(lo,hi-lo+1,flags)
            for pos in range(lo,hi+1,1<<22):
                data=zlib.decompress(marshal.load(f))
                assert len(data)==min(1<<22,hi+1-pos)
                uc.mem_write(pos,data)
        status,expected=marshal.load(f)
        if status!="complete":raise ValueError("Incomplete replay cache")
    base=s["clock_base"]
    uc.hook_add(s["unicorn"].UC_HOOK_MEM_READ,lambda u,a,p,n,v,d:s["clock_reads"].append(p-base),
                begin=base,end=base+4095)
    s["parked"]={}
    for i,values in contexts.items():
        set_regs(uc,values)
        s["parked"][i]=uc.context_save()
    set_regs(uc,current)
    s["at_svc"]({s["target"]:33,0x700a575668:24}.get(uc.reg_read(s["reg"].UC_ARM64_REG_PC),13))
    if digest(s)!=expected:raise ValueError("Memory or register restore mismatch")
    print("Restored",len(s["sites"]),len(s["archive_reads"]),len(s["parked"]))
