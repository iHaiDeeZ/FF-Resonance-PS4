"""Run under WSL from the project root with the pinned reference checkout installed."""
from pathlib import Path
import struct
import subprocess
import sys

root = Path("build/homebrew")
root.mkdir(parents=True, exist_ok=True)
subprocess.run(["clang-21", "--target=aarch64-none-elf", "-c", "tests/probe.S",
                "-o", root/"probe.o"], check=True)
subprocess.run(["llvm-objcopy-21", "-O", "binary", "--only-section=.text",
                root/"probe.o", root/"probe.bin"], check=True)
text = (root/"probe.bin").read_bytes()
mod0 = struct.pack("<4s6i", b"MOD0", 4096, 4112, 4112, 28, 28, 0)
segments = (text, mod0, bytes(16))
header = bytearray(256)
header[:4] = b"NSO0"
offset = len(header)
for index, segment in enumerate(segments):
    struct.pack_into("<III", header, 16 + index*16, offset, index*4096, len(segment))
    struct.pack_into("<I", header, 96 + index*4, len(segment))
    offset += len(segment)
(root/"main").write_bytes(header + b"".join(segments))
subprocess.run([sys.executable, "references/totk/tests/diff/lift.py", "--exefs", root,
                "--modules", "main", "--encodings", "20", "--cases", "16",
                "--jobs", "2", "--cflags=-march=btver2"], check=True)
