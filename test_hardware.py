#!/usr/bin/env python3
"""
Automated, read-only hardware-in-the-loop (HIL) protocol validation suite for
ZeeTweak firmware (Framed DMM 0x13, Fast Live Envelope 0x12, and regressions).

Supports both Windows WinUSB (--usb) and standard serial ports (--port COMx / /dev/ttyUSB0),
plus an offline mock firmware emulator (--self-test).
Never flashes, erases, or reboots connected hardware.
"""

import argparse
import os
import struct
import sys
import time
import types
import zlib


def _load_zeetweak():
    """Import zeetweak.py without requiring optional plotting/pyserial packages for --usb/--self-test."""
    optional_stubs = (
        "serial",
        "serial.tools",
        "serial.tools.list_ports",
        "numpy",
        "PIL",
        "PIL.Image",
        "matplotlib",
        "matplotlib.pyplot",
        "matplotlib.patches",
        "matplotlib.patheffects",
        "matplotlib.colors",
        "matplotlib.offsetbox",
    )
    for name in optional_stubs:
        try:
            __import__(name)
        except ImportError:
            mod = types.ModuleType(name)
            if name == "serial":
                class _SerialException(OSError):
                    pass
                mod.SerialException = _SerialException
            elif name == "PIL":
                mod.Image = types.ModuleType("PIL.Image")
            elif name == "matplotlib.colors":
                mod.to_rgb = lambda x: x
            elif name == "matplotlib.offsetbox":
                mod.TextArea = mod.HPacker = mod.AnnotationBbox = object
            sys.modules[name] = mod

    repo_dir = os.path.dirname(os.path.abspath(__file__))
    if repo_dir not in sys.path:
        sys.path.insert(0, repo_dir)
    import zeetweak
    return zeetweak


zt = _load_zeetweak()


class TestFailure(Exception):
    pass


def percentile(values, pct):
    if not values:
        return 0.0
    ordered = sorted(values)
    idx = min(len(ordered) - 1, max(0, int(round((pct / 100.0) * (len(ordered) - 1)))))
    return ordered[idx]


def check_true(cond, msg):
    if not cond:
        raise TestFailure(msg)


def send_raw_expect_error(link, ftype, seq, payload, expected_code, timeout=1.0):
    link.send(ftype, seq, payload)
    deadline = time.monotonic() + timeout
    while True:
        rem = deadline - time.monotonic()
        if rem <= 0:
            raise TestFailure("timed out waiting for FRAME_ERROR on req 0x%02X (seq=%d)" % (ftype, seq))
        frame = zt.wait_frame(link.ser, link.parser, rem)
        if frame.type == zt.FRAME_ERROR and frame.seq == seq:
            err = zt.scope_error(frame)
            check_true(err.code == expected_code,
                       "req 0x%02X returned status %d, expected %d" % (ftype, err.code, expected_code))
            return err
        if frame.seq == seq:
            raise TestFailure("req 0x%02X returned unexpected frame 0x%02X instead of FRAME_ERROR" % (ftype, frame.type))


def test_hello_and_caps(link, info, args):
    fresh = link.hello()
    check_true(fresh["version"] == zt.FRAME_VERSION, "bad protocol version %r" % (fresh["version"],))
    check_true(fresh["max_control"] == zt.FRAME_MAX_CONTROL, "bad max_control %r" % (fresh["max_control"],))
    check_true(fresh["max_data"] == zt.FRAME_MAX_DATA, "bad max_data %r" % (fresh["max_data"],))
    caps = fresh["caps"]
    check_true((caps & 0x0F) == 0x0F, "missing base caps in 0x%08X" % caps)
    check_true(bool(caps & zt.CAP_DMM), "CAP_DMM (0x20) not advertised in caps 0x%08X" % caps)
    check_true(bool(caps & zt.CAP_ENVELOPE), "CAP_ENVELOPE (0x10) not advertised in caps 0x%08X" % caps)
    check_true(bool(caps & zt.CAP_GEN_WAVE), "CAP_GEN_WAVE (0x40) not advertised in caps 0x%08X" % caps)
    check_true(bool(caps & zt.CAP_FLASH), "CAP_FLASH (0x80) not advertised in caps 0x%08X" % caps)
    return "baud=%s, caps=0x%02X, max_data=%d" % (zt.baud_label(link.baud), caps, fresh["max_data"])


