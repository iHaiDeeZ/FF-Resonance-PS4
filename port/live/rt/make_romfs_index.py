"""Write the RomFS index the live runtime serves fsp-srv's IStorage from.

The image is the one port/romfs.py lays out from the extracted RomFS tree (the same offsets the recorded startup
read), described as extents: the header and the four tables as bytes, every file as (offset, size, relative path).
The runtime (fs.c) reads file extents from the tree on demand; gaps read as zero.

Usage: python3 make_romfs_index.py <romfs dir> <out file>
Format (little endian): "FFRI", u32 version 1, u64 image size, u32 extent count, then per extent
u64 offset, u64 size, u32 kind (0 bytes, 1 file), u32 length, then length bytes (data, or the UTF-8 path).
"""
import struct
import sys
from pathlib import Path

here = Path(__file__).resolve()
sys.path.insert(0, str(here.parents[2]))   # the project's port/ directory
from romfs import RomFS                     # noqa: E402

root = Path(sys.argv[1]).resolve()
out = Path(sys.argv[2])
vol = RomFS(root)
extents = sorted(vol.extents, key=lambda e: e[0])
with out.open("wb") as f:
    f.write(b"FFRI" + struct.pack("<IQI", 1, vol.end, len(extents)))
    for off, size, src in extents:
        if isinstance(src, Path):
            data = str(src.resolve().relative_to(root)).replace("\\", "/").encode()
            kind = 1
        else:
            data = bytes(src)
            kind = 0
        f.write(struct.pack("<QQII", off, size, kind, len(data)))
        f.write(data)
print(f"{len(extents)} extents, image {vol.end} bytes ({vol.end:#x})")
