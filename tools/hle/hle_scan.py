#!/usr/bin/env python3
"""Find guest functions that the game library runs natively ("HLE"), by the bytes of their code, and write the per-unit
headers that port/live/full/full_prelude.h turns into native calls.

usage: hle_scan.py --lift build/lifted --out build/full/hle [--exefs DIR | --images DIR] [--db tools/hle/hle_db.json]
                   [--learn NAME=KIND,...] [--no-plt] [--report FILE]

Two kinds of site come out of a scan (both work for any game lifted by recomp/gen.py, they only need its tables):

  native  A function whose masked code hash is in the signature database (tools/hle/hle_db.json) runs a native x86-64
          implementation of its kind (port/live/full/hle/hle_native.c) instead of its lift. The hash covers the
          function's instruction words from its start to the next function start, with every field that depends on
          where the module was linked masked: branch targets outside the function, ADR/ADRP immediates, literal loads,
          and the low 12 bits of ADD/LDR/STR that use a register an ADRP set. The same libc or engine routine in another
          game, or in another build of the same SDK, has the same hash at another address. A one-word thunk (`b f`) or
          a PLT stub whose target is a native site is one too, of the same kind.
  plt     A PLT stub (adrp x16; ldr x17, [x16, #o]; add x16, x16, #o; br x17) whose GOT word is known when the lift is
          built calls its target directly instead of through rt_dispatch: the generated check compares the GOT word
          with the target, and the runtime turns each site off whose target it reroutes (hooks), so a stub always ends
          where the dispatch table would send it.

Output: one header per lifted unit (<out>/<unit>.h, `unit` as in <mod>/manifest.json's chunks), written only when its
text changes, so tools/full_build.sh recompiles the units whose sites changed and nothing else; <out>/sites.json with
every site (the runtime's report and the A/B switch use the indices); <out>/report.txt.

--learn adds the functions exported under NAME to the database as KIND (only for kinds whose native implementation
the differential test, tools/hle/check_hle.sh, has checked against this game's lift of that function).
"""
import argparse
import hashlib
import json
import re
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TOTK = ROOT / 'references' / 'totk' / 'recomp'
MAX_WORDS = 4096   # larger functions are not hashed

# ---------------------------------------------------------------------------------------------------------------------
# modules


class Module:
    def __init__(self, name, base, size, image, syms, relocs_resolved=None):
        self.name, self.base, self.size, self.image = name, base, size, image
        self.syms = syms                  # [(name, info, shndx, value, size)]
        self.got = relocs_resolved or {}  # {absolute address: absolute value} for words set by relocations

    def word(self, a):
        o = a - self.base
        return struct.unpack_from('<I', self.image, o)[0]

    def u64(self, a):
        o = a - self.base
        return struct.unpack_from('<Q', self.image, o)[0]

    def contains(self, a):
        return self.base <= a < self.base + len(self.image)


def parse_syms_raw(img):
    """dynsym of a module image (MOD0 at word 1), for images without the NSO wrapper."""
    mod0 = struct.unpack_from('<I', img, 4)[0]
    dyn = mod0 + struct.unpack_from('<i', img, mod0 + 4)[0]
    tags = {}
    while True:
        tag, val = struct.unpack_from('<QQ', img, dyn)
        if tag == 0:
            break
        tags.setdefault(tag, val)
        dyn += 16
    symtab, strtab, hsh = tags.get(6), tags.get(5), tags.get(4)
    if not symtab or not strtab:
        return []
    n = struct.unpack_from('<I', img, hsh + 4)[0] if hsh else (strtab - symtab) // 24
    out = []
    for k in range(n):
        st_name, info, _other, shndx, value, size = struct.unpack_from('<IBBHQQ', img, symtab + 24 * k)
        e = img.index(b'\0', strtab + st_name)
        out.append((img[strtab + st_name:e].decode('latin1'), info, shndx, value, size))
    return out


