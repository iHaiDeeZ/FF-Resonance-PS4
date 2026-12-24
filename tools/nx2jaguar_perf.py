"""Rank busy rendering intervals from a live runtime log, keeping capture stalls visible separately."""
import argparse
import re
from pathlib import Path
from statistics import median

PERF = re.compile(r"^\[\s*([\d.]+) t\d+\] perf: ([\d.]+) fps .*? replay ([\d.]+) .*?GPU wait ([\d.]+), GPU ([\d.]+) \| (\d+) draws")
GAPS = re.compile(r"(\d+) gaps >40ms \((\d+) >50ms\), worst ([\d.]+) ms")


def slow_runs(samples, threshold):
    """Contiguous one-second samples, split on stalls or filtered-out seconds."""
    run = []
    for sample in samples:
        if run and (sample[1] > threshold or not 0 < sample[0] - run[-1][0] <= 1.6):
            yield run
            run = []
        if 0 < sample[1] <= threshold:
            run.append(sample)
    if run:
        yield run


def report(path, start, end, minimum, threshold=None):
    samples, gaps = [], []
    for line in path.read_text(errors="replace").splitlines():
        stamp = re.match(r"^\[\s*([\d.]+) ", line)
        if not stamp or not start <= float(stamp[1]) <= end:
            continue
        m = PERF.match(line)
        if m and int(m[6]) >= minimum:
            samples.append(tuple(map(float, m.groups())))
        g = GAPS.search(line)
        if g:
            gaps.append(tuple(map(float, g.groups())))
    print(path)
    if gaps:
        print("All ten-second windows ending in range, including loads and captures")
        print("  >40 ms %d   >50 ms %d   max %.1f ms" %
              (sum(g[0] for g in gaps), sum(g[1] for g in gaps), max(g[2] for g in gaps)))
    if not samples:
        print("No matching one-second samples")
        return
    print("%d one-second samples with >=%d draws/frame, median %.1f FPS, %d below 29 FPS" %
          (len(samples), minimum, median(s[1] for s in samples), sum(s[1] < 29 for s in samples)))
    if threshold is not None:
        print("Longest runs at or below %.1f FPS, including captures and loads" % threshold)
        print("first(s)  last(s)  samples  median FPS   replay    wait     GPU   draws")
        for run in sorted(slow_runs(samples, threshold), key=len, reverse=True)[:10]:
            print("%8.1f %8.1f %8d %11.1f %8.1f %7.1f %7.1f %7.0f" %
                  (run[0][0], run[-1][0], len(run), *(median(col) for col in list(zip(*run))[1:])))
    print(" end(s)    FPS  replay(ms)  wait(ms)  GPU(ms)  draws")
    for row in sorted(samples, key=lambda s: -s[2])[:8]:
        print("%7.1f %6.1f %11.1f %9.1f %8.1f %6d" % row)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", type=Path, nargs="+")
    parser.add_argument("--start", type=float, default=0)
    parser.add_argument("--end", type=float, default=float("inf"))
    parser.add_argument("--min-draws", type=int, default=0)
    parser.add_argument("--slow-fps", type=float, help="Show the longest consecutive slow intervals")
    args = parser.parse_args()
    for log in args.logs:
        report(log, args.start, args.end, args.min_draws, args.slow_fps)