def _validate_dmm_reading(res, require_enabled=False):
    flags = res["flags"]
    mode = res["mode_index"]
    pkt = res["packet"]
    check_true((flags & ~0x07) == 0, "unexpected DMM flags 0x%02X" % flags)
    check_true(0 <= mode <= 11, "unexpected DMM mode_index %d" % mode)
    check_true(len(pkt) == zt.DMM_FS9922_LEN, "bad FS9922 length %d" % len(pkt))
    if require_enabled:
        check_true(bool(flags & zt.DMM_FLAG_ENABLED), "expected DMM_FLAG_ENABLED (flags=0x%02X)" % flags)
    if flags & zt.DMM_FLAG_VALID:
        check_true(pkt[0] in (0x2B, 0x2D), "bad FS9922 sign byte 0x%02X" % pkt[0])
        check_true(pkt[5] == 0x20, "bad FS9922 space byte 0x%02X" % pkt[5])
        check_true(pkt[6] in (0x30, 0x31, 0x32, 0x34), "bad FS9922 point byte 0x%02X" % pkt[6])
        check_true((pkt[7] & 0xC0) == 0, "reserved SB1 bits set 0x%02X" % pkt[7])
        check_true(pkt[12:14] == b"\r\n", "bad FS9922 CRLF terminator %r" % (pkt[12:14],))
        return zt.format_fs9922_packet(pkt)
    check_true(pkt == bytes(zt.DMM_FS9922_LEN), "invalid reading did not zero packet bytes")
    return None


def test_dmm_read_burst(link, info, args):
    latencies_ms = []
    valid_count = 0
    last_text = None
    last_flags = 0
    last_mode = 0
    for _ in range(args.dmm_count):
        t0 = time.monotonic()
        res = link.dmm_read()
        dt_ms = (time.monotonic() - t0) * 1000.0
        latencies_ms.append(dt_ms)
        text = _validate_dmm_reading(res, require_enabled=args.require_dmm_enabled)
        last_flags = res["flags"]
        last_mode = res["mode_index"]
        if text is not None:
            valid_count += 1
            last_text = text
    ui = "fullscreen" if (last_flags & zt.DMM_FLAG_FULLSCREEN) else (
        "enabled" if (last_flags & zt.DMM_FLAG_ENABLED) else "off"
    )
    return "%d/%d valid, ui=%s, mode=%d, reading=%r, p50=%.2fms p95=%.2fms" % (
        valid_count, args.dmm_count, ui, last_mode, last_text,
        percentile(latencies_ms, 50), percentile(latencies_ms, 95),
    )


def _validate_envelope_consistency(env, blob, stats):
    flags = env["flags"]
    state = env["state"]
    ch2_setting = state[0x02] != 0
    roll_setting = state[0xDD] != 0
    zoom_setting = state[0x135] != 0
    check_true(bool(flags & zt.ENVELOPE_FLAG_CH2) == ch2_setting,
               "ENV_FLAG_CH2 (%d) != settings[0x02] (%d)" % (bool(flags & zt.ENVELOPE_FLAG_CH2), ch2_setting))
    check_true(bool(flags & zt.ENVELOPE_FLAG_ROLL) == roll_setting,
               "ENV_FLAG_ROLL (%d) != settings[0xDD] (%d)" % (bool(flags & zt.ENVELOPE_FLAG_ROLL), roll_setting))
    check_true(bool(flags & zt.ENVELOPE_FLAG_ZOOM) == zoom_setting,
               "ENV_FLAG_ZOOM (%d) != settings[0x135] (%d)" % (bool(flags & zt.ENVELOPE_FLAG_ZOOM), zoom_setting))
    want_len = 1772 if ch2_setting else 1172
    check_true(len(blob) == want_len, "envelope size %d, expected %d" % (len(blob), want_len))
    check_true(stats["frames"] == 2, "expected 2 DATA frames, got %d" % stats["frames"])