def load_modules(lift, exefs, images):
    layout = json.loads((lift / 'layout.json').read_text())
    mods = []
    if images:
        for m in layout:
            name, base, size = m['name'], int(m['base'], 16), int(m['size'], 16)
            img = (images / name).read_bytes()
            mods.append(Module(name, base, size, img, parse_syms_raw(img)))
        # relocated images: GOT words already hold their final values
        for mod in mods:
            mod.relocated = True
        return mods
    sys.path.insert(0, str(TOTK))
    from nso import Nso  # noqa: E402  (needs lz4)
    nsos = {}
    for m in layout:
        name, base, size = m['name'], int(m['base'], 16), int(m['size'], 16)
        n = Nso(str(exefs / name))
        nsos[name] = (n, base)
        mods.append(Module(name, base, size, bytes(n.image), n.syms))
    # Resolve GLOB_DAT/JUMP_SLOT/ABS64/RELATIVE the way rtld does: a symbol is looked up in load order (the module's
    # own definition first only for RELATIVE). Only the words the scan reads (GOT slots of PLT stubs) matter.
    exports = {}
    for name, (n, base) in nsos.items():
        for s in n.syms:
            if s[0] and s[2] != 0 and s[3]:
                exports.setdefault(s[0], base + s[3])
    for mod in mods:
        n, base = nsos[mod.name]
        got = {}
        for r_off, r_type, r_sym, r_add in n.relocs:
            if r_type == 1027:   # RELATIVE
                got[base + r_off] = base + r_add
            elif r_type in (257, 1025, 1026):   # ABS64, GLOB_DAT, JUMP_SLOT
                s = n.syms[r_sym] if r_sym < len(n.syms) else None
                if not s:
                    continue
                v = exports.get(s[0])
                if v is None and s[2] != 0:
                    v = base + s[3]
                if v is not None:
                    got[base + r_off] = v + (r_add if r_type == 257 else 0)
        mod.got = got
        mod.relocated = False
    return mods


def got_value(mods, a):
    for m in mods:
        if m.contains(a):
            if getattr(m, 'relocated', False):
                return m.u64(a)
            return m.got.get(a)
    return None


def function_starts(lift, mod):
    """Sorted function starts and the unit (chunk file stem) of each, from <mod>_table.c and manifest.json."""
    man = json.loads((lift / mod / 'manifest.json').read_text())
    text = (lift / mod / man['table']).read_text()
    i = text.index(f'{mod}_fn_addrs[] = {{')
    j = text.index('};', i)
    addrs = [int(x, 16) for x in re.findall(r'0x[0-9a-fA-F]+', text[i:j])]
    units = []
    for ch in man['chunk_info']:
        units += [ch['file'][:-2]] * ch['functions']
    if len(units) != len(addrs):
        raise SystemExit(f'{mod}: manifest lists {len(units)} functions in chunks, the table {len(addrs)}')
    return addrs, units, int(man['text'][1], 16)


# ---------------------------------------------------------------------------------------------------------------------
# AArch64 decoding for the masked hash


def sx(v, bits):
    return v - (1 << bits) if v & (1 << (bits - 1)) else v


def branch_target(w, pc):
    """(target, mask) of a PC-relative branch word, or None."""
    if (w & 0x7C000000) == 0x14000000:                       # B, BL
        return pc + 4 * sx(w & 0x3FFFFFF, 26), 0xFC000000
    if (w & 0xFF000010) == 0x54000000:                       # B.cond
        return pc + 4 * sx((w >> 5) & 0x7FFFF, 19), 0xFF00001F
    if (w & 0x7E000000) == 0x34000000:                       # CBZ, CBNZ
        return pc + 4 * sx((w >> 5) & 0x7FFFF, 19), 0xFF00001F
    if (w & 0x7E000000) == 0x36000000:                       # TBZ, TBNZ
        return pc + 4 * sx((w >> 5) & 0x3FFF, 14), 0xFFF8001F
    return None


