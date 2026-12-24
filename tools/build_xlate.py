"""Build FF Resonance's shader translator: build/xlate/publish/totk_xlate(.exe) (Switch Maxwell code -> SPIR-V for Vulkan).

It is TotK Recomp's translator (references/totk/tools/xlate: Program.cs, the csproj and its Ryujinx 1.3.2 patches) over the
vendored Ryujinx shader source in references/totk/tools/vendor/ryujinx. That tree stays untouched: it is copied to
build/xlate/ryujinx and patched there.

Patches left out, because they tune TotK's own shadows and no job flag turns them off:
  0010-pcss-for-cascade-compares, 0011-shadow-filter-spread, 0017-pcss-per-cascade.
The others are translation fixes (call arguments, dead-code removal, bitfields, funnel shifts, D16 compare rounding,
unlinked outputs, point size, zero locals, subgroup ops) or are off unless a job asks for them (0015, "mvprev").

Program.cs comes from tools/xlate_ff/Program.cs, FF's copy of TotK's (job-configurable c[2] handle layout covering
combined textures and images as well as separate textures; see its header); the csproj and the patches are TotK's.

TotK builds a NativeAOT exe, which on Windows also needs the MSVC linker. This script builds a framework-dependent
Release publish instead (needs only the .NET 10 SDK); --aot asks for NativeAOT. The translator runs on the PC: the PS4
gets the SPIR-V it produces (an offline shader pack), never the translator.

  python tools/build_xlate.py [--aot]
"""

import argparse
import hashlib
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TOTK = ROOT / "references" / "totk" / "tools"
VENDOR = TOTK / "vendor" / "ryujinx"
XLATE = TOTK / "xlate"
PROGRAM = ROOT / "tools" / "xlate_ff" / "Program.cs"   # FF's copy (see the docstring)
BUILD = ROOT / "build" / "xlate"
SKIP = {"0010-pcss-for-cascade-compares.patch", "0011-shadow-filter-spread.patch", "0017-pcss-per-cascade.patch"}
FF_PATCHES = ROOT / "tools" / "xlate_ff" / "patches"   # FF's own fixes, applied after TotK's
# The identity is part of every shader key, and with them of the console's miss records and the pipeline recipes. FF's
# fixes keep it: a fix is shipped by translating every record again into a new cache (make_shader_pack.py misses
# --cache <new>), so the same keys hold the corrected code. Never mix a cache of before a fix with one of after it.
KEY_IDENTITY = "780e3378607db0441a66b450700f3a5e9e7aa9bbd1a88a616e7d088fcc81fcae"
WIN = os.name == "nt"
EXE = "totk_xlate.exe" if WIN else "totk_xlate"


def prepare_sources() -> Path:
    src = BUILD / "ryujinx"
    shutil.rmtree(src, ignore_errors=True)
    shutil.copytree(VENDOR, src)
    for junk in list(src.glob("src/*/obj")) + list(src.glob("src/*/bin")):
        shutil.rmtree(junk)
    patches = [p for p in sorted((XLATE / "patches").glob("*.patch")) if p.name not in SKIP]
    patches += sorted(FF_PATCHES.glob("*.patch"))
    for patch in patches:
        for extra in (["--check"], []):
            r = subprocess.run(["git", "apply", *extra, "--whitespace=nowarn", "--directory", "ryujinx", str(patch)],
                               cwd=BUILD, capture_output=True, text=True)
            if r.returncode != 0:
                sys.exit(f"patch does not apply: {patch.name}\n{r.stdout}{r.stderr}")
        print(f"applied {patch.name}")
    print(f"left out: {', '.join(sorted(SKIP))}")
    return src


def identity() -> str:
    """sha256 over the translator's inputs: the shader cache key carries it, so a translator change re-keys the cache."""
    h = hashlib.sha256()
    files = [Path(__file__).resolve(), PROGRAM, XLATE / "totk_xlate.csproj",
             *(p for p in sorted((XLATE / "patches").glob("*.patch")) if p.name not in SKIP)]
    for f in files:
        h.update(f"{f.name}\0{hashlib.sha256(f.read_bytes()).hexdigest()}\n".encode())
    for f in sorted(FF_PATCHES.glob("*.patch")):
        h.update(f"ff/{f.name}\0{hashlib.sha256(f.read_bytes()).hexdigest()}\n".encode())
    for p in sorted(VENDOR.rglob("*")):
        rel = p.relative_to(VENDOR)
        if p.is_file() and not (len(rel.parts) > 2 and rel.parts[0] == "src" and rel.parts[2] in ("obj", "bin")):
            h.update(f"vendor/{rel.as_posix()}\0{hashlib.sha256(p.read_bytes()).hexdigest()}\n".encode())
    return h.hexdigest()


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--aot", action="store_true", help="NativeAOT (Windows: needs the MSVC build tools)")
    a = ap.parse_args()
    started = time.time()
    dotnet = shutil.which("dotnet") or (r"C:\Program Files\dotnet\dotnet.exe" if WIN else None)
    if not dotnet or not Path(dotnet).exists():
        sys.exit("missing: dotnet (.NET 10 SDK)")
    BUILD.mkdir(parents=True, exist_ok=True)
    src = prepare_sources()
    work = BUILD / "xlate"
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    shutil.copy2(PROGRAM, work / "Program.cs")
    shutil.copy2(XLATE / "totk_xlate.csproj", work / "totk_xlate.csproj")
    out = BUILD / "publish"
    shutil.rmtree(out, ignore_errors=True)
    cmd = [dotnet, "publish", str(work / "totk_xlate.csproj"), "-c", "Release", "-r", "win-x64" if WIN else "linux-x64",
           "-p:InvariantGlobalization=true", f"-p:RyuSrc={src}", "-o", str(out), "-nologo"]
    cmd += ["-p:PublishAot=true"] if a.aot else ["--self-contained", "false", "-p:PublishReadyToRun=true"]
    env = dict(os.environ, DOTNET_CLI_TELEMETRY_OPTOUT="1", DOTNET_NOLOGO="1")
    if subprocess.run(cmd, env=env).returncode != 0:
        sys.exit("dotnet publish failed")
    ident = KEY_IDENTITY
    print(f"translator inputs {identity()[:16]}")
    (out / "totk_xlate.id").write_text(ident + "\n", encoding="ascii")
    print(f"translator identity {ident[:16]}")
    print(f"built {out / EXE} in {time.time() - started:.0f} s")


if __name__ == "__main__":
    main()