def test_envelope_structure(link, info, args):
    stats = {}
    blob, _ = link.envelope(stats=stats, debug=args.verbose)
    env = zt.parse_envelope(blob)
    _validate_envelope_consistency(env, blob, stats)
    ch_label = "2-CH" if (env["flags"] & zt.ENVELOPE_FLAG_CH2) else "1-CH"
    return "%s %d B (%d frames, crc_retries=%d, flags=0x%X, tick=%d)" % (
        ch_label, len(blob), stats["frames"], stats["crc_retries"], env["flags"], env["tick_ms"],
    )


def test_envelope_fps(link, info, args):
    latencies_ms = []
    total_crc_retries = 0
    total_dups = 0
    prev_tick = None
    last_len = 0

    t_start = time.monotonic()
    for _ in range(args.env_count):
        stats = {}
        t0 = time.monotonic()
        blob, _ = link.envelope(stats=stats, debug=False)
        dt_ms = (time.monotonic() - t0) * 1000.0
        env = zt.parse_envelope(blob)
        _validate_envelope_consistency(env, blob, stats)
        tick = env["tick_ms"]
        if prev_tick is not None:
            delta = (tick - prev_tick) & 0xFFFFFFFF
            check_true(delta < 0x80000000, "tick_ms went backwards: %d -> %d" % (prev_tick, tick))
        prev_tick = tick
        last_len = len(blob)
        latencies_ms.append(dt_ms)
        total_crc_retries += stats["crc_retries"]
        total_dups += stats["duplicates"]
    elapsed = max(1e-6, time.monotonic() - t_start)
    fps = args.env_count / elapsed
    return "%d frames (%d B) in %.2fs -> %.1f FPS (p50=%.1fms p95=%.1fms max=%.1fms, crc_retries=%d dups=%d)" % (
        args.env_count, last_len, elapsed, fps,
        percentile(latencies_ms, 50), percentile(latencies_ms, 95), max(latencies_ms),
        total_crc_retries, total_dups,
    )


def test_interleaved_env_and_dmm(link, info, args):
    t_start = time.monotonic()
    for i in range(args.interleave_count):
        stats = {}
        blob, _ = link.envelope(stats=stats)
        env = zt.parse_envelope(blob)
        _validate_envelope_consistency(env, blob, stats)
        dmm = link.dmm_read()
        _validate_dmm_reading(dmm, require_enabled=args.require_dmm_enabled)
    elapsed = max(1e-6, time.monotonic() - t_start)
    return "%d interleaved (0x12 + 0x13) pairs ok in %.2fs (%.1f pairs/s)" % (
        args.interleave_count, elapsed, args.interleave_count / elapsed,
    )


def test_gen_wave_query(link, info, args):
    st = link.set_gen_wave()
    check_true(st["status"] == zt.FRAME_OK, "unexpected gen_wave status %d" % st["status"])
    check_true((st["flags"] & ~0x03) == 0, "unexpected gen_wave flags 0x%02X" % st["flags"])
    check_true(0 <= st["waveform_index"] <= 8, "unexpected waveform_index %d" % st["waveform_index"])
    return "enabled=%s custom=%s pattern=%d freq=%.1f Hz" % (
        st["enabled"], st["custom"], st["waveform_index"], st["freq_hz"],
    )


def test_gen_wave_upload_cycle(link, info, args):
    initial = link.set_gen_wave()
    ramp = bytes(range(256))
    t0 = time.monotonic()
    st_up = link.set_gen_wave(ramp, enable=True)
    dt_ms = (time.monotonic() - t0) * 1000.0
    check_true(st_up["enabled"] and st_up["custom"], "expected enabled+custom after upload: %r" % (st_up,))
    st_off = link.set_gen_wave(disable=True)
    check_true((not st_off["enabled"]) and st_off["custom"], "expected disabled+custom after disable: %r" % (st_off,))
    st_rest = link.set_gen_wave(restore=True, enable=initial["enabled"], disable=(not initial["enabled"]))
    check_true(not st_rest["custom"], "expected custom cleared after restore: %r" % (st_rest,))
    check_true(st_rest["enabled"] == initial["enabled"], "failed to restore initial enable state")
    return "256 B uploaded in %.1f ms (16x16 B chunks), disable + restore ok" % dt_ms


