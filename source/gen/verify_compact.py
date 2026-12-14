#!/usr/bin/env python3

# Verify that the repacked vendor payload still runs the stock code:
# verify_compact.py --stock-elf <stock-layout elf> --compact-elf <repacked elf> --meta <prune meta json>

import argparse
import collections
import json
import re
import shutil
import subprocess
import sys
from pathlib import Path

LABEL_RE = re.compile(r"^(?:L_|P_|fn_|target_text_|data_|rodata_)([0-9A-F]{8})$")
VENDOR_END = 0x0802E760
RODATA_SIZE = 0x4FC78
FLASH_END = 0x08087000


class VerifyError(Exception):
    pass


def die(msg):
    raise VerifyError(msg)


def run(cmd):
    proc = subprocess.run([str(c) for c in cmd], capture_output=True, text=True)
    if proc.returncode:
        die("%s failed: %s" % (cmd[0], proc.stderr.strip()))
    return proc.stdout


def sections(objdump, elf):
    out = {}
    for line in run([objdump, "-h", elf]).splitlines():
        m = re.match(
            r"\s*\d+\s+(\S+)\s+([0-9a-fA-F]+)\s+([0-9a-fA-F]+)\s+"
            r"([0-9a-fA-F]+)", line)
        if m:
            out[m.group(1)] = (int(m.group(3), 16), int(m.group(2), 16), int(m.group(4), 16))
    return out


def symbols(nm, elf):
    out = {}
    for line in run([nm, "-nS", "--defined-only", elf]).splitlines():
        parts = line.split()
        if len(parts) >= 4:
            try:
                out[parts[3]] = (int(parts[0], 16), int(parts[1], 16))
            except ValueError:
                continue
        elif len(parts) == 3:
            try:
                out[parts[2]] = (int(parts[0], 16), 0)
            except ValueError:
                continue
    return out


def labels(syms):
    return {name: addr for name, (addr, _size) in syms.items()
            if LABEL_RE.match(name)}


class AddressMap:
    def __init__(self, stock_syms, compact_syms):
        self.exact = {}
        self.ranges = []
        for name, (addr, size) in stock_syms.items():
            target = compact_syms.get(name)
            if target is None:
                continue
            self.exact[addr] = target[0]
            if size and name not in ("",) and addr >= 0x08010000:
                self.ranges.append(
                    (addr, addr + size, target[0] - addr))
        self.ranges.sort()

    def get(self, value):
        if value in self.exact:
            return self.exact[value]
        for lo, hi, delta in self.ranges:
            if lo <= value < hi:
                return value + delta
            if lo > value:
                break
        return value


def normalize(ops, mapping):
    out = []
    for token in re.split(r"(\s+|,)", ops):
        m = re.fullmatch(r"0x([0-9a-f]+)", token)
        if m:
            value = int(m.group(1), 16)
            out.append("0x%x" % (mapping.get(value) if mapping else value))
        else:
            out.append(token)
    return "".join(out)


def section_bytes(objcopy, elf, name):
    tmp = Path("/tmp") / ("verify-compact-%s-%s.bin" % (Path(elf).name, re.sub(r"\W", "_", name)))
    subprocess.run([str(objcopy), "-O", "binary", "--only-section=%s" % name, str(elf), str(tmp)], capture_output=True, check=True)
    data = tmp.read_bytes() if tmp.exists() else b""
    if tmp.exists():
        tmp.unlink()
    return data


def disassembly(objdump, elf):
    insns = {}
    for line in run([objdump, "-d", elf]).splitlines():
        m = re.match(r"\s*([0-9a-f]+):\s+[0-9a-f ]+\t(\S+)\s*(.*)$", line)
        if m:
            insns[int(m.group(1), 16)] = (
                m.group(2), m.group(3).split("//")[0].strip())
    return insns


MAP_SECTION_RE = re.compile(r"^\s+(\.[^\s]*)\s*$")
MAP_PLACED_RE = re.compile(r"^\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)\s+(\S+)\s*$")
GC_RE = re.compile(r"Removing unused section '([^']+)' in file '([^']+)'")


