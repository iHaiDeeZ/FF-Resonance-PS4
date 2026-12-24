#!/usr/bin/env python3
"""Link order of the hot lifted functions, from profiles: the f_<address> functions that took samples, hottest first,
for tools/full_build.sh (FULL_ORDER, default build/full/order.txt; ld.lld --symbol-ordering-file).

The library is ~400 MiB of code and a frame runs a few MiB of it, spread over the whole image in address order. Put
together at the start of .text, the hot functions share pages (fewer TLB misses: the Jaguar has 32 L1 ITLB entries)
and cache lines with other hot code. The order changes no code, only where each function's section goes.

  perf report -i perf.data --no-children --sort sym --stdio > perf_sym.txt     (one or more runs)
  python3 tools/hle/hot_order.py perf_sym.txt [...] > build/full/order.txt

Input: `perf report --sort sym` text (lines `  1.23%  [.] f_7000470e14`), or `perf script` output; samples of the
same function in several files add up (by percentage for report text, by count for perf script). Native HLE routines
(ff_hle_*) and the other hidden helpers of the library are kept too.
"""
import collections
import re
import sys

REPORT = re.compile(r'^\s*([0-9.]+)%\s+(?:.*?\s)?\[[.k]\]\s+(\S+)')
SCRIPT = re.compile(r'\s(f_[0-9a-f]+|ff_hle_\w+|ff_fma2?)\+0x[0-9a-f]+')


def main(paths):
    weight = collections.Counter()
    for p in paths:
        with open(p, errors='replace') as f:
            for line in f:
                m = REPORT.match(line)
                if m:
                    sym = m.group(2)
                    if sym.startswith(('f_', 'ff_hle_', 'ff_fma')):
                        weight[sym] += float(m.group(1))
                    continue
                m = SCRIPT.search(line)
                if m:
                    weight[m.group(1)] += 1
    for sym, _ in weight.most_common():
        print(sym)
    print(f'hot_order: {len(weight)} functions from {len(paths)} profile(s)', file=sys.stderr)


if __name__ == '__main__':
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    main(sys.argv[1:])
