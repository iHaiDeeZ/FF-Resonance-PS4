"""Translate one directly called constant-returning AArch64 function to C."""
import ctypes
import struct
import sys
from pathlib import Path

data = Path(sys.argv[1]).read_bytes()
if data[:4] != b"NSO0":
    sys.exit("Expected NSO0")
offset, base, size = struct.unpack_from("<III", data, 16)
if data[12] & 1:
    stored, = struct.unpack_from("<I", data, 96)
    output = ctypes.create_string_buffer(size)
    decoder = ctypes.CDLL("liblz4.so.1").LZ4_decompress_safe
    if decoder(data[offset:offset+stored], output, stored, size) != size:
        sys.exit("Invalid compressed text")
    code = output.raw
else:
    code = data[offset:offset+size]
words = memoryview(code).cast("I")
for pc, word in enumerate(words):
    if word >> 26 != 0b100101:
        continue
    delta = word & 0x3ffffff
    if delta & 0x2000000:
        delta -= 0x4000000
    target = pc + delta
    if not 0 <= target < len(words)-1:
        continue
    op = words[target]
    if op & 0xffe0001f == 0x52800000 and words[target+1] == 0xd65f03c0:
        value = (op >> 5) & 0xffff
        print(f"/* NSO offset {base+target*4:#x}, BL at {base+pc*4:#x} */")
        print(f"unsigned translated_leaf(void) {{ return {value}u; }}")
        break
else:
    sys.exit("No supported leaf found")
