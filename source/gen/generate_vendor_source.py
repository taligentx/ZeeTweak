#!/usr/bin/env python3

import argparse
import binascii
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GEN = ROOT / "gen"

OUTPUTS = {
    "app.s": "zw_app.s",
    "rodata.s": "zw_rodata.s",
    "rodata.bin": "zw_rodata.bin",
    "symbols.s": "zw_symbols.s",
}

HOOKS = (
    ("0x08014F32", "app_mainloop", "bsr L_08016CB4"),
    ("0x08015022", "scope_live_cursor_handler", "bsr L_080166CC"),
    ("0x080168AE", "viewer_draw_cursor_vline", "bsr L_080276FC"),
    ("0x0801693C", "viewer_draw_cursor_hline", "bsr L_080276C8"),
    ("0x08016950", "viewer_draw_cursor_hline", "bsr L_080276C8"),
    ("0x08016A6A", "viewer_draw_cursor_vline", "bsr L_080276FC"),
    ("0x08016A7C", "viewer_draw_cursor_vline", "bsr L_080276FC"),
    ("0x0801CB36", "app_screenshot_viewer", "bsr 0x0801C524"),
    ("0x0801CAC4", "app_screenshot_save", "bsr L_0801C7A8"),
    ("0x0801CD6E", "app_screenshot_delete", "bsr L_08027120"),
    ("0x08021098", "dmm_serial_flush", "bsr 0x080270A8"),
    ("0x08027DF6", "viewer_defer_measurement_labels", "bsr L_0801B8D4"),
    ("0x08027DFE", "viewer_cursor_measurements_window", "bsr L_08016848"),
)

VECTOR_ALIASES = (("0x08015678", "UART2_5_IRQHandler"),)
INCBIN_RE = re.compile(r'\.incbin "[^"]*rodata\.bin"')
STOCK_FIRMWARE_SHA256 = "8a8b0b03b5fea86038d3c6c51ce1d8adefa76cb300fd45d279572fee00adb21b"
FLS_MAGIC = 0xA0FFFF9F
FLS_HEADER_SIZE = 0x40
SECBOOT_PAYLOAD_VMA = 0x08002400
APP_PAYLOAD_VMA = 0x08010400
APP_WINDOW_END = 0x08087000
PINNED_IMAGE0_SIZE = 31580
PINNED_IMAGE0_SHA256 = "e86e4fcd7d48e5b1b6c6859824cbbe2ea4956da8b31a0054ee26abfb01fa0342"
PINNED_IMAGE1_SIZE = 450520
PINNED_IMAGE1_SHA256 = "cd27caafdd477c25ec970352541b33b762f381576a7e29639dddf18c60cb826a"
A8 = r"0[0-9A-Fa-f]{7}"
VECTOR_BASE_ADDR = "08010400"


def die(msg):
    sys.stderr.write("generate_vendor_source: %s\n" % msg)
    sys.exit(1)


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def jamcrc(data):
    return (~binascii.crc32(data)) & 0xFFFFFFFF


def parse_image(data, off):
    if off + FLS_HEADER_SIZE > len(data):
        raise ValueError("truncated header at 0x%X" % off)
    hdr = struct.unpack_from("<8I16s4I", data, off)
    if hdr[0] != FLS_MAGIC:
        raise ValueError("bad magic at 0x%X: 0x%08X" % (off, hdr[0]))
    length = hdr[3]
    body_off = off + FLS_HEADER_SIZE
    body = data[body_off:body_off + length]
    if len(body) != length:
        raise ValueError("truncated payload at 0x%X" % off)
    if jamcrc(body) != hdr[6]:
        raise ValueError("bad payload JAMCRC at 0x%X" % off)
    if jamcrc(data[off:off + 0x3C]) != hdr[12]:
        raise ValueError("bad header JAMCRC at 0x%X" % off)
    return {
        "offset": off,
        "vma": hdr[2],
        "length": length,
        "payload_jamcrc": hdr[6],
        "header_jamcrc": hdr[12],
        "body": body,
    }


