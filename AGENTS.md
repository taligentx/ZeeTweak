# AGENTS.md — ZeeTweak

Custom C firmware and companion `zeetweak.py` CLI for the Zeeweii DSO3D12 (3.0.7-III base, Winner Micro W806 / C-SKY XT804).
See `README.md` for user features/flashing and `source/README.md` for firmware build architecture.
If a local `AGENTS.local.md` exists in the repository root, read it too for machine-specific build paths and personal workflow rules.

## Building & Verifying Firmware

The firmware build requires a Linux x86_64 environment (`make`, host `gcc`, `python3`, and the C-SKY toolchain `csky-abiv2-elf-*` on `PATH`) plus the stock firmware image placed at `source/firmware/dso3d12_v3.0.7_III.fls` (untracked).

```sh
export PATH=/path/to/csky/bin:$PATH
rm -f source/firmware/build/W806/image/*.elf   # ensure relink when only app/src/*.c changed
make -C source
```

> **Relink gotcha:** `source/Makefile` lists `.subdirs` as an order-only prerequisite of `$(FIRMWARE_ELF)`, so an incremental `make -C source` can recompile `app/src/*.o` without relinking the `.elf` if an old `.elf` already exists. Always remove `source/firmware/build/W806/image/*.elf` (or verify `LINK` ran in the build log) before trusting a rebuild.

Every build automatically runs two verification gates — both must pass before finishing any firmware change:
1. `source/tools/W806/verify_image.py` — checks stock `secboot` SHA-256, app layout (`< 0x08096000`), version string, and header/payload CRCs.
2. `source/tools/W806/verify_identity.py` — verifies every byte of the stock prefix (`0x08010400–0x0807E3D8`) matches stock `3.0.7-III` except explicitly retargeted vector slots and SDK/app `bsr` calls.

### Line Endings (Windows / WSL / Linux)

`.gitattributes` enforces LF on repository text files (required so `source/gen/config/ghidra_map_meta.json` SHA-256 checks pass across OSes regardless of `core.autocrlf`) and marks upstream CRLF/mixed W806 SDK/CSV files `-text`. Keep edited repo text files with LF line endings.

## Hardware, Flash & Protocol Safety Invariants

- **Never touch `secboot` or persistent flash:** `secboot` (`0x08002000`/`0x08002400`) must stay bit-for-bit stock, and the app payload (`0x08010400+`) must end strictly below `0x08096000` (persistent UUID, calibration, settings, saved screenshots).
- **Resource budget:** ~75 KB free Flash (`0x08083448..0x08096000`) and ~74 KB free SRAM.
- **Bare-metal superloop (no RTOS):** Keep handlers non-blocking or call `serial_wdt_feed()` in long loops; do not starve LCD refresh, keypad polling, or acquisition updates. In `protocol_parse()`, stop immediately once an ACK completes (`current_ack->result != ACK_NONE`) or after handling one request (`current_ack == 0`) so back-to-back host requests are not swallowed as `FRAME_BUSY` and the superloop always gets a turn.
- **Protocol backward compatibility:** Preserve existing `0xA5 0x5A` framing (`source/app/inc/frame.h`), existing command IDs (`0x01`, `0x02`, `0x10`, `0x11`, `0x12`, `0x13`, `0x14`, `0x17`, `0x40`, `0x41`), and advertise new capabilities via `PROTOCOL_CAPS` (`source/app/src/protocol.c`).
- **Never flash, erase, or reboot connected hardware** without explicit user consent for that run.
- **Never commit firmware images** (`*.fls`, `*.img`) or build artifacts.

## Testing

- **Offline protocol self-test (no hardware):** `python3 -B test_hardware.py --self-test` validates framing, `0x13` DMM, `0x12` `ZWENV`, negative `BAD_PARAM` handling, and `ZWDUMP`/`ZWSHOT`/`ZWFLSH` regressions against an in-memory mock firmware.
- **Live read-only hardware check (only when user has connected a scope and agreed):** `python3 -B test_hardware.py --usb --baud 1.5M` (Windows WinUSB; disconnect `zeebench` first so it doesn't hold the WinUSB handle) or `--port <COMx|/dev/ttyUSB0>`. Add `--require-dmm-enabled` to assert mini-DMM window mode.

## Codebase Layout

- `source/app/src/`, `source/app/inc/` — Custom C firmware: entry hooks (`app_init.c`, `app_mainloop.c`), framed USB protocol (`protocol.c`, `frame.c`, `serial.c`, `container.c`), FPGA dump (`fpga_dump.c`, `dump_codec.c`), fast 300-col live envelope (`envelope.c`), LCD screenshot (`screenshot.c`), FS9922 DMM relay & framed snapshot (`dmm_remote.c`), live arbitrary waveform upload (`gen_wave.c`), persistent flash backup (`flash_backup.c`), and stock symbol declarations (`zw_api.h`).
- `source/gen/` — Vendor disassembly & hook generator (`generate_vendor_source.py` defines `HOOKS` and `VECTOR_ALIASES`), mapped stock function catalog (`inventory.csv`), RAM/MMIO globals (`named_data_symbols.csv`), and Ghidra range maps (`config/`).
- `source/tools/W806/` — Build config (`.config`, `conf.mk`, `rules.mk`), image packager (`wm_tool.c`), and verification scripts (`verify_image.py`, `verify_identity.py`).
- `mods/` — Binary UI/behavior patches applied separately via FLSTweak on top of a built `.fls` to produce full release images.
- `zeetweak.py` — Companion Python CLI for capture, rendering, arbitrary waveform generation, flashing, and optional Windows WinUSB CH340 transport (`--usb`).
- `test_hardware.py` — Read-only automated protocol validation & FPS benchmark suite (`--self-test`, `--usb`, `--port`).
