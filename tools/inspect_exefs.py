"""Report the NSO modules and segment layout of an extracted Switch ExeFS."""

import argparse
import json
import struct
from pathlib import Path


def inspect_module(path):
    size = path.stat().st_size
    with path.open("rb") as stream:
        header = stream.read(0x100)
    if header[:4] != b"NSO0":
        return None
    if len(header) < 0x100:
        raise ValueError(f"{path.name}: truncated NSO header")
    flags = struct.unpack_from("<I", header, 0xC)[0]
    segments = {}
    for index, name in enumerate(("text", "rodata", "data")):
        offset, address, length = struct.unpack_from("<III", header, 0x10 + 16 * index)
        compressed = bool(flags & (1 << index))
        stored = struct.unpack_from("<I", header, 0x60 + 4 * index)[0] if compressed else length
        if stored and (offset < 0x100 or offset + stored > size):
            raise ValueError(f"{path.name}: {name} outside file")
        segments[name] = dict(file_offset=offset, memory_offset=address,
                              memory_size=length, stored_size=stored, compressed=compressed)
    return dict(module=path.name, build_id=header[0x40:0x60].hex(), segments=segments,
                bss_size=struct.unpack_from("<I", header, 0x3C)[0])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exefs", type=Path)
    args = parser.parse_args()
    try:
        modules = []
        for path in sorted(args.exefs.iterdir()):
            if path.is_file():
                module = inspect_module(path)
                if module:
                    modules.append(module)
        if not any(module["module"] == "main" for module in modules):
            raise ValueError("ExeFS must contain a main NSO")
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")
    print(json.dumps(modules, indent=2))


if __name__ == "__main__":
    main()
