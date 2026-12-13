#!/usr/bin/env python3

# Remove unreachable vendor functions and repack the vendor .text section:
# vendor_prune.py --elf <stock-layout elf> --asm src_zw/zw_app.s --out <pruned asm> --meta <json>

import argparse
import bisect
import collections
import json
import re
import shutil
import subprocess
import sys
from pathlib import Path

FUNC_RE = re.compile(r"^/\* ==== FUNCTION ([0-9A-F]{8}) (\S+) ==== \*/$")
SIZE_RE = re.compile(r"^\.size fn_([0-9A-F]{8}), (\d+)$")
GAP_RE = re.compile(r"^/\* ---- data gap ([0-9A-F]{8})-([0-9A-F]{8}) \((\d+) bytes\) ---- \*/$")
POOL_RE = re.compile(r"^P_([0-9A-F]{8}):$")
WORD_RE = re.compile(r"^    \.word\s+(\S+)\s*(?:#\s*(.*))?$")
REFS_RE = re.compile(r"lrw refs\s+(.*)$")
BRANCH_MNEMONICS = set("bsr br bt bf bez bnez blz bhz blsz bhsz bnezad jmp jsr".split())


def die(msg):
    sys.stderr.write("vendor_prune: %s\n" % msg)
    sys.exit(1)


def run(cmd):
    proc = subprocess.run([str(c) for c in cmd], capture_output=True, text=True)
    if proc.returncode:
        die("%s failed: %s" % (cmd[0], proc.stderr.strip()))
    return proc.stdout


def tool_paths(args):
    prefix = args.tool_prefix

    def pick(name, explicit):
        if explicit:
            return explicit
        found = shutil.which(prefix + name)
        if not found:
            die("%s%s not found; pass --tool-prefix" % (prefix, name))
        return found
    return {"objdump": pick("objdump", args.objdump),
            "nm": pick("nm", args.nm),
            "objcopy": pick("objcopy", args.objcopy)}


def elf_sections(objdump, elf):
    out = run([objdump, "-h", elf])
    sections = {}
    for line in out.splitlines():
        m = re.match(
            r"\s*\d+\s+(\S+)\s+([0-9a-fA-F]+)\s+([0-9a-fA-F]+)\s+"
            r"([0-9a-fA-F]+)\s+([0-9a-fA-F]+)", line)
        if m:
            sections[m.group(1)] = {"size": int(m.group(2), 16), "vma": int(m.group(3), 16)}
    return sections


def section_bytes(objcopy, elf, name, cache):
    if name in cache:
        return cache[name]
    tmp = Path("/tmp") / ("vendor-prune-%s.bin" % re.sub(r"\W", "_", name))
    run([objcopy, "-O", "binary", "--only-section=%s" % name, elf, tmp])
    data = tmp.read_bytes() if tmp.exists() else b""
    if tmp.exists():
        tmp.unlink()
    cache[name] = data
    return data


def load_symbols(nm, elf):
    rows = []
    for line in run([nm, "-nS", "--defined-only", elf]).splitlines():
        parts = line.split()
        if len(parts) >= 4:
            try:
                addr, size = int(parts[0], 16), int(parts[1], 16)
            except ValueError:
                continue
            typ, name = parts[2], parts[3]
        elif len(parts) == 3:
            try:
                addr = int(parts[0], 16)
            except ValueError:
                continue
            size, typ, name = 0, parts[1], parts[2]
        else:
            continue
        if typ in "TtWw" and not name.startswith("$"):
            rows.append((addr, size, name))
    rows.sort()
    return rows


def function_ranges(rows, lo, hi):
    entries = [(a, s, n) for a, s, n in rows if lo <= a < hi]
    starts = [a for a, _, _ in entries]
    ranges = {}
    for i, (a, size, _name) in enumerate(entries):
        nxt = starts[i + 1] if i + 1 < len(starts) else hi
        end = min(a + (size or nxt - a), nxt)
        if end > a and a not in ranges:
            ranges[a] = end - a
    return ranges


def read_asm(path):
    lines = Path(path).read_text().splitlines()
    blocks = []
    i = 0
    header = []
    while i < len(lines):
        m = FUNC_RE.match(lines[i])
        if m:
            start = int(m.group(1), 16)
            j = i
            while j < len(lines) and not SIZE_RE.match(lines[j]):
                j += 1
            if j >= len(lines):
                die("function 0x%08X has no .size" % start)
            j += 1
            if j < len(lines) and lines[j].startswith(".size "):
                j += 1
            blocks.append({"kind": "func", "addr": start, "name": m.group(2), "lines": lines[i:j]})
            i = j
            continue
        m = GAP_RE.match(lines[i])
        if m:
            start = int(m.group(1), 16)
            end = int(m.group(2), 16)
            j = i + 1
            while (j < len(lines) and not FUNC_RE.match(lines[j])
                   and not GAP_RE.match(lines[j])):
                j += 1
            blocks.append({"kind": "gap", "addr": start, "end": end, "lines": lines[i:j]})
            i = j
            continue
        header.append(lines[i])
        i += 1
    return lines, header, blocks


