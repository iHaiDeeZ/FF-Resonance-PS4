"""Measure the relative-address span used by the dispatch table for linked modules."""
import argparse
import json
import re
import subprocess
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("object", type=Path)
parser.add_argument("--table", type=Path, nargs="+", default=[Path("build/lifted/main/main_table.c")])
args = parser.parse_args()
targets = set()
guest_addresses = []
for table in args.table:
    module = table.stem.removesuffix("_table")
    source = table.read_text()
    array = re.search(rf'{module}_fn_ptrs\[\]\s*=\s*\{{([^}}]*)\}}', source, re.S)
    if not array:
        raise SystemExit(f"Cannot find function pointers in {table}")
    names = re.findall(r'\bf_[a-f0-9]+\b', array[1])
    if not names:
        raise SystemExit(f"Empty function table in {table}")
    address_array = re.search(rf'{module}_fn_addrs\[\]\s*=\s*\{{([^}}]*)\}}', source, re.S)
    if not address_array:
        raise SystemExit(f"Missing guest addresses in {table}")
    addresses = [int(value, 16) for value in re.findall(r'0x[0-9a-f]+', address_array[1])]
    if len(addresses) != len(names) or addresses != sorted(set(addresses)):
        raise SystemExit(f"Invalid dispatch table in {table}")
    targets.update(names)
    guest_addresses.extend(addresses)
symbols = subprocess.check_output(["llvm-objdump-21", "-t", args.object], text=True)
locations = {}
for line in symbols.splitlines():
    fields = line.split()
    if fields and fields[-1] in targets:
        if fields[-3] != ".text":
            raise SystemExit(f"Unexpected code section: {line}")
        locations[fields[-1]] = int(fields[0], 16)
if not targets or locations.keys() != targets:
    raise SystemExit("Incomplete function table or missing target symbols")
lo, hi = min(locations.values()), max(locations.values())
span = hi - ((lo & ~15) - 16)
guest_span = max(guest_addresses) + 4 - min(guest_addresses)
print(json.dumps(dict(functions=len(targets), lowest=lo, highest=hi,
                      span_bytes=span, headroom_bytes=0xffffffff-span,
                      guest_span_bytes=guest_span, guest_fits=guest_span <= 1 << 30,
                      fits=span <= 0xffffffff), indent=2))