def map_sections(path):
    placed = collections.defaultdict(list)
    lines = Path(path).read_text().splitlines()
    for i, line in enumerate(lines[:-1]):
        m = MAP_SECTION_RE.match(line)
        if not m:
            continue
        n = MAP_PLACED_RE.match(lines[i + 1])
        if not n or int(n.group(1), 16) == 0:
            continue
        placed[(m.group(1), n.group(3).lstrip("./"))].append(
            (int(n.group(1), 16), int(n.group(2), 16)))
    return placed


def check_gc(args, meta):
    live = meta.get("strict_live_bytes")
    if live is None:
        die("the meta has no strict_live_bytes; re-run vendor_prune.py")
    removed = GC_RE.findall(Path(args.gc_log).read_text())
    if not removed:
        die("%s holds no --print-gc-sections output" % args.gc_log)
    placed = map_sections(args.stock_map)
    dropped = 0
    kinds = set()
    for name, obj in removed:
        kinds.add(name.split(".")[1] if name.count(".") > 1 else name)
        for addr, size in placed.get((name, obj.lstrip("./")), ()):
            for lo, hi in live:
                if lo < addr + size and addr < hi:
                    die("--gc-sections dropped %s (%s) at 0x%08X, inside "
                        "reachable code 0x%08X-0x%08X"
                        % (name, obj, addr, lo, hi))
            dropped += size
    if any(k not in ("text", "csky") for k in kinds):
        die("--gc-sections dropped sections that are not code: %s"
            % ", ".join(sorted(kinds)))
    return dropped