def unpack(firmware_path, out_dir):
    data = Path(firmware_path).read_bytes()
    image0 = parse_image(data, 0)
    image1 = parse_image(data, FLS_HEADER_SIZE + image0["length"])

    if image0["vma"] != SECBOOT_PAYLOAD_VMA:
        raise ValueError("unexpected secboot load address 0x%08X (want 0x%08X)"
                         % (image0["vma"], SECBOOT_PAYLOAD_VMA))
    if image0["length"] != PINNED_IMAGE0_SIZE:
        raise ValueError("unexpected secboot payload size %d (want %d)"
                         % (image0["length"], PINNED_IMAGE0_SIZE))
    digest0 = hashlib.sha256(image0["body"]).hexdigest()
    if digest0 != PINNED_IMAGE0_SHA256:
        raise ValueError(
            "secboot payload SHA-256 %s does not match the stock bootloader\n"
            "  expected %s\n"
            "The bootloader must not be changed."
            % (digest0, PINNED_IMAGE0_SHA256))

    if image1["vma"] != APP_PAYLOAD_VMA:
        raise ValueError("unexpected app load address 0x%08X (want 0x%08X)"
                         % (image1["vma"], APP_PAYLOAD_VMA))
    if image1["length"] != PINNED_IMAGE1_SIZE:
        raise ValueError("unexpected app payload size %d (want %d)"
                         % (image1["length"], PINNED_IMAGE1_SIZE))
    if image1["vma"] + image1["length"] > APP_WINDOW_END:
        raise ValueError("app payload crosses into the saved FPGA waveform region")
    end = image1["offset"] + FLS_HEADER_SIZE + image1["length"]
    if end != len(data):
        raise ValueError("%d trailing bytes after app payload" % (len(data) - end))

    digest1 = hashlib.sha256(image1["body"]).hexdigest()
    if digest1 != PINNED_IMAGE1_SHA256:
        raise ValueError(
            "app payload SHA-256 %s does not match the pinned build\n"
            "  expected %s\n"
            "The generator metadata describes DSO3D12 v3.0.7 III only."
            % (digest1, PINNED_IMAGE1_SHA256))

    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / "image0.img").write_bytes(image0["body"])
    (out_dir / "image1.img").write_bytes(image1["body"])

    meta = {
        "firmware_sha256": hashlib.sha256(data).hexdigest(),
        "firmware_size": len(data),
        "image0": {
            "file": "image0.img",
            "vma": "0x%08X" % image0["vma"],
            "size": image0["length"],
            "jamcrc": "0x%08X" % image0["payload_jamcrc"],
            "sha256": digest0,
        },
        "image1": {
            "file": "image1.img",
            "vma": "0x%08X" % image1["vma"],
            "size": image1["length"],
            "jamcrc": "0x%08X" % image1["payload_jamcrc"],
            "sha256": digest1,
        },
    }
    (out_dir / "firmware_meta.json").write_text(
        json.dumps(meta, indent=2, sort_keys=True) + "\n")
    return meta


def input_files():
    files = sorted(GEN.glob("*.py")) + sorted(GEN.glob("*.csv"))
    files += sorted((GEN / "config").glob("*"))
    return [p for p in files if p.is_file()]


def signature(firmware):
    inputs = {"firmware": sha256_file(firmware)}
    for p in input_files():
        inputs[p.relative_to(ROOT).as_posix()] = sha256_file(p)
    blob = json.dumps(inputs, sort_keys=True).encode()
    return hashlib.sha256(blob).hexdigest(), inputs


def find_firmware(arg):
    if arg:
        p = Path(arg).expanduser().resolve()
        if not p.is_file():
            die("firmware not found: %s" % p)
        return p
    candidates = sorted(p for p in (ROOT / "firmware").glob("*.fls")
                        if not p.name.startswith("._"))
    stock = [p for p in candidates if sha256_file(p) == STOCK_FIRMWARE_SHA256]
    if len(stock) == 1:
        return stock[0]
    if len(stock) > 1:
        die("multiple stock .fls files in firmware/: %s\n"
            "select one with FIRMWARE=<path>"
            % ", ".join(p.name for p in stock))
    if candidates:
        die("no stock image in firmware/: %s\n"
            "expected container SHA-256 %s\n"
            "build output lands here too; pass FIRMWARE=<path> to override"
            % (", ".join(p.name for p in candidates), STOCK_FIRMWARE_SHA256))
    die("no firmware image found: place dso3d12_v3.0.7_III.fls in %s "
        "or pass FIRMWARE=<path>" % (ROOT / "firmware"))


