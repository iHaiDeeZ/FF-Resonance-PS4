"""Select complete generated functions for the PS4 CPU probe, callees first."""
from pathlib import Path

print('#include "cpu.h"')
for chunk, addresses in [
    ("0007", ("70000e3c30", "70000e6b58", "700010aaf8")),
    ("0027", ("70003f37a0", "700040d2b8")),
    ("0000", ("7000025488",)),
]:
    source = Path(f"build/lifted/main/main_{chunk}.c").read_text()
    for address in addresses:
        start = source.index(f"void f_{address}(Cpu *c) {{")
        end = source.index("\n}", start) + 2
        print(source[start:end])