def masked_words(mod, start, end):
    """The function's words with link-dependent fields cleared (see the module docstring)."""
    out = []
    adrp_regs = set()
    for pc in range(start, end, 4):
        w = mod.word(pc)
        bt = branch_target(w, pc)
        if bt:
            t, keep = bt
            if not start <= t < end:
                w &= keep
        elif (w & 0x1F000000) == 0x10000000:                 # ADR, ADRP
            if w & 0x80000000:
                adrp_regs.add(w & 31)
            w &= 0x9F00001F
        elif (w & 0x3B000000) == 0x18000000:                 # LDR (literal)
            w &= 0xFF00001F
        elif (w & 0x7F800000) == 0x11000000 and (w >> 5) & 31 in adrp_regs:
            w &= ~(0xFFF << 10) & 0xFFFFFFFF                  # ADD (immediate) on an ADRP base
        elif (w & 0x3B000000) == 0x39000000 and (w >> 5) & 31 in adrp_regs:
            w &= ~(0xFFF << 10) & 0xFFFFFFFF                  # LDR/STR (unsigned offset) on an ADRP base
        out.append(w)
    return out


def code_hash(mod, start, end):
    words = masked_words(mod, start, end)
    return hashlib.sha256(struct.pack(f'<{len(words)}I', *words)).hexdigest()[:32], len(words)


def plt_stub(mod, a):
    """GOT slot address of a PLT stub at a, or None."""
    try:
        w0, w1, w2, w3 = (mod.word(a + 4 * k) for k in range(4))
    except struct.error:
        return None
    if (w0 & 0x9F00001F) != 0x90000010 or (w1 & 0xFFC003FF) != 0xF9400211 or w3 != 0xD61F0220:
        return None
    if (w2 & 0xFFC003FF) != 0x91000210:
        return None
    imm = sx(((w0 >> 5) & 0x7FFFF) << 2 | (w0 >> 29) & 3, 21)
    page = (a & ~0xFFF) + (imm << 12)
    off = ((w1 >> 10) & 0xFFF) * 8
    if ((w2 >> 10) & 0xFFF) != off:
        return None
    return page + off