def test_negative_errors(link, info, args):
    # 0x13 with non-zero payload -> FRAME_BAD_PARAM
    send_raw_expect_error(link, zt.FRAME_DMM_READ, link.next_seq(), b"\x00", zt.FRAME_BAD_PARAM)
    # 0x12 with non-zero payload -> FRAME_BAD_PARAM
    send_raw_expect_error(link, zt.FRAME_ENVELOPE, link.next_seq(), b"\x00", zt.FRAME_BAD_PARAM)
    # 0x12 with seq == 0 -> FRAME_BAD_PARAM
    send_raw_expect_error(link, zt.FRAME_ENVELOPE, 0, b"", zt.FRAME_BAD_PARAM)
    # 0x14 malformed payloads -> FRAME_BAD_PARAM
    send_raw_expect_error(link, zt.FRAME_SET_GEN_WAVE, link.next_seq(), b"", zt.FRAME_BAD_PARAM)
    send_raw_expect_error(link, zt.FRAME_SET_GEN_WAVE, link.next_seq(), b"\x00", zt.FRAME_BAD_PARAM)
    send_raw_expect_error(link, zt.FRAME_SET_GEN_WAVE, link.next_seq(), b"\x00\x80", zt.FRAME_BAD_PARAM)
    send_raw_expect_error(link, zt.FRAME_SET_GEN_WAVE, link.next_seq(),
                          bytes([0, zt.GEN_WAVE_FLAG_ENABLE | zt.GEN_WAVE_FLAG_DISABLE]), zt.FRAME_BAD_PARAM)
    send_raw_expect_error(link, zt.FRAME_SET_GEN_WAVE, link.next_seq(),
                          bytes([0, zt.GEN_WAVE_FLAG_COMMIT | zt.GEN_WAVE_FLAG_RESTORE]), zt.FRAME_BAD_PARAM)
    send_raw_expect_error(link, zt.FRAME_SET_GEN_WAVE, link.next_seq(),
                          bytes([0, zt.GEN_WAVE_FLAG_RESTORE, 128]), zt.FRAME_BAD_PARAM)
    send_raw_expect_error(link, zt.FRAME_SET_GEN_WAVE, link.next_seq(),
                          bytes([250, 0]) + bytes(10), zt.FRAME_BAD_PARAM)
    # Confirm link is still healthy after errors
    check_true(link.hello()["version"] == zt.FRAME_VERSION, "link unhealthy after negative tests")
    return "10 malformed requests cleanly rejected with BAD_PARAM, HELLO healthy"


def test_crosscheck_envelope_vs_dump(link, info, args):
    env_stats = {}
    env_blob, _ = link.envelope(stats=env_stats)
    env = zt.parse_envelope(env_blob)

    dump_stats = {}
    dump_blob, _ = link.fetch_retry(
        zt.FRAME_FPGA_CAPTURE, zt.FRAME_FPGA_CAPTURE_BEGIN,
        zt.FRAME_CONTAINER_FPGA_CAPTURE, timeout=5.0, stats=dump_stats,
    )
    check_true(len(dump_blob) >= zt.FPGA_CAPTURE_HEADER_LEN + zt.FPGA_CAPTURE_STATE_LEN,
               "ZWDUMP too short (%d B)" % len(dump_blob))
    check_true(dump_blob[:8] == zt.FPGA_CAPTURE_MAGIC, "bad ZWDUMP magic")
    dump_state = dump_blob[-zt.FPGA_CAPTURE_STATE_LEN:]

    # Compare key static settings bytes between ZWENV and ZWDUMP
    checked = (
        (0x02, "CH2 enabled"),
        (0x10, "timebase index"),
        (0x38, "trigger source"),
        (0x42, "CH1 V/div index"),
        (0x68, "CH1 coupling"),
        (0x80, "CH2 V/div index"),
        (0xA8, "CH2 coupling"),
    )
    for off, label in checked:
        check_true(env["state"][off] == dump_state[off],
                   "settings mismatch for %s (0x%02X): env=%d dump=%d" % (label, off, env["state"][off], dump_state[off]))
    return "ZWENV (%d B) matches ZWDUMP (%d B) across %d key settings" % (len(env_blob), len(dump_blob), len(checked))


