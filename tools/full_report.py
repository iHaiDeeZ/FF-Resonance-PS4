"""Report on a game_full.so built by tools/full_build.sh: segment sizes, lifted function count, relocations, and the
imports the live runtime must provide, grouped by kind. Exits non-zero when the library breaks a rule of
port/live/elf_loader.c (TLS, text relocations, initializers, relocation types it does not apply, missing tables).

usage: full_report.py game_full.so
"""
import collections
import re
import subprocess
import sys

LOADER_RELOCS = {"R_X86_64_RELATIVE", "R_X86_64_64", "R_X86_64_GLOB_DAT", "R_X86_64_JUMP_SLOT", "R_X86_64_NONE"}
RUNTIME = {"rt_svc", "rt_brk", "rt_udf", "rt_spin_gate", "rt_ticks", "rt_fpcr_rmode"}
DISPATCH = {"rt_dispatch"}
PROFILE = {"g_fnprof", "fnprof_hit"}
FP = re.compile(r"^(fma|fmaf|sqrtf?|fabsf?|floorf?|ceilf?|truncf?|roundf?|rintf?|nearbyintf?|lrintf?|llrintf?|"
                r"fminf?|fmaxf?|copysignf?|ldexpf?|frexpf?|fe[a-z]+|__.*(sf|df|tf)\d?)$")
LIBC = re.compile(r"^(mem[a-z]+|str[a-z]+|abort|__stack_chk_fail|__stack_chk_guard)$")
SIMD = re.compile(r"^(simd_|rt_simd|rt_v|vredo|fp_)")


def run(*args):
    return subprocess.run(args, check=True, capture_output=True, text=True).stdout


def group(name):
    if name in DISPATCH: return "dispatch"
    if name in RUNTIME: return "rt (svc, traps, timer, fpcr)"
    if name in PROFILE: return "profiling hook"
    if SIMD.match(name): return "simd helpers"
    if FP.match(name): return "fp helpers (libm)"
    if LIBC.match(name): return "libc"
    return "other"