def find_objdump(arg):
    if arg:
        if os.path.isfile(arg) or shutil.which(arg):
            return arg
        die("objdump not found: %s\n"
            "set CONFIG_W800_TOOLCHAIN_PATH or put the C-SKY toolchain on PATH"
            % arg)
    found = shutil.which("csky-abiv2-elf-objdump")
    if found:
        return found
    die("csky objdump not found; set CONFIG_W800_TOOLCHAIN_PATH or put the "
        "C-SKY toolchain on PATH")


def run(cmd, what):
    print("GEN      %s" % what)
    result = subprocess.run([str(x) for x in cmd])
    if result.returncode:
        die("%s failed with exit code %d" % (what, result.returncode))


def write_atomic(path, data):
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_bytes(data)
    os.replace(tmp, path)


def remap_vector_base(text):
    n = 0

    def sub(m):
        nonlocal n
        n += 1
        return "__Vectors"
    pat = r"\b(?:target_text|L)_(%s)\b" % VECTOR_BASE_ADDR
    return re.sub(pat, sub, text), n


def load_drop(path):
    drop = {}
    for line in Path(path).read_text().splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        addr, name = line.split()
        drop[addr.upper()] = name
    return drop


def split_app_sections(text):
    m = re.search(r"^[ \t]*\.section[ \t]+\.text\b.*$", text, re.M)
    if not m:
        raise ValueError("no .section .text found in app.s")
    return text[:m.start()], text[m.start():]


def strip_vector_table_and_keep_sets(pre):
    keep = []
    for ln in pre.splitlines(keepends=True):
        s = ln.strip()
        if s.startswith(".set L_"):
            keep.append(ln)
        elif re.match(r"\.section\b", s) and ".vectors" in s:
            keep.append(ln)
        elif s.startswith("/*") or s.startswith("*") or s == "":
            keep.append(ln)
    return "".join(keep)


def transform_app_body(body, drop, counts):
    def retarget_word(m):
        addr = m.group(1).upper()
        if addr in drop:
            counts["word"] += 1
            return ".word %s" % drop[addr]
        return m.group(0)

    def retarget_branch(m):
        prefix, addr = m.group(1), m.group(3).upper()
        if addr in drop:
            counts["branch"] += 1
            return "%s %s" % (prefix, drop[addr])
        return m.group(0)

    body = re.sub(r"\.word[ \t]+target_text_(%s)" % A8, retarget_word, body)
    body = re.sub(r"\b(bsr|jbr|jmp|jsr)[ \t]+(L|fn|target_text)_(%s)" % A8, retarget_branch, body)
    lines = body.splitlines(keepends=True)
    out = []
    cur_drop_name = None
    for ln in lines:
        fh = re.match(r"/\* ==== FUNCTION (%s) (\S+) ==== \*/" % A8, ln)
        if fh:
            addr = fh.group(1).upper()
            name = fh.group(2)
            cur_drop_name = name if addr in drop else None
            out.append(ln)
            continue
        if re.match(r"/\* ---- (BLOCK|data gap)", ln) or re.match(r"[ \t]*\.section\b", ln.strip()):
            cur_drop_name = None
        if cur_drop_name is not None:
            s = ln.strip()
            if s == ".globl %s" % cur_drop_name:
                counts["name"] += 1
                continue
            if s == "%s:" % cur_drop_name:
                continue
            if (s.startswith(".type %s," % cur_drop_name) or s.startswith(".size %s," % cur_drop_name)):
                continue
        out.append(ln)
    return "".join(out)


def transform_rodata(text, drop, counts):
    def retarget_word(m):
        addr = m.group(1).upper()
        if addr in drop:
            counts["rodata_word"] += 1
            return ".word %s" % drop[addr]
        return m.group(0)

    return re.sub(r"\.word[ \t]+target_text_(%s)" % A8, retarget_word, text)


