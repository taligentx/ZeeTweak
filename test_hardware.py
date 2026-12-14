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
        "matplotlib.path",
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
            elif name == "matplotlib.path":
                mod.Path = object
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
    check_true(bool(caps & zt.CAP_CONTROL), "CAP_CONTROL (0x100) not advertised in caps 0x%08X" % caps)
    check_true(bool(caps & zt.CAP_WINDOW), "CAP_WINDOW (0x200) not advertised in caps 0x%08X" % caps)
    return "baud=%s, caps=0x%03X, max_data=%d" % (zt.baud_label(link.baud), caps, fresh["max_data"])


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


def test_scope_ctrl_query(link, info, args):
    st = link.scope_query()
    check_true(st["status"] == zt.FRAME_OK, "unexpected scope_ctrl status %d" % st["status"])
    check_true(2 <= st["timebase_index"] <= 30, "unexpected timebase_index %d" % st["timebase_index"])
    check_true(4 <= st["ch1_vdiv_index"] <= 13, "unexpected ch1_vdiv_index %d" % st["ch1_vdiv_index"])
    # Empty payload also acts as QUERY
    st_empty = link.scope_ctrl(b"")
    check_true(st_empty["timebase_index"] == st["timebase_index"], "empty QUERY mismatched timebase")
    return "sys=%d run=%d ch2=%s tb=%s ch1=%d trig=%dpx sg=%s %.1fHz" % (
        st["system_state"], st["run_state"], st["ch2_enabled"],
        zt.TIMEBASE_LABELS.get(st["timebase_index"], "?"),
        st["ch1_vdiv_index"], st["trig_level_px"],
        "ON" if st["siggen_enabled"] else "OFF", st["siggen_freq_hz"],
    )