def parse_sites(blocks):
    sites = {}
    for block in blocks:
        lines = block["lines"]
        i = 0
        while i < len(lines):
            m = POOL_RE.match(lines[i])
            if not m:
                i += 1
                continue
            addr = int(m.group(1), 16)
            symbol = None
            refs = []
            wm = WORD_RE.match(lines[i + 1]) if i + 1 < len(lines) else None
            if wm:
                symbol = wm.group(1)
                rm = REFS_RE.search(wm.group(2) or "")
                if rm:
                    refs = [int(x, 16) for x in
                            re.findall(r"0x([0-9A-Fa-f]+)", rm.group(1))]
            sites[addr] = {"symbol": symbol, "refs": refs, "block": block["addr"], "kind": block["kind"]}
            i += 2
    return sites


def analyze(args, tools, funcs):
    elf = str(args.elf)
    sections = elf_sections(tools["objdump"], elf)
    for needed in (".blob_text", ".sdk_text"):
        if needed not in sections:
            die("%s has no %s section; is it the stock-layout image?"
                % (elf, needed))
    sdk = sections[".sdk_text"]
    sdk_lo, sdk_hi = sdk["vma"], sdk["vma"] + sdk["size"]
    syms = load_symbols(tools["nm"], elf)
    sdk_ranges = function_ranges(syms, sdk_lo, sdk_hi)
    sizes = {a: funcs[a]["size"] for a in funcs}
    sizes.update(sdk_ranges)
    starts = sorted(sizes)
    ends = {a: a + sizes[a] for a in starts}
    def containing(addr):
        i = bisect.bisect_right(starts, addr) - 1
        for j in range(i, max(-1, i - 8), -1):
            s = starts[j]
            if s <= addr < ends[s]:
                return s
        return None
    adj = collections.defaultdict(set)
    for addr, mnemonic, ops in disassemble(tools["objdump"], elf):
        f = containing(addr)
        if f is None:
            continue
        if mnemonic in BRANCH_MNEMONICS:
            m = re.search(r"0x([0-9a-f]+)", ops)
            target = containing(int(m.group(1), 16)) if m else None
        elif mnemonic == "lrw":
            m = re.match(r"r\d+,\s*(0x[0-9a-f]+)", ops)
            target = containing(int(m.group(1), 16)) if m else None
        else:
            continue
        if target is not None and target != f:
            adj[f].add(target)
    roots = set()
    entry = next((a for a, _, n in syms if n in ("Reset_Handler", "_start")), None)
    if entry is not None:
        roots.add(entry)
    cache = {}
    strict_roots = set()
    for name in (".vectors", ".blob_rodata", ".sdk_rodata", ".data", ".blob_text", ".sdk_text"):
        if name not in sections:
            continue
        data = section_bytes(tools["objcopy"], elf, name, cache)
        for off in range(0, len(data) - 3, 4):
            g = containing(int.from_bytes(data[off:off + 4], "little"))
            if g is not None:
                roots.add(g)
                if name in (".vectors", ".data"):
                    strict_roots.add(g)
    def closure(seed):
        seen = set()
        stack = [r for r in seed if r in sizes]
        while stack:
            f = stack.pop()
            if f in seen:
                continue
            seen.add(f)
            stack.extend(g for g in adj.get(f, ()) if g not in seen)
        return seen
    live = closure(roots)
    strict = closure(set(list(strict_roots) + ([entry] if entry else [])))
    live_operands = set()
    cache2 = {}
    for addr, mnemonic, ops in disassemble(tools["objdump"], elf):
        f = containing(addr)
        if f is None or f not in live:
            continue
        for value in re.findall(r"0x([0-9a-f]{5,8})", ops):
            live_operands.add(int(value, 16))
    sdk_dead = sorted(((a, n) for a, _s, n in syms if sdk_lo <= a < sdk_hi and a not in live))
    def merge(funcs):
        out = []
        for a in sorted(funcs):
            lo, hi = a, a + sizes[a]
            if out and lo <= out[-1][1]:
                out[-1][1] = max(out[-1][1], hi)
            else:
                out.append([lo, hi])
        return out
    return {"live": live, "sizes": sizes, "sdk_ranges": sdk_ranges,
            "live_operands": live_operands, "starts": starts, "ends": ends,
            "sdk_dead": sdk_dead, "live_bytes": merge(live),
            "strict_live_bytes": merge(strict)}


def disassemble(objdump, elf):
    out = run([objdump, "-d", elf])
    insns = []
    for line in out.splitlines():
        m = re.match(r"\s*([0-9a-f]+):\s+[0-9a-f ]+\t(\S+)\s*(.*)$", line)
        if m:
            insns.append((int(m.group(1), 16), m.group(2),  m.group(3).split("//")[0].strip()))
    return insns


