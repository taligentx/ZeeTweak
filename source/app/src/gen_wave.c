#include "gen_wave.h"
#include "serial_frame.h"
#include "serial.h"
#include "zw_api.h"

#define GEN_GS_ENABLE    0xEAu
#define GEN_GS_FREQ      0xF0u
#define GEN_GS_AMP_MV    0xF4u
#define GEN_GS_PATTERN   0xF8u

static uint8_t wave_stage[GEN_WAVE_LEN];
static uint16_t wave_fpga[GEN_WAVE_LEN];
static uint8_t wave_custom_active;
static uint8_t wave_raw_mode;

static uint32_t gs_get_le32(uint32_t off) {
    const volatile uint8_t *p = (const volatile uint8_t *)global_settings + off;
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void gen_wave_load_fpga(uint8_t raw) {
    uint32_t amp = gs_get_le32(GEN_GS_AMP_MV);
    uint32_t i;

    for (i = 0u; i < GEN_WAVE_LEN; i++) {
        uint32_t v = wave_stage[i];

        if (raw == 0u) {
            if (amp == 3010u) {
                v = (v * 30u) / 33u;
            } else if (amp == 3000u) {
                /* Full 0..255 dynamic range */
            } else if (amp == 2510u) {
                v = (v * 27u) / 35u;
            } else {
                v = (v * 26u) / 30u;
            }
        }
        wave_fpga[i] = (uint16_t)v;
    }

    serial_wdt_feed();
    zw_fpga_load_siggen_wave_buffer(wave_fpga);
    serial_wdt_feed();
}

uint8_t gen_wave_apply(uint8_t offset, uint8_t flags,
                       const uint8_t *samples, uint16_t len) {
    uint16_t i;

    if ((flags & GEN_WAVE_FLAG_RESERVED) != 0u)
        return 0u;
    if ((flags & (GEN_WAVE_FLAG_ENABLE | GEN_WAVE_FLAG_DISABLE)) ==
        (GEN_WAVE_FLAG_ENABLE | GEN_WAVE_FLAG_DISABLE))
        return 0u;
    if ((flags & (GEN_WAVE_FLAG_COMMIT | GEN_WAVE_FLAG_RESTORE)) ==
        (GEN_WAVE_FLAG_COMMIT | GEN_WAVE_FLAG_RESTORE))
        return 0u;
    if ((flags & GEN_WAVE_FLAG_RESTORE) != 0u && len != 0u)
        return 0u;
    if ((uint32_t)offset + (uint32_t)len > GEN_WAVE_LEN)
        return 0u;

    for (i = 0u; i < len; i++)
        wave_stage[offset + i] = samples[i];

    if ((flags & GEN_WAVE_FLAG_RESTORE) != 0u) {
        wave_custom_active = 0u;
        if ((flags & GEN_WAVE_FLAG_DISABLE) != 0u) {
            global_settings[GEN_GS_ENABLE] = 0u;
            zw_siggen_enable_control(0u);
        } else if ((flags & GEN_WAVE_FLAG_ENABLE) != 0u) {
            zw_siggen_waveform_gen(global_settings[GEN_GS_PATTERN]);
            global_settings[GEN_GS_ENABLE] = 1u;
            zw_siggen_enable_control(1u);
        } else if (global_settings[GEN_GS_ENABLE] != 0u) {
            zw_siggen_waveform_gen(global_settings[GEN_GS_PATTERN]);
        }
        return 1u;
    }

    if ((flags & GEN_WAVE_FLAG_COMMIT) != 0u) {
        wave_raw_mode = ((flags & GEN_WAVE_FLAG_RAW) != 0u) ? 1u : 0u;
        gen_wave_load_fpga(wave_raw_mode);
        wave_custom_active = 1u;
    }

    if ((flags & GEN_WAVE_FLAG_ENABLE) != 0u) {
        if ((flags & GEN_WAVE_FLAG_COMMIT) == 0u) {
            if (wave_custom_active != 0u)
                gen_wave_load_fpga(wave_raw_mode);
            else
                zw_siggen_waveform_gen(global_settings[GEN_GS_PATTERN]);
        }
        global_settings[GEN_GS_ENABLE] = 1u;
        zw_siggen_enable_control(1u);
    } else if ((flags & GEN_WAVE_FLAG_DISABLE) != 0u) {
        global_settings[GEN_GS_ENABLE] = 0u;
        zw_siggen_enable_control(0u);
    }

    return 1u;
}

void gen_wave_status(uint8_t out[GEN_WAVE_STATUS_LEN]) {
    uint8_t st_flags = 0u;

    if (global_settings[GEN_GS_ENABLE] != 0u)
        st_flags |= GEN_STATUS_ENABLED;
    if (wave_custom_active != 0u)
        st_flags |= GEN_STATUS_CUSTOM;

    out[0] = FRAME_OK;
    out[1] = st_flags;
    out[2] = global_settings[GEN_GS_PATTERN];
    out[3] = 0u;
    put_le32(out + 4u, gs_get_le32(GEN_GS_FREQ));
}

uint8_t gen_wave_is_custom(void) {
    return wave_custom_active;
}

void gen_wave_clear_custom(void) {
    wave_custom_active = 0u;
}
