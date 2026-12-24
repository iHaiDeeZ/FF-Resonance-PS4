"""Exercise the local restore path before tracing workers from the saved game."""
from pathlib import Path
import sys

from trace_cache import restore, save
from gpu_boot import GpuBoot
from display_boot import BufferQueue

def test_restore():
    # Use the relocated image but no startup instructions or hardware connections.
    s={}
    src=Path("port/prepare_init.py").read_text()
    exec(src.split("emu.emu_start(entry, 0, count=2000000)")[0],s)
    uc=s["emu"]
    reg=s["reg"]
    gpu=GpuBoot()
    gpu.mapping_history=[]
    s.update(active=-1,game={},gpu=gpu,queue=BufferQueue(),
             vol=s["RomFS"](s["exefs"].parent/"romfs"),archive_reads=[],clock_base=0x31002000)
    uc.reg_write(reg.UC_ARM64_REG_Q2,(1<<119)+3)
    s["parked"]={4:uc.context_save()}
    uc.reg_write(reg.UC_ARM64_REG_Q2,7)
    uc.mem_write(0x20000000,bytes.fromhex("a10100d4"))
    uc.reg_write(reg.UC_ARM64_REG_PC,0x20000000)
    s["sites"][0x20000000]=0xd40001a1
    data=bytes(range(256))*16
    h=14695981039346656037
    for b in data:h=((h^b)*1099511628211)&0xffffffffffffffff
    digest=s["trace"].page_digest
    digest.argtypes=[s["ct"].c_char_p]
    digest.restype=s["ct"].c_uint64
    assert digest(data)==h
    cache=s["out"]/"smoke.cache"
    save(s,cache)
    loaded={}
    restore(loaded,cache)
    assert loaded["emu"].reg_read(reg.UC_ARM64_REG_PC)==0x20000000
    assert loaded["emu"].reg_read(reg.UC_ARM64_REG_Q2)==7
    loaded["emu"].context_restore(loaded["parked"][4])
    assert loaded["emu"].reg_read(reg.UC_ARM64_REG_Q2)==(1<<119)+3
    s["target"]=0x20000000
    uc.mem_write(s["target"],bytes.fromhex("210400d4"))
    s["sites"][s["target"]]=0xd4000421
    save(s,cache)
    restored={}
    restore(restored,cache)
    assert restored["emu"].reg_read(reg.UC_ARM64_REG_PC)==restored["target"]
    print("PASS: page digest, priority and IPC stops, active registers and parked SIMD state")

if __name__=="__main__":
    sys.argv=[sys.argv[0],"build/cache-test","--fast","--compact","--audio-recomp"]
    test_restore()