def prune(args, analysis, funcs, header, blocks, sites):
    live = set(analysis["live"])
    starts, ends = analysis["starts"], analysis["ends"]
    names = {funcs[a]["name"]: a for a in funcs}

    def target_of(symbol):
        if symbol is None:
            return None
        m = re.match(r"(?:fn_|target_text_)([0-9A-F]{8})$", symbol)
        if m:
            return int(m.group(1), 16)
        return names.get(symbol)

    def containing(addr):
        i = bisect.bisect_right(starts, addr) - 1
        for j in range(i, max(-1, i - 8), -1):
            s = starts[j]
            if s <= addr < ends[s]:
                return s
        return None

    def reads_live(refs):
        return any(containing(r) in live for r in refs)

    def site_live(addr):
        refs = sites[addr]["refs"]
        return not refs or reads_live(refs)

    def fresh_gap_live():
        return {b: any(site_live(a) for a in addrs)
                for b, addrs in sites_by_block.items() if b in gap_addrs}
    sites_by_block = collections.defaultdict(list)
    for addr, site in sites.items():
        sites_by_block[site["block"]].append(addr)
    gap_addrs = {b["addr"] for b in blocks if b["kind"] == "gap"}
    gap_live = fresh_gap_live()
    changed = True
    while changed:
        changed = False
        for addr, site in sites.items():
            if site["kind"] == "func":
                block_live = site["block"] in live
            else:
                block_live = gap_live.get(site["block"], False)
            if not block_live and not site_live(addr):
                continue
            target = target_of(site["symbol"])
            if target is not None and target in funcs and target not in live:
                live.add(target)
                changed = True
        if changed:
            gap_live = fresh_gap_live()

    out = list(header)
    dead_funcs = []
    dropped_pools = []
    for block in blocks:
        if block["kind"] == "func":
            if block["addr"] not in live:
                dead_funcs.append(block["addr"])
                continue
            needs4 = any(ln.lstrip().startswith((".word", ".short"))
                         or POOL_RE.match(ln) for ln in block["lines"])
            out.append("    .balign 4" if needs4 else "    .balign 2")
            out.extend(block["lines"])
            continue
        kept = []
        i = 0
        lines = block["lines"]
        while i < len(lines):
            m = POOL_RE.match(lines[i])
            if m:
                addr = int(m.group(1), 16)
                if site_live(addr):
                    kept.append("    .balign 4")
                    kept.append(lines[i])
                    kept.append(lines[i + 1])
                else:
                    dropped_pools.append(addr)
                i += 2
                continue
            kept.append(lines[i])
            i += 1
        has_bytes = any(ln.lstrip().startswith((".byte", ".word", ".short")) for ln in kept)
        has_live_operand = any(block["addr"] <= v < block["end"] for v in analysis["live_operands"])
        if has_bytes or has_live_operand:
            out.extend(kept)
    return out, dead_funcs, dropped_pools


def main():
    ap = argparse.ArgumentParser(description="Remove unreachable vendor functions and repack .text")
    ap.add_argument("--elf", required=True, type=Path)
    ap.add_argument("--asm", required=True, type=Path)
    ap.add_argument("--out", required=True, type=Path)
    ap.add_argument("--meta", required=True, type=Path)
    ap.add_argument("--tool-prefix", default="")
    ap.add_argument("--objdump", default=None)
    ap.add_argument("--nm", default=None)
    ap.add_argument("--objcopy", default=None)
    args = ap.parse_args()

    tools = tool_paths(args)
    _lines, header, blocks = read_asm(args.asm)
    funcs = {b["addr"]: {"name": b["name"],
                         "size": int(SIZE_RE.match(
                             next(ln for ln in b["lines"]
                                  if SIZE_RE.match(ln))).group(2))}
             for b in blocks if b["kind"] == "func"}
    sites = parse_sites(blocks)
    analysis = analyze(args, tools, funcs)
    out, dead_funcs, dropped_pools = prune(args, analysis, funcs, header, blocks, sites)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text("\n".join(out) + "\n")
    dead_bytes = sum(funcs[a]["size"] for a in dead_funcs)
    sdk_dead = analysis["sdk_dead"]
    meta = {
        "dead_functions": ["%08X" % a for a in sorted(dead_funcs)],
        "dead_function_bytes": dead_bytes,
        "dropped_pools": ["%08X" % a for a in sorted(dropped_pools)],
        "dropped_pool_words": len(dropped_pools),
        "live_functions": len(funcs) - len(dead_funcs),
        "vendor_functions": len(funcs),
        "unreachable_sdk": sorted(n for _a, n in sdk_dead),
        "unreachable_sdk_functions": len(sdk_dead),
        "unreachable_sdk_bytes": sum(
            analysis["sdk_ranges"].get(a, 0) for a, _n in sdk_dead),
        "live_bytes": analysis["live_bytes"],
        "strict_live_bytes": analysis["strict_live_bytes"],
    }
    args.meta.parent.mkdir(parents=True, exist_ok=True)
    args.meta.write_text(json.dumps(meta, indent=2, sort_keys=True) + "\n")
    print("prune    %d/%d vendor functions dead (%d B), %d pool word(s) dropped" % (len(dead_funcs), len(funcs), dead_bytes, len(dropped_pools)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