def transform_symbols(text, drop, drop_names, counts):
    names = {v for v in drop.values()} | set(drop_names)
    out = []
    for ln in text.splitlines(keepends=True):
        s = ln.strip()
        g = re.match(r"\.globl (\S+)$", s)
        st = re.match(r"\.set (\S+), .*", s)
        if g and g.group(1) in names:
            counts["symbols_dropped"] += 1
            continue
        if st and st.group(1) in names:
            continue
        out.append(ln)
    return "".join(out)


def load_names(path):
    names = set()
    if not path:
        return names
    for line in Path(path).read_text().splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        names.add(line.split()[0])
    return names


def externalize(in_dir, out_dir, drop_set, drop_names_path, report=None):
    in_dir, out_dir = Path(in_dir), Path(out_dir)
    drop = load_drop(drop_set)
    drop_names = load_names(drop_names_path)
    counts = {"branch": 0, "word": 0, "rodata_word": 0, "name": 0, "symbols_dropped": 0}
    out_dir.mkdir(parents=True, exist_ok=True)
    app = (in_dir / "app.s").read_text()
    pre, body = split_app_sections(app)
    pre_kept = strip_vector_table_and_keep_sets(pre)
    body_t = transform_app_body(body, drop, counts)
    body_t, nvec = remap_vector_base(body_t)
    counts["vector_base_remap"] = nvec
    (out_dir / "app.s").write_text(pre_kept + body_t)
    rodata_t = transform_rodata((in_dir / "rodata.s").read_text(), drop, counts)
    rodata_t, nvec_r = remap_vector_base(rodata_t)
    counts["vector_base_remap"] += nvec_r
    (out_dir / "rodata.s").write_text(rodata_t)
    rodata_bin = in_dir / "rodata.bin"
    if rodata_bin.exists():
        shutil.copy2(rodata_bin, out_dir / "rodata.bin")
    (out_dir / "symbols.s").write_text(transform_symbols((in_dir / "symbols.s").read_text(), drop, drop_names, counts))
    summary = ("dropped=%d branch_retargeted=%d word_retargeted=%d "
               "rodata_word_retargeted=%d stripped_names=%d "
               "symbols_dropped=%d" %
               (len(drop), counts["branch"], counts["word"],
                counts["rodata_word"], counts["name"],
                counts["symbols_dropped"]))
    print(summary)
    if report:
        Path(report).write_text(summary + "\n")
    return counts


def render_app(text):
    for site, symbol, source_line in HOOKS:
        comment = "bsr %s    # %s  hook: replaces %s" % (symbol, site[2:], source_line)
        pattern = re.compile(r"^([ \t]*)bsr[ \t]+%s[ \t]*#[ \t]*%s[^\n]*$" % (re.escape(symbol), site[2:]), re.M)
        hits = pattern.findall(text)
        if len(hits) != 1:
            die("expected exactly one redirected bsr at %s, found %d" % (site, len(hits)))
        text = pattern.sub(
            lambda m, c=comment: "%s%s" % (m.group(1), c), text)
    return text


def render_rodata(text):
    text, count = INCBIN_RE.subn('.incbin "zw_rodata.bin"', text)
    if count == 0:
        die("no rodata .incbin found in generated rodata.s")
    if text.count(".incbin") != count:
        die("unexpected .incbin directive in generated rodata.s")
    return text


def install(sdk_dir, out_dir):
    out_dir.mkdir(parents=True, exist_ok=True)
    app = render_app((sdk_dir / "app.s").read_text())
    rodata = render_rodata((sdk_dir / "rodata.s").read_text())
    write_atomic(out_dir / "zw_app.s", app.encode())
    write_atomic(out_dir / "zw_rodata.s", rodata.encode())
    write_atomic(out_dir / "zw_rodata.bin", (sdk_dir / "rodata.bin").read_bytes())
    write_atomic(out_dir / "zw_symbols.s", (sdk_dir / "symbols.s").read_bytes())


def outputs_current(stamp, sig, out_dir):
    if not stamp or stamp.get("signature") != sig:
        return False
    recorded = stamp.get("outputs", {})
    for dst in OUTPUTS.values():
        path = out_dir / dst
        if not path.is_file() or recorded.get(dst) != sha256_file(path):
            return False
    return True