def test_regressions(link, info, args):
    # 0x10 LCD screenshot (ZWSHOT)
    shot_stats = {}
    shot_blob, _ = link.fetch_retry(
        zt.FRAME_LCD_SCREENSHOT, zt.FRAME_LCD_SHOT_BEGIN,
        zt.FRAME_CONTAINER_LCD_SCREENSHOT, timeout=5.0, stats=shot_stats,
    )
    check_true(shot_blob[:8] == zt.LCD_SCREENSHOT_MAGIC, "bad ZWSHOT magic")
    shot_info, _fb, _pal = zt.lcd_parse_screenshot(shot_blob)
    w, h, mode = shot_info["width"], shot_info["height"], shot_info["mode"]
    check_true(w == 320 and h == 240, "unexpected LCD size %dx%d" % (w, h))

    # 0x17 Persist read (small 256-byte read from factory info @ 0x08096000)
    flsh_stats = {}
    flsh_blob, _ = link.persist(zt.PERSIST_BASE, 256, stats=flsh_stats)
    addr, payload, _meta = zt.parse_persist_container(flsh_blob)
    check_true(addr == zt.PERSIST_BASE and len(payload) == 256, "unexpected ZWFLSH slice")
    return "ZWSHOT %dx%d (%d B, mode=%d) + ZWFLSH 256 B ok" % (w, h, len(shot_blob), mode)