def test_scope_ctrl_cycle(link, info, args):
    initial = link.scope_query()
    try:
        # Timebase direct set + clamp check (idx=0 clamps to 3 in 2-CH or 2 in 1-CH)
        min_tb = 3 if initial["ch2_enabled"] else 2
        st = link.scope_set_timebase(0)
        check_true(st["timebase_index"] == min_tb, "expected timebase clamp %d, got %d" % (min_tb, st["timebase_index"]))
        st = link.scope_set_timebase(18)
        check_true(st["timebase_index"] == 18, "expected timebase 18, got %d" % st["timebase_index"])

        # CH1 V/div, coupling, probe, 20MHz BW, vert offset
        st = link.scope_set_vdiv(0, 9)
        check_true(st["ch1_vdiv_index"] == 9, "expected ch1_vdiv=9, got %d" % st["ch1_vdiv_index"])
        st = link.scope_set_channel(0, coupling=1, probe=1, bw20m=True)
        check_true(st["ch1_coupling"] == 1 and st["ch1_probe"] == 1 and st["ch1_bw20m"],
                   "channel update mismatch: %r" % (st,))
        st = link.scope_set_vert_offset(0, 25)
        check_true(st["ch1_vert_offset_px"] == 25, "expected ch1_vert_offset=25, got %d" % st["ch1_vert_offset_px"])

        # Trigger config & level (pixels + uV + 50% reset)
        st = link.scope_set_trigger(mode=1, edge=1, level_manual=True)
        check_true(st["trig_mode"] == 1 and st["trig_edge"] == 1 and st["trig_manual"],
                   "trigger config mismatch: %r" % (st,))
        st = link.scope_set_trig_level(50, mode=zt.SCOPE_TRIG_LVL_PIXELS)
        check_true(st["trig_manual"] and st["trig_level_px"] == 50,
                   "expected trig_level_px=50, got %r" % (st,))
        st = link.scope_action(zt.SCOPE_ACT_TRIG_50PCT)
        check_true(not st["trig_manual"], "expected Auto trigger after 50%% action")

        # Run / Stop / Run
        st = link.scope_set_run_state(0)
        check_true(st["run_state"] == 0, "expected run_state=0 (Stop)")
        # V/div change while stopped must return BUSY
        send_raw_expect_error(link, zt.FRAME_SCOPE_CTRL, link.next_seq(),
                              struct.pack("<BBB", zt.SCOPE_OP_SET_VDIV, 0, 10), zt.FRAME_BUSY)
        st = link.scope_set_run_state(1)
        check_true(st["run_state"] == 1, "expected run_state=1 (Run)")

        # SigGen params (pattern + duty + freq clamping)
        st = link.scope_set_siggen(enable=True, pattern=1, duty_permille=250, freq_tenth_hz=30000000)
        check_true(st["siggen_enabled"] and st["siggen_pattern"] == 1 and st["siggen_duty_permille"] == 250,
                   "siggen update mismatch: %r" % (st,))
        check_true(abs(st["siggen_freq_hz"] - 2000000.0) < 0.2,
                   "expected square freq clamp to 2 MHz, got %.1f Hz" % st["siggen_freq_hz"])
    finally:
        # Restore initial scope & siggen state cleanly
        if initial["run_state"] != 1:
            link.scope_set_run_state(1)
        link.scope_set_timebase(initial["timebase_index"])
        link.scope_set_vdiv(0, initial["ch1_vdiv_index"])
        link.scope_set_channel(0, coupling=initial["ch1_coupling"], probe=initial["ch1_probe"], bw20m=initial["ch1_bw20m"])
        link.scope_set_vert_offset(0, initial["ch1_vert_offset_px"])
        link.scope_set_trigger(source=initial["trig_source"], mode=initial["trig_mode"],
                               edge=initial["trig_edge"], level_manual=initial["trig_manual"])
        if initial["trig_manual"]:
            link.scope_set_trig_level(initial["trig_level_px"], mode=zt.SCOPE_TRIG_LVL_PIXELS)
        link.scope_set_siggen(enable=initial["siggen_enabled"], pattern=initial["siggen_pattern"],
                              duty_permille=initial["siggen_duty_permille"],
                              freq_tenth_hz=int(round(initial["siggen_freq_hz"] * 10)))
        if initial["run_state"] != 1:
            link.scope_set_run_state(initial["run_state"])
    return "timebase/vdiv/channel/offset/trigger/run-stop/siggen + restore ok"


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
    # 0x15 malformed payloads -> FRAME_BAD_PARAM
    send_raw_expect_error(link, zt.FRAME_SCOPE_CTRL, link.next_seq(), b"\xFF", zt.FRAME_BAD_PARAM)
    send_raw_expect_error(link, zt.FRAME_SCOPE_CTRL, link.next_seq(), b"\x00\x00", zt.FRAME_BAD_PARAM)
    send_raw_expect_error(link, zt.FRAME_SCOPE_CTRL, link.next_seq(), b"\x01", zt.FRAME_BAD_PARAM)
    send_raw_expect_error(link, zt.FRAME_SCOPE_CTRL, link.next_seq(), b"\x02\x00\x03", zt.FRAME_BAD_PARAM)
    send_raw_expect_error(link, zt.FRAME_SCOPE_CTRL, link.next_seq(), b"\x03\x00\x01\x00", zt.FRAME_BAD_PARAM)
    send_raw_expect_error(link, zt.FRAME_SCOPE_CTRL, link.next_seq(), b"\x05\x80\x00\x00\x00\x00", zt.FRAME_BAD_PARAM)
    send_raw_expect_error(link, zt.FRAME_SCOPE_CTRL, link.next_seq(), b"\x09\x04\x00\x00\x05\x00\x00\x00\x00\x00", zt.FRAME_BAD_PARAM)
    # Confirm link is still healthy after errors
    check_true(link.hello()["version"] == zt.FRAME_VERSION, "link unhealthy after negative tests")
    return "17 malformed requests cleanly rejected with BAD_PARAM, HELLO healthy"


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
        self._active_window = 1
        self._active_base = 0
        self._active_next = 0
        self._active_total_frames = 0
        self._corrupt_once_seq = None
        self._gen_wave = bytearray(256)
        self._gen_enabled = True
        self._gen_custom = False
        self._gen_pattern = 1
        self._gen_duty_pm = 500
        self._gen_freq_tenth_hz = 10000
        self._sys_state = 1
        self._run_state = 1
        self._tb_idx = 12
        self._ch1_vdiv = 10
        self._ch1_coupling = 0
        self._ch1_probe = 0
        self._ch1_bw20m = 0
        self._ch1_voff = 0
        self._ch2_vdiv = 9
        self._ch2_coupling = 1
        self._ch2_probe = 0
        self._ch2_bw20m = 0
        self._ch2_voff = 0
        self._trig_src = 0
        self._trig_mode = 0
        self._trig_edge = 0
        self._trig_manual = 0
        self._trig_px = 0
        self._trig_off_uv = 0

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
        gs[0x00] = self._run_state
        gs[0x01] = self._sys_state
        gs[0x02] = 1 if self._ch2 else 0
        gs[0x10] = self._tb_idx
        gs[0x38] = self._trig_src
        gs[0x39] = self._trig_mode
        gs[0x3A] = self._trig_edge
        gs[0x3B] = self._trig_manual
        gs[0x42] = self._ch1_vdiv
        gs[0x68] = self._ch1_coupling
        gs[0x69] = self._ch1_probe
        gs[0x80] = self._ch2_vdiv
        gs[0xA8] = self._ch2_coupling
        gs[0xA9] = self._ch2_probe
        gs[0xEA] = 1 if self._gen_enabled else 0
        struct.pack_into("<I", gs, 0xEC, self._gen_duty_pm)
        struct.pack_into("<I", gs, 0xF0, self._gen_freq_tenth_hz)
        gs[0xF8] = self._gen_pattern
        gs[0x144] = self._ch1_bw20m
        gs[0x145] = self._ch2_bw20m
        return bytes(gs) + bytes(200)

    def _pack_scope_state(self):
        flags = (
            (zt.SCOPE_ST_FLAG_CH2 if self._ch2 else 0)
            | (zt.SCOPE_ST_FLAG_TRIG_MANUAL if self._trig_manual else 0)
            | (zt.SCOPE_ST_FLAG_CH1_BW20M if self._ch1_bw20m else 0)
            | (zt.SCOPE_ST_FLAG_CH2_BW20M if self._ch2_bw20m else 0)
            | (zt.SCOPE_ST_FLAG_SIGGEN_EN if self._gen_enabled else 0)
        )
        trig_flags = (
            (zt.SCOPE_ST_TRIG_SRC_CH2 if (self._trig_src and self._ch2) else 0)
            | (zt.SCOPE_ST_TRIG_MODE_NORM if self._trig_mode else 0)
            | (zt.SCOPE_ST_TRIG_EDGE_FALL if self._trig_edge else 0)
            | (zt.SCOPE_ST_SIGGEN_CUSTOM if self._gen_custom else 0)
        )
        ch1_mode = (self._ch1_coupling & 1) | ((self._ch1_probe & 3) << 1)
        ch2_mode = (self._ch2_coupling & 1) | ((self._ch2_probe & 3) << 1)
        trig_adc = max(28, min(227, self._trig_px + 128))
        return struct.pack(
            "<12B3hHIiI",
            zt.FRAME_OK, self._sys_state, self._run_state, flags, self._tb_idx,
            self._ch1_vdiv, ch1_mode, self._ch2_vdiv, ch2_mode,
            trig_flags, trig_adc, self._gen_pattern,
            self._ch1_voff, self._ch2_voff, self._trig_px, self._gen_duty_pm,
            self._gen_freq_tenth_hz, self._trig_off_uv, 0,
        )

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
        self._active_window = 1
        self._active_base = 0
        self._active_next = 0
        self._active_total_frames = 1 if len(blob) == 0 else (len(blob) + 1023) // 1024
        self._emit(begin_type, xid, struct.pack("<BHBHI", zt.FRAME_OK, xid, container, 1024, len(blob)))

    def _emit_data_frame(self, seq):
        off = seq * 1024
        chunk = self._active_blob[off:off + 1024]
        raw = bytearray(zt.frame_pack(zt.FRAME_DATA, seq, chunk))
        if self._corrupt_once_seq == seq:
            self._corrupt_once_seq = None
            raw[-1] ^= 0xFF
        self._rx.extend(raw)

    def _pump_window(self):
        while (self._active_next - self._active_base) < self._active_window and self._active_next < self._active_total_frames:
            self._emit_data_frame(self._active_next)
            self._active_next += 1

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
                    caps = 0x0F | zt.CAP_ENVELOPE | zt.CAP_DMM | zt.CAP_GEN_WAVE | zt.CAP_FLASH | zt.CAP_CONTROL | zt.CAP_WINDOW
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
            elif f.type == zt.FRAME_SCOPE_CTRL:
                rc = self._handle_scope_ctrl(f.payload)
                if rc != zt.FRAME_OK:
                    self._emit_error(rc, f.type, f.seq, f.seq)
                else:
                    self._emit(zt.FRAME_SCOPE_STATE, f.seq, self._pack_scope_state())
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
                if len(f.payload) not in (5, 6):
                    self._emit_error(zt.FRAME_BAD_PARAM, f.type, f.seq, f.seq)
                    continue
                xid, nxt, status = struct.unpack_from("<HHB", f.payload, 0)
                if xid != self._active_xid:
                    continue
                if self._active_next == 0 and nxt == 0 and status == zt.FRAME_OK:
                    w = f.payload[5] if len(f.payload) == 6 else 1
                    self._active_window = max(1, min(4, w))
                    self._pump_window()
                elif status == zt.FRAME_OK:
                    if self._active_base < nxt <= self._active_next:
                        self._active_base = nxt
                        if self._active_base >= self._active_total_frames:
                            self._active_xid = None
                        else:
                            self._pump_window()
                elif status in (zt.FRAME_CRC_ERROR, zt.FRAME_OUT_OF_ORDER):
                    if self._active_base < nxt <= self._active_next:
                        self._active_base = nxt
                    self._active_next = self._active_base
                    self._pump_window()
            elif f.type == zt.FRAME_ABORT:
                self._active_xid = None
                self._emit_error(zt.FRAME_ABORTED, zt.FRAME_ABORT, f.seq, 0)
        return len(data)

    def _handle_scope_ctrl(self, p):
        if len(p) == 0:
            return zt.FRAME_OK
        op = p[0]
        if op == zt.SCOPE_OP_QUERY:
            return zt.FRAME_OK if len(p) == 1 else zt.FRAME_BAD_PARAM
        if self._sys_state != 1:
            return zt.FRAME_BUSY
        if op == zt.SCOPE_OP_SET_TIMEBASE:
            if len(p) != 2:
                return zt.FRAME_BAD_PARAM
            min_tb = 3 if self._ch2 else 2
            self._tb_idx = max(min_tb, min(30, p[1]))
            return zt.FRAME_OK
        if op == zt.SCOPE_OP_SET_VDIV:
            if len(p) != 3:
                return zt.FRAME_BAD_PARAM
            ch, idx = p[1], p[2]
            if ch > 1 or not (4 <= idx <= 13) or (ch == 1 and not self._ch2):
                return zt.FRAME_BAD_PARAM
            if self._run_state == 0:
                return zt.FRAME_BUSY
            if ch == 0:
                self._ch1_vdiv = idx
            else:
                self._ch2_vdiv = idx
            return zt.FRAME_OK
        if op == zt.SCOPE_OP_SET_CHANNEL:
            if len(p) != 4:
                return zt.FRAME_BAD_PARAM
            ch, mask, vals = p[1], p[2], p[3]
            if ch > 1 or (mask & 0xF0) != 0:
                return zt.FRAME_BAD_PARAM
            if ch == 0 and (mask & zt.SCOPE_CH_MASK_ENABLE) and not (vals & 1):
                return zt.FRAME_BAD_PARAM
            if (mask & zt.SCOPE_CH_MASK_PROBE) and ((vals >> 2) & 3) > 2:
                return zt.FRAME_BAD_PARAM
            if ch == 1 and (mask & zt.SCOPE_CH_MASK_ENABLE):
                self._ch2 = bool(vals & 1)
                if self._ch2 and self._tb_idx < 3:
                    self._tb_idx = 3
                if not self._ch2:
                    self._trig_src = 0
            if mask & zt.SCOPE_CH_MASK_COUPLING:
                ac = (vals >> 1) & 1
                if ch == 0:
                    self._ch1_coupling = ac
                else:
                    self._ch2_coupling = ac
            if mask & zt.SCOPE_CH_MASK_PROBE:
                pr = (vals >> 2) & 3
                if ch == 0:
                    self._ch1_probe = pr
                else:
                    self._ch2_probe = pr
            if mask & zt.SCOPE_CH_MASK_BW20M:
                bw = (vals >> 4) & 1
                if ch == 0:
                    self._ch1_bw20m = bw
                else:
                    self._ch2_bw20m = bw
            return zt.FRAME_OK
        if op == zt.SCOPE_OP_SET_VERT_OFFSET:
            if len(p) != 4:
                return zt.FRAME_BAD_PARAM
            ch = p[1]
            if ch > 1 or (ch == 1 and not self._ch2):
                return zt.FRAME_BAD_PARAM
            px = max(-100, min(100, struct.unpack_from("<h", p, 2)[0]))
            if ch == 0:
                self._ch1_voff = px
            else:
                self._ch2_voff = px
            return zt.FRAME_OK
        if op == zt.SCOPE_OP_SET_TRIGGER:
            if len(p) != 6:
                return zt.FRAME_BAD_PARAM
            mask, src, mode, edge, lm = p[1], p[2], p[3], p[4], p[5]
            if (mask & 0xF0) != 0:
                return zt.FRAME_BAD_PARAM
            if (mask & zt.SCOPE_TRIG_MASK_SOURCE) and (src > 1 or (src == 1 and not self._ch2)):
                return zt.FRAME_BAD_PARAM
            if (mask & zt.SCOPE_TRIG_MASK_MODE) and mode > 1:
                return zt.FRAME_BAD_PARAM
            if (mask & zt.SCOPE_TRIG_MASK_EDGE) and edge > 1:
                return zt.FRAME_BAD_PARAM
            if (mask & zt.SCOPE_TRIG_MASK_LEVELMODE) and lm > 1:
                return zt.FRAME_BAD_PARAM
            if mask & zt.SCOPE_TRIG_MASK_SOURCE:
                self._trig_src = src
            if mask & zt.SCOPE_TRIG_MASK_MODE:
                self._trig_mode = mode
            if mask & zt.SCOPE_TRIG_MASK_EDGE:
                self._trig_edge = edge
            if mask & zt.SCOPE_TRIG_MASK_LEVELMODE:
                self._trig_manual = lm
            return zt.FRAME_OK
        if op == zt.SCOPE_OP_SET_TRIG_LEVEL:
            if len(p) != 6:
                return zt.FRAME_BAD_PARAM
            mode = p[1]
            val = struct.unpack_from("<i", p, 2)[0]
            if mode not in (zt.SCOPE_TRIG_LVL_PIXELS, zt.SCOPE_TRIG_LVL_UV):
                return zt.FRAME_BAD_PARAM
            scale_uv = zt.VDIV_BASE_X1[self._ch1_vdiv if self._trig_src == 0 else self._ch2_vdiv]
            voff = self._ch1_voff if self._trig_src == 0 else self._ch2_voff
            vert_uv = voff * (scale_uv // 25)
            if mode == zt.SCOPE_TRIG_LVL_PIXELS:
                px = max(-100, min(100, val))
                self._trig_px = px
                self._trig_off_uv = px * (scale_uv // 25) - vert_uv
            else:
                max_uv = 100 * (scale_uv // 25)
                scr_uv = max(-max_uv, min(max_uv, vert_uv + val))
                self._trig_off_uv = scr_uv - vert_uv
                self._trig_px = int(scr_uv // (scale_uv // 25))
            self._trig_manual = 1
            return zt.FRAME_OK
        if op == zt.SCOPE_OP_SET_RUN_STATE:
            if len(p) != 2 or p[1] > 2:
                return zt.FRAME_BAD_PARAM
            self._run_state = p[1]
            return zt.FRAME_OK
        if op == zt.SCOPE_OP_ACTION:
            if len(p) != 2:
                return zt.FRAME_BAD_PARAM
            act = p[1]
            if act == zt.SCOPE_ACT_AUTO:
                return zt.FRAME_OK
            if act == zt.SCOPE_ACT_CENTER_CH1:
                self._ch1_voff = 0
                return zt.FRAME_OK
            if act == zt.SCOPE_ACT_CENTER_CH2:
                if not self._ch2:
                    return zt.FRAME_BAD_PARAM
                self._ch2_voff = 0
                return zt.FRAME_OK
            if act == zt.SCOPE_ACT_TRIG_50PCT:
                self._trig_manual = 0
                return zt.FRAME_OK
            return zt.FRAME_BAD_PARAM
        if op == zt.SCOPE_OP_SET_SIGGEN:
            if len(p) != 10:
                return zt.FRAME_BAD_PARAM
            mask, en, pat, duty, freq = struct.unpack_from("<BBBHI", p, 1)
            if (mask & 0xF0) != 0:
                return zt.FRAME_BAD_PARAM
            if (mask & zt.SCOPE_SG_MASK_ENABLE) and en > 1:
                return zt.FRAME_BAD_PARAM
            if (mask & zt.SCOPE_SG_MASK_PATTERN) and pat > 7:
                return zt.FRAME_BAD_PARAM
            if (mask & zt.SCOPE_SG_MASK_DUTY) and not (10 <= duty <= 990):
                return zt.FRAME_BAD_PARAM
            if (mask & zt.SCOPE_SG_MASK_FREQ) and not (1 <= freq <= 50000000):
                return zt.FRAME_BAD_PARAM
            if mask & zt.SCOPE_SG_MASK_PATTERN:
                self._gen_pattern = pat
                self._gen_custom = False
            if mask & zt.SCOPE_SG_MASK_DUTY:
                self._gen_duty_pm = duty
            if mask & zt.SCOPE_SG_MASK_FREQ:
                self._gen_freq_tenth_hz = freq
            max_f = 50000000 if (self._gen_pattern == 0 and not self._gen_custom) else 20000000
            self._gen_freq_tenth_hz = min(self._gen_freq_tenth_hz, max_f)
            if mask & zt.SCOPE_SG_MASK_ENABLE:
                self._gen_enabled = bool(en)
            return zt.FRAME_OK
        return zt.FRAME_BAD_PARAM


def test_sliding_window_and_compat(link, info, args):
    mock = link.ser
    mock._corrupt_once_seq = 1
    stats_win = {}
    blob_win, _ = link.persist(zt.PERSIST_BASE, 8192, caps=info["caps"], stats=stats_win)
    check_true(len(blob_win) == zt.PERSIST_HEADER_LEN + 8192, "bad pipelined persist size %d" % len(blob_win))
    check_true(stats_win["crc_retries"] >= 1, "expected CRC retry during mid-window corruption")
    check_true(mock._active_window == link.ack_window,
               "expected mock window %d, got %d" % (link.ack_window, mock._active_window))

    saved_caps = link.caps
    saved_ack_window = link.ack_window
    try:
        link.ack_window = 1
        stats_disabled = {}
        blob_dis, _ = link.persist(zt.PERSIST_BASE, 4096, caps=info["caps"], stats=stats_disabled)
        check_true(len(blob_dis) == zt.PERSIST_HEADER_LEN + 4096, "bad ack_window=1 persist size %d" % len(blob_dis))
        check_true(mock._active_window == 1, "expected ack_window=1 to force window=1, got %d" % mock._active_window)

        link.ack_window = 2
        stats_w2 = {}
        blob_w2, _ = link.persist(zt.PERSIST_BASE, 4096, caps=info["caps"], stats=stats_w2)
        check_true(len(blob_w2) == zt.PERSIST_HEADER_LEN + 4096, "bad ack_window=2 persist size %d" % len(blob_w2))
        check_true(mock._active_window == 2, "expected ack_window=2, got %d" % mock._active_window)

        link.ack_window = saved_ack_window
        link.caps = info["caps"] & ~zt.CAP_WINDOW
        stats_legacy = {}
        blob_legacy, _ = link.persist(zt.PERSIST_BASE, 4096, caps=link.caps, stats=stats_legacy)
        check_true(len(blob_legacy) == zt.PERSIST_HEADER_LEN + 4096, "bad legacy persist size %d" % len(blob_legacy))
        check_true(mock._active_window == 1, "expected legacy window=1, got %d" % mock._active_window)
    finally:
        link.caps = saved_caps
        link.ack_window = saved_ack_window
    return "W=%d recovery OK (crc_retries=%d), ack_window=1/2 & legacy W=1 OK" % (saved_ack_window, stats_win["crc_retries"])


def run_suite(link, info, args):
    tests = [
        ("hello_and_caps", test_hello_and_caps),
        ("dmm_read_burst", test_dmm_read_burst),
        ("envelope_structure", test_envelope_structure),
        ("envelope_fps", test_envelope_fps),
        ("interleaved_env_and_dmm", test_interleaved_env_and_dmm),
        ("gen_wave_query", test_gen_wave_query),
        ("scope_ctrl_query", test_scope_ctrl_query),
        ("negative_errors", test_negative_errors),
    ]
    if args.self_test:
        tests.append(("sliding_window_and_compat", test_sliding_window_and_compat))
    if args.self_test or args.test_gen_wave:
        tests.append(("gen_wave_upload_cycle", test_gen_wave_upload_cycle))
    if args.self_test or args.test_control:
        tests.append(("scope_ctrl_cycle", test_scope_ctrl_cycle))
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
    ap.add_argument("--ack-window", type=zt.ack_window_arg, default=zt.DATA_ACK_WINDOW_DEFAULT, metavar="1-4", help="Sliding-window DATA_ACK size 1-4 (default 2; 1 disables pipelining)")
    ap.add_argument("--env-count", type=int, default=50, help="Consecutive 0x12 envelopes for FPS test (default 50)")
    ap.add_argument("--dmm-count", type=int, default=20, help="Consecutive 0x13 DMM polls (default 20)")
    ap.add_argument("--interleave-count", type=int, default=20, help="Alternating 0x12+0x13 iterations (default 20)")
    ap.add_argument("--require-dmm-enabled", action="store_true", help="Require DMM_FLAG_ENABLED to be set")
    ap.add_argument("--test-gen-wave", action="store_true", help="Also run active 0x14 SET_GEN_WAVE upload/restore cycle")
    ap.add_argument("--test-control", action="store_true", help="Also run active 0x15 SCOPE_CTRL mutation/restore cycle")
    ap.add_argument("--skip-regressions", action="store_true", help="Skip 0x11/0x10/0x17 regression checks")
    ap.add_argument("-v", "--verbose", action="store_true", help="Verbose transfer output")
    args = ap.parse_args()

    if args.self_test:
        print("Running offline self-test against mock ZeeTweak firmware...")
        rc = 0
        for ch2 in (True, False):
            print("\n--- Mock configuration: %s ---" % ("2-CH" if ch2 else "1-CH"))
            ser = MockScopeSerial(ch2=ch2, dmm_enabled=True)
            link = zt.ScopeLink(ser, ack_window=args.ack_window)
            info = link.hello()
            rc |= run_suite(link, info, args)
        return rc

    target = zt.WINUSB_PORT if args.usb else args.port
    print("Connecting to %s (target %s baud)..." % (target, zt.baud_label(args.baud)))
    ser = zt.open_scope_port(target, baud=zt.SCOPE_BOOT_BAUD, timeout=2.0, toggle_lines=False)
    try:
        link, active_baud, info = zt.open_link(ser, args.baud, ack_window=args.ack_window)
        print("Connected at %s baud (caps=0x%02X)\n" % (zt.baud_label(active_baud), info["caps"]))
        return run_suite(link, info, args)
    finally:
        zt.close_quietly(ser)


if __name__ == "__main__":
    sys.exit(main())