def main():
    ap = argparse.ArgumentParser(description="Generate the vendor sources from a DSO3D12 .fls")
    ap.add_argument("--firmware", default=None, help="DSO3D12 v3.0.7-III .fls (default: firmware/*.fls)")
    ap.add_argument("--out-dir", default=str(ROOT / "src_zw"), help="destination for the generated vendor files")
    ap.add_argument("--work-dir", default=str(ROOT / "firmware" / "build" / "generated"), help="scratch directory")
    ap.add_argument("--objdump", default=None, help="csky-abiv2-elf-objdump path")
    ap.add_argument("--force", action="store_true", help="regenerate even when the stamp is current")
    args = ap.parse_args()

    firmware = find_firmware(args.firmware)
    out_dir = Path(args.out_dir).resolve()
    work_dir = Path(args.work_dir).resolve()
    objdump = find_objdump(args.objdump)
    sig, inputs = signature(firmware)
    stamp_path = work_dir / "stamp.json"
    stamp = None
    if stamp_path.is_file():
        try:
            stamp = json.loads(stamp_path.read_text())
        except ValueError:
            stamp = None
    if not args.force and outputs_current(stamp, sig, out_dir):
        print("source   : up to date (%s)" % out_dir)
        return 0
    image_dir = work_dir / "image"
    base_dir = work_dir / "base"
    sdk_dir = work_dir / "sdk"
    for d in (image_dir, base_dir, sdk_dir):
        if d.exists():
            shutil.rmtree(d)
    work_dir.mkdir(parents=True, exist_ok=True)
    print("GEN      unpack")
    try:
        meta = unpack(firmware, image_dir)
    except (OSError, ValueError) as exc:
        die("unpack: %s" % exc)
    print("firmware   : %s (%d bytes, sha256 %s...)" % (firmware, meta["firmware_size"], meta["firmware_sha256"][:16]))
    for name in ("image0", "image1"):
        im = meta[name]
        print("%-10s : %s, %d bytes at %s, sha256 %s" % (name, im["file"], im["size"], im["vma"], im["sha256"]))
    gen_cmd = [sys.executable, GEN / "gen_app.py",
               "--image", image_dir / "image1.img",
               "--inventory", GEN / "inventory.csv",
               "--symbols", GEN / "named_data_symbols.csv",
               "--objdump", objdump,
               "--out", base_dir,
               "--cache", work_dir / "disasm_cache.json",
               "--raw-list", GEN / "config" / "raw_functions.txt",
               "--raw-insns", GEN / "config" / "raw_instructions.txt",
               "--text-data", GEN / "config" / "ghidra_text_data.txt",
               "--packed-rodata", GEN / "config" / "ghidra_rodata_packed.txt",
               "--map-meta", GEN / "config" / "ghidra_map_meta.json",
               "--sdk-owned-names", GEN / "config" / "drop_names.txt",
               "--convert-raw-branches", "--block-order", "stock"]
    for site, symbol, _ in HOOKS:
        gen_cmd += ["--redirect-call", "%s=%s" % (site, symbol)]
    for addr, symbol in VECTOR_ALIASES:
        gen_cmd += ["--publish-alias", "%s=%s" % (addr, symbol)]
    run(gen_cmd, "vendor assembly")
    print("GEN      SDK externalization")
    try:
        externalize(base_dir, sdk_dir,
                    GEN / "config" / "drop_set.txt",
                    GEN / "config" / "drop_names.txt",
                    work_dir / "externalize_report.txt")
    except (OSError, ValueError) as exc:
        die("SDK externalization: %s" % exc)
    install(sdk_dir, out_dir)
    outputs = {dst: sha256_file(out_dir / dst) for dst in OUTPUTS.values()}
    stamp = {
        "signature": sig,
        "inputs": inputs,
        "firmware": {"path": str(firmware), "sha256": inputs["firmware"]},
        "outputs": outputs,
    }
    write_atomic(stamp_path, (json.dumps(stamp, indent=2, sort_keys=True) + "\n").encode())
    for dst in OUTPUTS.values():
        print("SOURCE   %s (%d bytes)" % (out_dir / dst, (out_dir / dst).stat().st_size))
    print("source   : generated from %s" % firmware)
    return 0


if __name__ == "__main__":
    sys.exit(main())
