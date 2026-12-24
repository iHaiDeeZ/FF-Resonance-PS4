import struct
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, "references/totk/recomp")
from lifter import Lifter

folder = Path("build/hello-switch")
symbols = subprocess.check_output(["llvm-nm-21", "-S", folder/"hello_switch.elf"], text=True)
entry, size, _, _ = next(line.split() for line in symbols.splitlines() if line.endswith(" T hello_message"))
start, size = int(entry, 16), int(size, 16)
nro = (folder/"hello_switch.nro").read_bytes()
text_start, text_size = struct.unpack_from("<II", nro, 0x20)
assert nro[16:20] == b"NRO0" and text_start <= start < start + size <= text_start + text_size
lifter = Lifter(0, simd="c")
print('#include "cpu.h"\nvoid hello_message(char *out) {\n Cpu state = {0}, *c = &state;\n c->x[0] = (uintptr_t)out;')
for pc in range(start, start + size, 4):
    ins = lifter.lift(struct.unpack_from("<I", nro, pc)[0], pc)
    if pc == start + size - 4:
        assert ins.kind == "ret"
    elif ins.kind == "op":
        print(ins.code)
    else:
        raise ValueError(f"Unexpected instruction at {pc:#x}")
print("}")