# ---------------------------------------------------------------------------------------------------------------------


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--lift', type=Path, default=ROOT / 'build' / 'lifted')
    ap.add_argument('--exefs', type=Path, default=ROOT / 'input' / 'extracted' / '0100606026F12000' / 'exefs')
    ap.add_argument('--images', type=Path, help='relocated module images (instead of the ExeFS NSOs)')
    ap.add_argument('--db', type=Path, default=ROOT / 'tools' / 'hle' / 'hle_db.json')
    ap.add_argument('--out', type=Path, default=ROOT / 'build' / 'full' / 'hle')
    ap.add_argument('--learn', default='', help='NAME=KIND,... : add these exported functions to the database')
    ap.add_argument('--no-plt', action='store_true', help='no direct PLT calls')
    ap.add_argument('--kinds', type=Path, default=ROOT / 'port' / 'live' / 'full' / 'hle' / 'hle_kinds.h')
    args = ap.parse_args()

    kind_order = re.findall(r'^\s*X\((\w+)\)', args.kinds.read_text(), re.M)
    known_kinds = set(kind_order)
    mods = load_modules(args.lift, args.exefs, args.images)
    by_name = {m.name: m for m in mods}
    db = json.loads(args.db.read_text()) if args.db.exists() else {'version': 1, 'functions': []}
    sigs = {(e['hash'], e['words']): e for e in db['functions']}

    # every function start of every module, with its unit and end
    fns = {}      # start -> (module, end, unit)
    for m in mods:
        addrs, units, text_end = function_starts(args.lift, m.name)
        for k, a in enumerate(addrs):
            end = addrs[k + 1] if k + 1 < len(addrs) else m.base + text_end
            fns[a] = (m, end, units[k])

    # learning: exported functions by name
    learned = 0
    if args.learn:
        exports = {}
        for m in mods:
            for s in m.syms:
                if s[0] and s[2] and s[3] and (s[1] & 0xF) == 2:
                    exports.setdefault(s[0], m.base + s[3])
        for item in filter(None, args.learn.split(',')):
            name, kind = item.split('=')
            if kind not in known_kinds:
                raise SystemExit(f'--learn {item}: no native implementation of kind {kind} (hle_kinds.h)')
            a = exports.get(name)
            if a is None or a not in fns:
                raise SystemExit(f'--learn {item}: {name} is not an exported function start')
            m, end, _ = fns[a]
            h, n = code_hash(m, a, end)
            if n <= 1:
                raise SystemExit(f'--learn {item}: {name} is a thunk; learn its target instead')
            key = (h, n)
            if key not in sigs:
                e = {'kind': kind, 'hash': h, 'words': n, 'name': name,
                     'seen': f'{m.name}+{a - m.base:#x} of {args.lift.resolve().parent.parent.name}'}
                db['functions'].append(e)
                sigs[key] = e
                learned += 1
            elif sigs[key]['kind'] != kind:
                raise SystemExit(f'--learn {item}: the database has this code as {sigs[key]["kind"]}')
        if learned:
            db['functions'].sort(key=lambda e: (e['kind'], e['name']))
            args.db.write_text(json.dumps(db, indent=1) + '\n')
        print(f'hle_scan: learned {learned} signatures into {args.db}')

    # native sites by hash
    native = {}   # addr -> (kind, why)
    for a, (m, end, unit) in fns.items():
        n = (end - a) // 4
        if n < 2 or n > MAX_WORDS:
            continue
        h, n = code_hash(m, a, end)
        e = sigs.get((h, n))
        if e and e['kind'] in known_kinds:
            native[a] = (e['kind'], f'{e["name"]} (hash {h[:12]})')

    # thunks and PLT stubs
    def resolve(a, depth=0):
        """Final target of a chain of `b` thunks and PLT stubs starting at a function start a."""
        if depth > 8 or a not in fns:
            return a
        m, end, _ = fns[a]
        w = m.word(a)
        if (w & 0xFC000000) == 0x14000000:   # b
            return resolve(a + 4 * sx(w & 0x3FFFFFF, 26), depth + 1)
        g = plt_stub(m, a)
        if g is not None:
            v = got_value(mods, g)
            if v is not None and v in fns:
                return resolve(v, depth + 1)
        return a

    plt = {}      # stub addr -> (got slot, target)
    for a, (m, end, unit) in fns.items():
        w = m.word(a)
        g = plt_stub(m, a)
        if g is not None:
            v = got_value(mods, g)
            if v is None or v not in fns:
                continue
            final = resolve(v)
            if final in native and a not in native:
                native[a] = (native[final][0], f'PLT stub -> {final:#x}')
            if not args.no_plt:
                plt[a] = (g, v)
        elif (w & 0xFC000000) == 0x14000000 and a not in native:
            final = resolve(a)
            if final in native:
                native[a] = (native[final][0], f'thunk -> {final:#x}')

    # names for the report
    names = {}
    for m in mods:
        for s in m.syms:
            if s[0] and s[2] and s[3] and (s[1] & 0xF) == 2:
                names.setdefault(m.base + s[3], s[0])

    # per-unit headers
    units = {}
    for a, (kind, why) in native.items():
        units.setdefault(fns[a][2], {'native': [], 'plt': []})['native'].append((a, kind, why))
    for a, (g, v) in plt.items():
        if a in native:
            continue
        units.setdefault(fns[a][2], {'native': [], 'plt': []})['plt'].append((a, g, v))

    sites = []    # index -> record; the index is the site's enable byte (ff_hle_site_on[])
    for unit in sorted(units):
        for a, kind, why in sorted(units[unit]['native']):
            sites.append({'addr': a, 'type': 'native', 'kind': kind, 'unit': unit, 'why': why,
                          'name': names.get(a, '')})
        for a, g, v in sorted(units[unit]['plt']):
            sites.append({'addr': a, 'type': 'plt', 'got': g, 'target': v, 'unit': unit,
                          'name': names.get(v, '')})
    index = {s['addr']: i for i, s in enumerate(sites)}

    args.out.mkdir(parents=True, exist_ok=True)
    written = 0
    # One define per function of the unit, FF_HLE_AT_<address as the lifter spells it>: empty for a function that is no
    # site, FF_HLE_N / FF_HLE_P (port/live/full/full_prelude.h) for a site. FN_ENTER(a) pastes its argument onto
    # FF_HLE_AT_, so each function expands only its own line (a switch over every site of a unit would cost the
    # compiler sites x functions).
    by_unit = {}
    for a, (_, _, unit) in fns.items():
        by_unit.setdefault(unit, []).append(a)
    for unit in sorted(by_unit):
        lines = [f'// Generated by tools/hle/hle_scan.py: native and direct-PLT sites of {unit}.c '
                 '(port/live/full/full_prelude.h). Do not edit.']
        u = units.get(unit, {'native': [], 'plt': []})
        nat = {a: (kind, why) for a, kind, why in u['native']}
        pl = {a: (g, v) for a, g, v in u['plt']}
        lines += sorted({f'void f_{v:x}(Cpu *c);' for g, v in pl.values()})
        for a in sorted(by_unit[unit]):
            if a in nat:
                kind, why = nat[a]
                lines.append(f'#define FF_HLE_AT_{a:#x}ull FF_HLE_N({index[a]}, {kind}) /* {why} */')
            elif a in pl:
                g, v = pl[a]
                lines.append(f'#define FF_HLE_AT_{a:#x}ull FF_HLE_P({index[a]}, {g:#x}ull, {v:#x}ull, f_{v:x})'
                             f' /* {names.get(v, "")} */')
            else:
                lines.append(f'#define FF_HLE_AT_{a:#x}ull')
        text = '\n'.join(lines) + '\n'
        path = args.out / f'{unit}.h'
        if not path.exists() or path.read_text() != text:
            path.write_text(text)
            written += 1
    # the runtime's table (port/live/rt/hle_abi.h), compiled into the library
    kind_index = {k: i for i, k in enumerate(kind_order)}
    lifted = sorted({s['addr'] if s['type'] == 'native' else s['target'] for s in sites})
    tl = ['// Generated by tools/hle/hle_scan.py: the native and direct-PLT sites (port/live/rt/hle_abi.h). '
          'Do not edit.', '#include "cpu.h"', '#include "hle_abi.h"', '']
    tl += [f'void f_{a:x}(Cpu *c);' for a in lifted]
    tl += ['', 'const FfHleSite ff_hle_sites[] = {']
    for s in sites:
        if s['type'] == 'native':
            tl.append(f'    {{{s["addr"]:#x}ull, 0, 0, (const void *)f_{s["addr"]:x}, FF_HLE_NATIVE, '
                      f'{kind_index[s["kind"]]}}},   /* {s["kind"]} {s["name"]} */')
        else:
            tl.append(f'    {{{s["addr"]:#x}ull, {s["got"]:#x}ull, {s["target"]:#x}ull, (const void *)f_{s["target"]:x}, '
                      f'FF_HLE_PLT, 0}},   /* {s["name"]} */')
    if not sites:
        tl.append('    {0, 0, 0, 0, 0, 0},')
    tl += ['};', f'const uint32_t ff_hle_site_count = {len(sites)};',
           '// native sites start on, PLT sites off until the runtime has checked their targets (port/live/rt/hle_ctl.c)',
           'volatile uint8_t ff_hle_site_on[] = {']
    on = ['1' if s['type'] == 'native' else '0' for s in sites] or ['0']
    for k in range(0, len(on), 32):
        tl.append('    ' + ', '.join(on[k:k + 32]) + ',')
    tl.append('};')
    table_text = '\n'.join(tl) + '\n'
    tpath = args.out / 'table.c'
    if not tpath.exists() or tpath.read_text() != table_text:
        tpath.write_text(table_text)
    sj = json.dumps({'sites': [{k: (hex(v) if k in ('addr', 'got', 'target') else v) for k, v in s.items()}
                               for s in sites]}, indent=0)
    (args.out / 'sites.json').write_text(sj + '\n')
    kinds = {}
    for s in sites:
        k = s.get('kind', 'plt')
        kinds[k] = kinds.get(k, 0) + 1
    rep = [f'hle_scan: {len(fns)} functions, {len(sigs)} signatures; {len(sites)} sites: ' +
           ', '.join(f'{k} {n}' for k, n in sorted(kinds.items())),
           f'headers rewritten: {written} of {len(by_unit)}']
    for s in sites:
        if s['type'] == 'native':
            rep.append(f'  native {s["addr"]:#x} {s["kind"]:<10} {s["name"]:<40} {s["why"]}')
    (args.out / 'report.txt').write_text('\n'.join(rep) + '\n')
    print('\n'.join(rep[:2]))


if __name__ == '__main__':
    main()