class MockScopeSerial:
    """In-memory mock ZeeTweak firmware implementing 0x01, 0x02, 0x10, 0x11, 0x12, 0x13, 0x17."""

    def __init__(self, ch2=True, dmm_enabled=True):
        self.baudrate = zt.SCOPE_BOOT_BAUD
        self.timeout = 1.0
        self.is_open = True
        self._rx = bytearray()
        self._parser = zt.FrameParser()
        self._ch2 = ch2
        self._dmm_enabled = dmm_enabled
        self._tick = 1000
        self._active_xid = None
        self._active_blob = b""
        self._active_begin = None
        self._active_container = None
        self._gen_wave = bytearray(256)
        self._gen_enabled = True
        self._gen_custom = False
        self._gen_pattern = 1
        self._gen_freq_tenth_hz = 10000

    @property
    def in_waiting(self):
        return len(self._rx)

    def read(self, n=1):
        out = bytes(self._rx[:n])
        del self._rx[:n]
        return out

    def flush(self):
        pass

    def reset_input_buffer(self):
        self._rx.clear()

    def close(self):
        self.is_open = False

    def _emit(self, ftype, seq, payload=b""):
        self._rx.extend(zt.frame_pack(ftype, seq, payload))

    def _emit_error(self, code, req_type, seq, detail):
        self._emit(zt.FRAME_ERROR, seq, struct.pack("<BBH", code, req_type, detail))

    def _make_state(self):
        gs = bytearray(0x154)
        gs[0x00] = 1  # run
        gs[0x02] = 1 if self._ch2 else 0
        gs[0x10] = 12  # 10 us/div
        gs[0x38] = 0
        gs[0x42] = 10  # 1 V/div
        gs[0x68] = 0
        gs[0x80] = 9
        gs[0xA8] = 1
        return bytes(gs) + bytes(200)

    def _make_envelope(self):
        self._tick += 15
        state = self._make_state()
        ch1_min = bytes([150] * 300)
        ch1_max = bytes([100] * 300)
        if self._ch2:
            payload = ch1_min + ch1_max + bytes([170] * 300) + bytes([90] * 300) + state
            flags = zt.ENVELOPE_FLAG_CH2
        else:
            payload = ch1_min + ch1_max + state
            flags = 0
        crc = zlib.crc32(payload) & 0xFFFFFFFF
        hdr = zt.ENVELOPE_MAGIC + struct.pack("<6I", 1, flags, 300, len(state), self._tick, crc)
        return hdr + payload

    def _make_dump(self):
        state = self._make_state()
        samples = 100
        ch1 = bytes([128] * samples)
        ch2 = bytes([120] * samples) if self._ch2 else b""
        raw = ch1 + ch2
        flags = zt.FPGA_CAPTURE_FLAG_FULL | (zt.FPGA_CAPTURE_FLAG_CH2 if self._ch2 else 0)
        hdr = bytearray(zt.FPGA_CAPTURE_HEADER_LEN)
        hdr[0:8] = zt.FPGA_CAPTURE_MAGIC
        struct.pack_into("<I", hdr, 8, zt.FPGA_CAPTURE_VERSION)
        struct.pack_into("<I", hdr, 12, flags)
        struct.pack_into("<I", hdr, 16, samples)
        struct.pack_into("<I", hdr, 20, samples if self._ch2 else 0)
        struct.pack_into("<I", hdr, 40, zlib.crc32(ch1) & 0xFFFFFFFF)
        struct.pack_into("<I", hdr, 44, zlib.crc32(ch2) & 0xFFFFFFFF if self._ch2 else 0)
        struct.pack_into("<I", hdr, 48, len(raw))
        struct.pack_into("<I", hdr, 64, 0x154)
        struct.pack_into("<I", hdr, 68, zlib.crc32(state[:0x154]) & 0xFFFFFFFF)
        struct.pack_into("<I", hdr, 72, 100)
        struct.pack_into("<I", hdr, 76, zlib.crc32(state[0x154:0x154 + 100]) & 0xFFFFFFFF)
        struct.pack_into("<I", hdr, 80, 100)
        struct.pack_into("<I", hdr, 84, zlib.crc32(state[0x154 + 100:]) & 0xFFFFFFFF)
        struct.pack_into("<I", hdr, 88, len(state))
        struct.pack_into("<I", hdr, 92, 0)
        struct.pack_into("<I", hdr, 96, len(raw))
        return bytes(hdr) + raw + state

    def _make_shot(self):
        pal = bytes(512)
        fb = bytes(320 * 240)
        # RLE encode all-zero 77312 bytes cleanly
        enc = bytearray()
        rem = len(pal) + len(fb)
        while rem > 0:
            run = min(255, rem)
            enc.append(run)
            enc.append(0)
            rem -= run
        hdr = bytearray(zt.LCD_SCREENSHOT_HEADER_LEN)
        hdr[0:8] = zt.LCD_SCREENSHOT_MAGIC
        struct.pack_into("<12I", hdr, 8,
                         zt.LCD_SCREENSHOT_VERSION, 320, 240, len(fb), len(pal),
                         len(pal) + len(fb), zlib.crc32(fb) & 0xFFFFFFFF,
                         zlib.crc32(pal) & 0xFFFFFFFF, 1024,
                         (64 + len(enc) + 1023) // 1024, 1, len(enc))
        return bytes(hdr) + bytes(enc)

    def _make_persist(self, addr, length):
        payload = bytes((i & 0xFF) for i in range(length))
        hdr = zt.PERSIST_MAGIC + struct.pack(
            "<6I", zt.PERSIST_VERSION, addr, length,
            zt.PERSIST_FLASH_BASE, zt.PERSIST_FLASH_SIZE,
            zlib.crc32(payload) & 0xFFFFFFFF,
        )
        return hdr + payload

    def _begin_transfer(self, begin_type, container, xid, blob):
        self._active_xid = xid
        self._active_blob = blob
        self._active_begin = begin_type
        self._active_container = container
        self._emit(begin_type, xid, struct.pack("<BHBHI", zt.FRAME_OK, xid, container, 1024, len(blob)))

    def write(self, data):
        self._parser.feed(data)
        while True:
            f = self._parser.pop()
            if f is None:
                break
            if not f.crc_ok:
                continue
            if f.type == zt.FRAME_HELLO:
                if len(f.payload) != 0:
                    self._emit_error(zt.FRAME_BAD_PARAM, f.type, f.seq, f.seq)
                else:
                    caps = 0x0F | zt.CAP_ENVELOPE | zt.CAP_DMM | zt.CAP_GEN_WAVE | zt.CAP_FLASH
                    self._emit(zt.FRAME_INFO, f.seq, struct.pack("<BHHI", 1, 64, 1024, caps))
            elif f.type == zt.FRAME_SET_BAUD:
                rate = struct.unpack_from("<I", f.payload, 0)[0]
                status = zt.FRAME_OK if rate in zt.BAUD_RATES else zt.FRAME_BAD_RATE
                self._emit(zt.FRAME_BAUD_STATUS, f.seq, bytes([status]))
            elif f.type == zt.FRAME_DMM_READ:
                if len(f.payload) != 0:
                    self._emit_error(zt.FRAME_BAD_PARAM, f.type, f.seq, f.seq)
                else:
                    flags = zt.DMM_FLAG_VALID | (zt.DMM_FLAG_ENABLED if self._dmm_enabled else 0)
                    pkt = b"+3302 1" + bytes([0x30, 0x01, 0x00, 0x80, 0x00]) + b"\r\n"
                    self._emit(zt.FRAME_DMM_DATA, f.seq, struct.pack("<BB", flags, 4) + pkt)
            elif f.type == zt.FRAME_SET_GEN_WAVE:
                if len(f.payload) < 2:
                    self._emit_error(zt.FRAME_BAD_PARAM, f.type, f.seq, f.seq)
                else:
                    off, flags = f.payload[0], f.payload[1]
                    samples = f.payload[2:]
                    bad = (
                        (flags & 0xE0) != 0
                        or (flags & (zt.GEN_WAVE_FLAG_ENABLE | zt.GEN_WAVE_FLAG_DISABLE))
                           == (zt.GEN_WAVE_FLAG_ENABLE | zt.GEN_WAVE_FLAG_DISABLE)
                        or (flags & (zt.GEN_WAVE_FLAG_COMMIT | zt.GEN_WAVE_FLAG_RESTORE))
                           == (zt.GEN_WAVE_FLAG_COMMIT | zt.GEN_WAVE_FLAG_RESTORE)
                        or ((flags & zt.GEN_WAVE_FLAG_RESTORE) != 0 and len(samples) != 0)
                        or (off + len(samples) > 256)
                    )
                    if bad:
                        self._emit_error(zt.FRAME_BAD_PARAM, f.type, f.seq, f.seq)
                    else:
                        if samples:
                            self._gen_wave[off:off + len(samples)] = samples
                        if flags & zt.GEN_WAVE_FLAG_RESTORE:
                            self._gen_custom = False
                            if flags & zt.GEN_WAVE_FLAG_ENABLE:
                                self._gen_enabled = True
                            elif flags & zt.GEN_WAVE_FLAG_DISABLE:
                                self._gen_enabled = False
                        else:
                            if flags & zt.GEN_WAVE_FLAG_COMMIT:
                                self._gen_custom = True
                            if flags & zt.GEN_WAVE_FLAG_ENABLE:
                                self._gen_enabled = True
                            elif flags & zt.GEN_WAVE_FLAG_DISABLE:
                                self._gen_enabled = False
                        st_flags = (
                            (zt.GEN_STATUS_ENABLED if self._gen_enabled else 0)
                            | (zt.GEN_STATUS_CUSTOM if self._gen_custom else 0)
                        )
                        self._emit(
                            zt.FRAME_GEN_WAVE_STATUS,
                            f.seq,
                            struct.pack("<BBBBI", zt.FRAME_OK, st_flags, self._gen_pattern, 0, self._gen_freq_tenth_hz),
                        )
            elif f.type == zt.FRAME_ENVELOPE:
                if len(f.payload) != 0 or f.seq == 0:
                    self._emit_error(zt.FRAME_BAD_PARAM, f.type, f.seq, f.seq)
                else:
                    self._begin_transfer(zt.FRAME_ENVELOPE_BEGIN, zt.FRAME_CONTAINER_ENVELOPE, f.seq, self._make_envelope())
            elif f.type == zt.FRAME_FPGA_CAPTURE:
                self._begin_transfer(zt.FRAME_FPGA_CAPTURE_BEGIN, zt.FRAME_CONTAINER_FPGA_CAPTURE, f.seq, self._make_dump())
            elif f.type == zt.FRAME_LCD_SCREENSHOT:
                self._begin_transfer(zt.FRAME_LCD_SHOT_BEGIN, zt.FRAME_CONTAINER_LCD_SCREENSHOT, f.seq, self._make_shot())
            elif f.type == zt.FRAME_PERSIST:
                addr, length = struct.unpack_from("<II", f.payload, 0)
                self._begin_transfer(zt.FRAME_PERSIST_BEGIN, zt.FRAME_CONTAINER_FLASH, f.seq, self._make_persist(addr, length))
            elif f.type == zt.FRAME_DATA_ACK and self._active_xid is not None:
                xid, nxt, status = struct.unpack_from("<HHB", f.payload, 0)
                if xid == self._active_xid and status == zt.FRAME_OK:
                    off = nxt * 1024
                    if off < len(self._active_blob):
                        self._emit(zt.FRAME_DATA, nxt, self._active_blob[off:off + 1024])
                    else:
                        self._active_xid = None
            elif f.type == zt.FRAME_ABORT:
                self._active_xid = None
                self._emit_error(zt.FRAME_ABORTED, zt.FRAME_ABORT, f.seq, 0)
        return len(data)


def run_suite(link, info, args):
    tests = [
        ("hello_and_caps", test_hello_and_caps),
        ("dmm_read_burst", test_dmm_read_burst),
        ("envelope_structure", test_envelope_structure),
        ("envelope_fps", test_envelope_fps),
        ("interleaved_env_and_dmm", test_interleaved_env_and_dmm),
        ("gen_wave_query", test_gen_wave_query),
        ("negative_errors", test_negative_errors),
    ]
    if args.self_test or args.test_gen_wave:
        tests.append(("gen_wave_upload_cycle", test_gen_wave_upload_cycle))
    if not args.skip_regressions:
        tests.extend([
            ("crosscheck_envelope_vs_dump", test_crosscheck_envelope_vs_dump),
            ("regressions_shot_and_persist", test_regressions),
        ])

    passed = 0
    failed = 0
    for name, fn in tests:
        try:
            detail = fn(link, info, args)
            print("[PASS] %-30s %s" % (name, detail))
            passed += 1
        except Exception as e:
            print("[FAIL] %-30s %s" % (name, e))
            failed += 1

    print("\nSummary: %d passed, %d failed" % (passed, failed))
    return 0 if failed == 0 else 1


def main():
    ap = argparse.ArgumentParser(description="Automated read-only hardware protocol test suite for ZeeTweak")
    src = ap.add_mutually_exclusive_group(required=True)
    src.add_argument("--usb", action="store_true", help="Connect via Windows WinUSB CH340 driver")
    src.add_argument("--port", metavar="PORT", help="Connect via serial port (COMx, /dev/ttyUSB0, etc.)")
    src.add_argument("--self-test", action="store_true", help="Run suite against in-memory mock firmware")
    ap.add_argument("--baud", type=zt.baud_arg, default=1500000, help="Target baud rate (default 1.5M)")
    ap.add_argument("--env-count", type=int, default=50, help="Consecutive 0x12 envelopes for FPS test (default 50)")
    ap.add_argument("--dmm-count", type=int, default=20, help="Consecutive 0x13 DMM polls (default 20)")
    ap.add_argument("--interleave-count", type=int, default=20, help="Alternating 0x12+0x13 iterations (default 20)")
    ap.add_argument("--require-dmm-enabled", action="store_true", help="Require DMM_FLAG_ENABLED to be set")
    ap.add_argument("--test-gen-wave", action="store_true", help="Also run active 0x14 SET_GEN_WAVE upload/restore cycle")
    ap.add_argument("--skip-regressions", action="store_true", help="Skip 0x11/0x10/0x17 regression checks")
    ap.add_argument("-v", "--verbose", action="store_true", help="Verbose transfer output")
    args = ap.parse_args()

    if args.self_test:
        print("Running offline self-test against mock ZeeTweak firmware...")
        rc = 0
        for ch2 in (True, False):
            print("\n--- Mock configuration: %s ---" % ("2-CH" if ch2 else "1-CH"))
            ser = MockScopeSerial(ch2=ch2, dmm_enabled=True)
            link = zt.ScopeLink(ser)
            info = link.hello()
            rc |= run_suite(link, info, args)
        return rc

    target = zt.WINUSB_PORT if args.usb else args.port
    print("Connecting to %s (target %s baud)..." % (target, zt.baud_label(args.baud)))
    ser = zt.open_scope_port(target, baud=zt.SCOPE_BOOT_BAUD, timeout=2.0, toggle_lines=False)
    try:
        link, active_baud, info = zt.open_link(ser, args.baud)
        print("Connected at %s baud (caps=0x%02X)\n" % (zt.baud_label(active_baud), info["caps"]))
        return run_suite(link, info, args)
    finally:
        zt.close_quietly(ser)


if __name__ == "__main__":
    sys.exit(main())
