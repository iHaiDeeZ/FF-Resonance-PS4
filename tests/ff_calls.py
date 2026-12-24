"""Reference results from the original NSO for the two console call fixtures."""
from pathlib import Path
import struct
import sys
import unicorn
from unicorn import arm64_const as reg

sys.path.insert(0, "references/totk/recomp")
from nso import Nso

base = 0x7000000000
data = 0x200000
top = data + 0x2000
stop = 0x400000
nso = Nso("input/extracted/0100606026F12000/exefs/main")
for indirect in (False, True):
    emu = unicorn.Uc(unicorn.UC_ARCH_ARM64, unicorn.UC_MODE_ARM)
    for page in (0x40d000, 0x3f3000, 0x25000, 0xe3000):
        emu.mem_map(base + page, 4096)
        emu.mem_write(base + page, bytes(nso.image[page:page+4096]))
    emu.mem_map(data, 8192)
    emu.mem_map(stop, 4096)
    emu.mem_write(data + 0x70, b"\x39")
    emu.mem_write(data, struct.pack("<Q", data + 256))
    emu.mem_write(data + 256 + 0x90, struct.pack("<Q", base + 0xe3c30))
    for r, v in [(reg.UC_ARM64_REG_X0,data),(reg.UC_ARM64_REG_X19,19),
                 (reg.UC_ARM64_REG_X29,29),(reg.UC_ARM64_REG_LR,stop),(reg.UC_ARM64_REG_SP,top)]:
        emu.reg_write(r,v)
    pc = 0x25488 if indirect else 0x40d2b8
    emu.emu_start(base + pc,stop,count=128)
    assert emu.reg_read(reg.UC_ARM64_REG_PC)==stop
    assert [emu.reg_read(r) for r in (reg.UC_ARM64_REG_X19,reg.UC_ARM64_REG_X29,reg.UC_ARM64_REG_LR,reg.UC_ARM64_REG_SP)]==[19,29,stop,top]
    print(hex(pc), hex(emu.reg_read(reg.UC_ARM64_REG_X0)), bytes(emu.mem_read(data+0x30,16)).hex())