def main():
    lib = sys.argv[1]
    problems = []
    headers = run("llvm-readelf-21", "-lSd", "--wide", lib)
    print(f"library: {lib}")
    loads = []
    for line in headers.splitlines():
        f = line.split()
        if f and f[0] == "LOAD":
            loads.append((int(f[2], 16), int(f[4], 16), int(f[5], 16), " ".join(f[6:-1])))
        if f and f[0] == "TLS": problems.append("PT_TLS segment (the loader has no TLS)")
    span = max(vaddr + memsz for vaddr, _, memsz, _ in loads)
    for vaddr, filesz, memsz, flags in loads:
        print(f"  LOAD vaddr {vaddr:#012x} file {filesz / 2**20:9.2f} MiB mem {memsz / 2**20:9.2f} MiB  {flags}")
    direct = (span + 0x1fffff) & ~0x1fffff
    print(f"  image span {span / 2**20:.2f} MiB, direct memory reserved by the loader {direct / 2**20:.0f} MiB")
    sections = {}
    for line in headers.splitlines():
        m = re.match(r"\s*\[\s*\d+\]\s+(\S+)\s+\S+\s+[0-9a-f]+\s+[0-9a-f]+\s+([0-9a-f]+)", line)
        if m: sections[m[1]] = int(m[2], 16)
    for name in (".text", ".rodata", ".eh_frame", ".eh_frame_hdr", ".data.rel.ro", ".data", ".bss", ".rela.dyn",
                 ".rela.plt", ".dynsym", ".dynstr", ".hash", ".got", ".got.plt", ".plt"):
        if name in sections: print(f"  {name:14} {sections[name] / 2**20:10.2f} MiB")
    text = sections.get(".text", 0) + sections.get(".plt", 0)
    data = sum(sections.get(s, 0) for s in (".data", ".data.rel.ro", ".got", ".got.plt"))
    print(f"  text {text / 2**20:.2f} MiB, rodata {sections.get('.rodata', 0) / 2**20:.2f} MiB, "
          f"data {data / 2**20:.2f} MiB, bss {sections.get('.bss', 0) / 2**20:.2f} MiB")
    if "TEXTREL" in headers: problems.append("DT_TEXTREL")
    for tag in ("INIT_ARRAY", "(INIT)", "PREINIT_ARRAY"):
        if tag in headers: problems.append(f"DT_{tag.strip('()')}: the loader runs no initializers")

    relocs = collections.Counter()
    for line in run("llvm-readelf-21", "-r", "--wide", lib).splitlines():
        f = line.split()
        if len(f) >= 3 and f[2].startswith("R_X86_64"): relocs[f[2]] += 1
    print(f"relocations: {sum(relocs.values())} " + ", ".join(f"{k} {v}" for k, v in relocs.most_common()))
    for kind in relocs:
        if kind not in LOADER_RELOCS: problems.append(f"relocation type the loader does not apply: {kind}")

    functions = {}
    for line in run("llvm-nm-21", "--defined-only", "-S", lib).splitlines():
        f = line.split()
        if len(f) == 4 and f[2] in "tT" and f[3].startswith("f_"): functions[f[3]] = int(f[1], 16)
    by_module, code = collections.Counter(), collections.Counter()
    for name, size in functions.items():
        a = int(name[2:], 16)
        m = "main" if a < 0x7009c00000 else "subsdk0" if a < 0x700a400000 else "sdk"
        by_module[m] += 1
        code[m] += size
    print(f"lifted functions: {len(functions)} (" + ", ".join(
        f"{m} {by_module[m]} / {code[m] / 2**20:.1f} MiB" for m in ("main", "subsdk0", "sdk")) + ")")

    exports, imports = [], []
    for line in run("llvm-nm-21", "-D", lib).splitlines():
        f = line.split()
        if len(f) == 2 and f[0] in "Uw": imports.append(f[1])
        elif len(f) == 3: exports.append(f[2])
    print(f"exports ({len(exports)}): {' '.join(sorted(exports))}")
    for need in ("ff_full_modules", "ff_full_abi", *(f"{m}_fn_{k}" for m in ("main", "subsdk0", "sdk")
                                                     for k in ("addrs", "ptrs", "count"))):
        if need not in exports: problems.append(f"missing export {need}")
    groups = collections.defaultdict(list)
    for name in sorted(imports): groups[group(name)].append(name)
    print(f"imports ({len(imports)}):")
    for g in sorted(groups):
        print(f"  {g}: {' '.join(groups[g])}")
    if any(n.startswith("f_") for n in imports): problems.append("lifted functions left undefined")

    # Double fma: port/live/full/full_prelude.h sends it to ff_fma/ff_fma2, defined (hidden) in the library. An
    # imported fma means a unit was built without the prelude: those calls reach libc's software fma through the PLT.
    defined = set(run("llvm-nm-21", "--defined-only", "-j", lib).split())
    have = [n for n in ("ff_fma", "ff_fma2", "fma") if n in defined]
    print(f"fma: {' '.join(have) or 'none'} in the library" + ("; fma IMPORTED" if "fma" in imports else ""))
    if "fma" in imports: problems.append("fma is imported (lifted units built without port/live/full/full_prelude.h?)")
    hooked = PROFILE & set(imports)
    print("configuration: " + ("profile (FN_ENTER hook: " + " ".join(sorted(hooked)) + ")" if hooked
                               else "release (no FN_ENTER hook)") +
          (", unwind tables" if ".eh_frame" in sections else ", no unwind tables") +
          (f", {relocs['R_X86_64_JUMP_SLOT']} PLT calls" if relocs.get("R_X86_64_JUMP_SLOT") else ", no PLT"))
    for p in problems: print("PROBLEM:", p)
    print("report:", "FAIL" if problems else "OK")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
