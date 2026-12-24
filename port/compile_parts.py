"""Compile only the translation units listed by the current lift."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import subprocess
import os
import sys

directory = Path(sys.argv[1])
flags = sys.argv[2:]
# FF_PART_OPT picks the level for the translated code (default O0). Optimized levels add
# -fno-strict-aliasing, as TotK's build_game.py does for the same lifted code.
level = os.environ.get("FF_PART_OPT", "O0")
opt = ["-" + level] + ([] if level == "O0" else ["-fno-strict-aliasing"])
def compile_unit(name):
    src = directory / name
    subprocess.run(["clang-21", *flags, "-Iport", *opt, "-c", str(src),
                    "-o", str(src.with_suffix(".o"))],check=True)
with ThreadPoolExecutor(max_workers=8) as pool:
    list(pool.map(compile_unit,(directory/"parts.list").read_text().splitlines()))