def check(args, objdump, nm):
    csec = sections(objdump, args.compact_elf)
    for needed in (".blob_text", ".blob_rodata", ".sdk_text"):
        if needed not in csec:
            die("%s has no %s section" % (args.compact_elf, needed))
    text_base, text_size = csec[".blob_text"][:2]
    ro_base, ro_size = csec[".blob_rodata"][:2]
    sdk_base = csec[".sdk_text"][0]
    if text_base != 0x08010500:
        die(".blob_text moved to 0x%08X, expected 0x08010500" % text_base)
    if ro_base != text_base + text_size:
        die(".blob_rodata at 0x%08X does not follow .blob_text end 0x%08X"
            % (ro_base, text_base + text_size))
    if ro_size != RODATA_SIZE:
        die(".blob_rodata is 0x%X bytes, expected 0x%X"
            % (ro_size, RODATA_SIZE))
    if sdk_base != ro_base + ro_size:
        die(".sdk_text at 0x%08X does not follow .blob_rodata end 0x%08X"
            % (sdk_base, ro_base + ro_size))
    meta = json.loads(Path(args.meta).read_text())
    dead = [int(x, 16) for x in meta["dead_functions"]]
    dead_sizes = []
    stock_syms = symbols(nm, args.stock_elf)
    compact_syms = symbols(nm, args.compact_elf)
    for a in dead:
        rec = stock_syms.get("fn_%08X" % a)
        dead_sizes.append((a, a + (rec[1] if rec else 0)))
    dropped_pools = set(int(x, 16) for x in meta.get("dropped_pools", []))

    def is_dropped(addr):
        if addr in dropped_pools:
            return True
        return any(lo <= addr < hi for lo, hi in dead_sizes)

    stock_labels = labels(stock_syms)
    compact_labels = labels(compact_syms)
    mapping = AddressMap(stock_syms, compact_syms)
    stock_ins = disassembly(objdump, args.stock_elf)
    compact_ins = disassembly(objdump, args.compact_elf)
    compared = 0
    uncompared = 0
    for name, addr in sorted(stock_labels.items(), key=lambda kv: kv[1]):
        if addr >= VENDOR_END:
            continue
        target = compact_labels.get(name)
        if target is None:
            if not is_dropped(addr):
                die("%s (stock 0x%08X) vanished and is not declared dropped"
                    % (name, addr))
            continue
        if not name.startswith("L_"):
            uncompared += 1
            continue
        stock_for = stock_ins.get(addr)
        compact_for = compact_ins.get(target)
        if stock_for is None or stock_for[0].startswith("."):
            uncompared += 1
            continue
        if compact_for is None:
            die("%s maps to 0x%08X, which has no instruction" % (name, target))
        if stock_for[0] != compact_for[0]:
            die("%s mnemonic differs: %s vs %s"
                % (name, stock_for[0], compact_for[0]))
        if (normalize(stock_for[1], mapping)
                != normalize(compact_for[1], None)):
            die("%s operands differ:\n  stock   %s\n  compact %s"
                % (name, stock_for[1], compact_for[1]))
        compared += 1
    extra = [n for n, a in compact_labels.items()
             if a < text_base + text_size and n not in stock_labels]
    if extra:
        die("labels in the compact vendor section with no stock source: %s" % ", ".join(sorted(extra)[:5]))
    for a in dead:
        if ("fn_%08X" % a) in compact_syms:
            die("declared-dead function fn_%08X is still present" % a)
    gc_bytes = 0
    if getattr(args, "gc_log", None) and getattr(args, "stock_map", None):
        gc_bytes = check_gc(args, meta)
    stock_vec = section_bytes(args.objcopy, args.stock_elf, ".vectors")
    compact_vec = section_bytes(args.objcopy, args.compact_elf, ".vectors")
    if len(stock_vec) != len(compact_vec):
        die("vector tables differ in size: %d vs %d" % (len(stock_vec), len(compact_vec)))
    for off in range(0, len(stock_vec), 4):
        stock_word = int.from_bytes(stock_vec[off:off + 4], "little")
        compact_word = int.from_bytes(compact_vec[off:off + 4], "little")
        if compact_word != mapping.get(stock_word):
            die("vector slot %d: stock 0x%08X -> compact 0x%08X, expected "
                "0x%08X" % (off // 4, stock_word, compact_word, mapping.get(stock_word)))
    end = csec[".data"][2] + csec[".data"][1]
    if end > FLASH_END:
        die("image ends at 0x%08X, past the flash window 0x%08X" % (end, FLASH_END))
    return {"labels": compared, "uncompared": uncompared, "dropped": len(dead),
            "dropped_pools": len(dropped_pools), "blob_text": text_size,
            "rodata": ro_base, "sdk_text": sdk_base, "image_end": end,
            "gc_bytes": gc_bytes,
            "sdk_dead": len(meta.get("unreachable_sdk", [])),
            "sdk_dead_bytes": meta.get("unreachable_sdk_bytes", 0)}


def main():
    ap = argparse.ArgumentParser(description="Verify the repacked vendor code")
    ap.add_argument("--stock-elf", required=True)
    ap.add_argument("--compact-elf", required=True)
    ap.add_argument("--meta", required=True)
    ap.add_argument("--gc-log", default=None)
    ap.add_argument("--stock-map", default=None)
    ap.add_argument("--objdump", default=None)
    ap.add_argument("--nm", default=None)
    ap.add_argument("--objcopy", default=None)
    args = ap.parse_args()
    objdump = args.objdump or shutil.which("csky-abiv2-elf-objdump")
    nm = args.nm or shutil.which("csky-abiv2-elf-nm")
    args.objcopy = args.objcopy or shutil.which("csky-abiv2-elf-objcopy")
    if not objdump or not nm or not args.objcopy:
        sys.stderr.write("verify_compact: C-SKY objdump/nm/objcopy not found\n")
        return 1
    try:
        info = check(args, objdump, nm)
    except VerifyError as exc:
        sys.stderr.write("verify_compact: %s\n" % exc)
        return 1
    print("verify  %d vendor label(s) identical modulo relocation, %d data "
          "label(s) present on both sides" % (info["labels"], info["uncompared"]))
    print("verify  %d function(s) + %d pool word(s) dropped; .blob_text 0x%X "
          "@ 0x08010500" % (info["dropped"], info["dropped_pools"], info["blob_text"]))
    if info["gc_bytes"]:
        print("verify  --gc-sections reclaimed 0x%X bytes; the reference walk "
              "found %d unreachable SDK function(s) (0x%X bytes)"
              % (info["gc_bytes"], info["sdk_dead"], info["sdk_dead_bytes"]))
    print("verify  .blob_rodata 0x%08X, .sdk_text 0x%08X, image ends 0x%08X "
          "< 0x%08X, 0x%X bytes (%.2f KiB) free"
          % (info["rodata"], info["sdk_text"], info["image_end"], FLASH_END,
             FLASH_END - info["image_end"],
             (FLASH_END - info["image_end"]) / 1024.0))
    return 0


if __name__ == "__main__":
    sys.exit(main())
