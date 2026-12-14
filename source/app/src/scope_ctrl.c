#include "scope_ctrl.h"
#include "serial_frame.h"
#include "gen_wave.h"
#include "serial.h"
#include "zw_api.h"

/* global_settings (0x2001DCE0) field offsets */
#define GS_RUN_STATE        0x00u
#define GS_SYSTEM_STATE     0x01u
#define GS_CH2_ENABLED      0x02u
#define GS_TIMEBASE_IDX     0x10u
#define GS_TRIG_SOURCE      0x38u
#define GS_TRIG_MODE        0x39u
#define GS_TRIG_EDGE        0x3Au
#define GS_TRIG_LEVEL_MODE  0x3Bu
#define GS_TRIG_LEVEL_ADC   0x40u

#define GS_CH1_VDIV_IDX     0x42u
#define GS_CH1_VOLT_SCALE   0x44u
#define GS_CH1_VERT_OFF_PX  0x48u
#define GS_CH1_VERT_OFF_UV  0x4Cu
#define GS_CH1_TRIG_OFF_UV  0x54u
#define GS_CH1_TRIG_LVL_PX  0x64u
#define GS_CH1_COUPLING     0x68u
#define GS_CH1_PROBE        0x69u
#define GS_CH1_VERT_SCROLL  0x7Cu

#define GS_CH2_VDIV_IDX     0x80u
#define GS_CH2_VOLT_SCALE   0x84u
#define GS_CH2_VERT_OFF_PX  0x88u
#define GS_CH2_VERT_OFF_UV  0x8Cu
#define GS_CH2_TRIG_OFF_UV  0x94u
#define GS_CH2_TRIG_LVL_PX  0xA4u
#define GS_CH2_COUPLING     0xA8u
#define GS_CH2_PROBE        0xA9u
#define GS_CH2_VERT_SCROLL  0xBCu

#define GS_ROLL_ENABLE      0xDDu
#define GS_SIGGEN_ENABLE    0xEAu
#define GS_SIGGEN_DUTY      0xECu
#define GS_SIGGEN_FREQ      0xF0u
#define GS_SIGGEN_PATTERN   0xF8u

#define GS_MENU_FLAGS       0x121u
#define GS_SETTINGS_CHANGED 0x123u
#define GS_HOLD_FLAG        0x12Fu
#define GS_ZOOM_MODE        0x135u
#define GS_CH1_BW20M        0x144u
#define GS_CH2_BW20M        0x145u

/* Stock trigger-line UI refresh bitfield (bit 1 triggers 20-frame line display) */
#define SCOPE_TRIG_UI_FLAGS ((volatile uint32_t *)0x2001DCD8u)

/* Stock hardware limits verified from zw_app.s */
#define TB_MIN_1CH          2u
#define TB_MIN_2CH          3u
#define TB_MAX              30u
#define VDIV_MIN            4u
#define VDIV_MAX            13u
#define GRID_HALF_PX        100
#define SG_DUTY_MIN         10u
#define SG_DUTY_MAX         990u
#define SG_FREQ_MIN         1u
#define SG_FREQ_MAX_SINE    50000000u
#define SG_FREQ_MAX_OTHER   20000000u

/* Stock front-panel event codes for zw_scope_update_hardware_check / zw_auto_setup_handler */
#define EVT_RUN_STOP_TOGGLE 10u
#define EVT_SINGLE_ARM      18u
#define EVT_AUTO_START      32u
#define EVT_CH2_TOGGLE      71u
#define EVT_APPLY_ONLY      0xFFu

static uint16_t get_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint16_t gs_get_u16(uint32_t off) {
    const volatile uint8_t *p = (const volatile uint8_t *)global_settings + off;
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t gs_get_u32(uint32_t off) {
    const volatile uint8_t *p = (const volatile uint8_t *)global_settings + off;
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static int32_t gs_get_i32(uint32_t off) {
    return (int32_t)gs_get_u32(off);
}

static int64_t gs_get_i64(uint32_t off) {
    uint32_t lo = gs_get_u32(off);
    uint32_t hi = gs_get_u32(off + 4u);
    return (int64_t)(((uint64_t)hi << 32) | (uint64_t)lo);
}

static void gs_set_u32(uint32_t off, uint32_t v) {
    volatile uint8_t *p = (volatile uint8_t *)global_settings + off;
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void gs_set_i32(uint32_t off, int32_t v) {
    gs_set_u32(off, (uint32_t)v);
}

static void gs_set_i64(uint32_t off, int64_t v) {
    uint64_t uv = (uint64_t)v;
    gs_set_u32(off, (uint32_t)(uv & 0xFFFFFFFFu));
    gs_set_u32(off + 4u, (uint32_t)(uv >> 32));
}

static int16_t clamp_i16(int32_t v) {
    if (v > 32767)
        return 32767;
    if (v < -32768)
        return -32768;
    return (int16_t)v;
}

static int32_t clamp_i32_from_i64(int64_t v) {
    if (v > 2147483647LL)
        return 2147483647;
    if (v < -2147483648LL)
        return (-2147483647 - 1);
    return (int32_t)v;
}

static uint8_t scope_ready_for_edit(void) {
    if (global_settings[GS_SYSTEM_STATE] != 1u)
        return 0u;
    if ((global_settings[GS_MENU_FLAGS] & 0x01u) != 0u)
        return 0u;
    return 1u;
}

static void apply_hw(uint8_t event) {
    serial_wdt_feed();
    zw_scope_update_hardware_check(event);
    serial_wdt_feed();
}

static uint8_t op_set_timebase(const uint8_t *p, uint16_t len) {
    uint8_t idx;
    uint8_t min_tb;

    if (len != 2u)
        return FRAME_BAD_PARAM;
    if (scope_ready_for_edit() == 0u)
        return FRAME_BUSY;

    idx = p[1];
    min_tb = (global_settings[GS_CH2_ENABLED] != 0u) ? TB_MIN_2CH : TB_MIN_1CH;
    if (idx < min_tb)
        idx = min_tb;
    if (idx > TB_MAX)
        idx = TB_MAX;

    if (global_settings[GS_ZOOM_MODE] != 0u) {
        serial_wdt_feed();
        zw_scope_exit_zoom_mode_and_update();
    }

    global_settings[GS_TIMEBASE_IDX] = idx;
    apply_hw(EVT_APPLY_ONLY);
    return FRAME_OK;
}

static uint8_t op_set_vdiv(const uint8_t *p, uint16_t len) {
    uint8_t ch;
    uint8_t idx;

    if (len != 3u)
        return FRAME_BAD_PARAM;
    if (scope_ready_for_edit() == 0u)
        return FRAME_BUSY;

    ch = p[1];
    idx = p[2];
    if (ch > 1u || idx < VDIV_MIN || idx > VDIV_MAX)
        return FRAME_BAD_PARAM;
    if (ch == 1u && global_settings[GS_CH2_ENABLED] == 0u)
        return FRAME_BAD_PARAM;
    if (global_settings[GS_RUN_STATE] == 0u)
        return FRAME_BUSY;

    global_settings[(ch == 0u) ? GS_CH1_VDIV_IDX : GS_CH2_VDIV_IDX] = idx;
    apply_hw(EVT_APPLY_ONLY);
    return FRAME_OK;
}

static uint8_t op_set_channel(const uint8_t *p, uint16_t len) {
    uint8_t ch;
    uint8_t mask;
    uint8_t vals;
    uint8_t need_apply = 0u;

    if (len != 4u)
        return FRAME_BAD_PARAM;
    if (scope_ready_for_edit() == 0u)
        return FRAME_BUSY;

    ch = p[1];
    mask = p[2];
    vals = p[3];
    if (ch > 1u || (mask & SCOPE_CH_MASK_RESERVED) != 0u)
        return FRAME_BAD_PARAM;
    if (ch == 0u && (mask & SCOPE_CH_MASK_ENABLE) != 0u && (vals & 0x01u) == 0u)
        return FRAME_BAD_PARAM;
    if ((mask & SCOPE_CH_MASK_PROBE) != 0u && ((vals >> 2) & 0x03u) > 2u)
        return FRAME_BAD_PARAM;

    if (ch == 1u && (mask & SCOPE_CH_MASK_ENABLE) != 0u) {
        uint8_t want_en = (vals & 0x01u) ? 1u : 0u;
        uint8_t cur_en = (global_settings[GS_CH2_ENABLED] != 0u) ? 1u : 0u;
        if (want_en != cur_en) {
            apply_hw(EVT_CH2_TOGGLE);
        }
    }

    if ((mask & SCOPE_CH_MASK_COUPLING) != 0u) {
        uint8_t ac = ((vals >> 1) & 0x01u);
        global_settings[(ch == 0u) ? GS_CH1_COUPLING : GS_CH2_COUPLING] = ac;
        need_apply = 1u;
    }

    if ((mask & SCOPE_CH_MASK_PROBE) != 0u) {
        uint8_t probe = (vals >> 2) & 0x03u;
        global_settings[(ch == 0u) ? GS_CH1_PROBE : GS_CH2_PROBE] = probe;
        need_apply = 1u;
    }

    if ((mask & SCOPE_CH_MASK_BW20M) != 0u) {
        uint8_t bw = ((vals >> 4) & 0x01u);
        global_settings[(ch == 0u) ? GS_CH1_BW20M : GS_CH2_BW20M] = bw;
        serial_wdt_feed();
        zw_scope_set_bandwidth_limit(global_settings[GS_CH1_BW20M],
                                     global_settings[GS_CH2_BW20M]);
        global_settings[GS_SETTINGS_CHANGED] = 1u;
    }

    if (need_apply != 0u)
        apply_hw(EVT_APPLY_ONLY);

    return FRAME_OK;
}

static uint8_t op_set_vert_offset(const uint8_t *p, uint16_t len) {
    uint8_t ch;
    int32_t px;
    uint32_t off_px_addr;
    uint32_t off_scroll_addr;
    int32_t old_px;

    if (len != 4u)
        return FRAME_BAD_PARAM;
    if (scope_ready_for_edit() == 0u)
        return FRAME_BUSY;

    ch = p[1];
    if (ch > 1u)
        return FRAME_BAD_PARAM;
    if (ch == 1u && global_settings[GS_CH2_ENABLED] == 0u)
        return FRAME_BAD_PARAM;

    px = (int16_t)get_le16(p + 2u);
    if (px > GRID_HALF_PX)
        px = GRID_HALF_PX;
    if (px < -GRID_HALF_PX)
        px = -GRID_HALF_PX;

    off_px_addr = (ch == 0u) ? GS_CH1_VERT_OFF_PX : GS_CH2_VERT_OFF_PX;
    off_scroll_addr = (ch == 0u) ? GS_CH1_VERT_SCROLL : GS_CH2_VERT_SCROLL;
    old_px = gs_get_i32(off_px_addr);

    gs_set_i32(off_px_addr, px);
    if (global_settings[GS_RUN_STATE] == 0u) {
        int32_t scroll = gs_get_i32(off_scroll_addr);
        gs_set_i32(off_scroll_addr, scroll + (px - old_px));
    }

    apply_hw(EVT_APPLY_ONLY);
    return FRAME_OK;
}

static uint8_t op_set_trigger(const uint8_t *p, uint16_t len) {
    uint8_t mask;
    uint8_t src;
    uint8_t mode;
    uint8_t edge;
    uint8_t lvl_mode;

    if (len != 6u)
        return FRAME_BAD_PARAM;
    if (scope_ready_for_edit() == 0u)
        return FRAME_BUSY;

    mask = p[1];
    src = p[2];
    mode = p[3];
    edge = p[4];
    lvl_mode = p[5];

    if ((mask & SCOPE_TRIG_MASK_RESERVED) != 0u)
        return FRAME_BAD_PARAM;
    if ((mask & SCOPE_TRIG_MASK_SOURCE) != 0u) {
        if (src > 1u)
            return FRAME_BAD_PARAM;
        if (src == 1u && global_settings[GS_CH2_ENABLED] == 0u)
            return FRAME_BAD_PARAM;
    }
    if ((mask & SCOPE_TRIG_MASK_MODE) != 0u && mode > 1u)
        return FRAME_BAD_PARAM;
    if ((mask & SCOPE_TRIG_MASK_EDGE) != 0u && edge > 1u)
        return FRAME_BAD_PARAM;
    if ((mask & SCOPE_TRIG_MASK_LEVELMODE) != 0u && lvl_mode > 1u)
        return FRAME_BAD_PARAM;

    if ((mask & SCOPE_TRIG_MASK_SOURCE) != 0u)
        global_settings[GS_TRIG_SOURCE] = src;
    if ((mask & SCOPE_TRIG_MASK_MODE) != 0u)
        global_settings[GS_TRIG_MODE] = mode;
    if ((mask & SCOPE_TRIG_MASK_EDGE) != 0u)
        global_settings[GS_TRIG_EDGE] = edge;
    if ((mask & SCOPE_TRIG_MASK_LEVELMODE) != 0u)
        global_settings[GS_TRIG_LEVEL_MODE] = lvl_mode;

    if (mask != 0u)
        apply_hw(EVT_APPLY_ONLY);
    return FRAME_OK;
}

static uint8_t op_set_trig_level(const uint8_t *p, uint16_t len) {
    uint8_t mode;
    int32_t val;
    uint8_t ch;
    uint32_t scale_uv;
    int64_t vert_uv;
    int64_t max_screen_uv;
    int64_t offset_uv;

    if (len != 6u)
        return FRAME_BAD_PARAM;
    if (scope_ready_for_edit() == 0u)
        return FRAME_BUSY;

    mode = p[1];
    val = (int32_t)get_le32(p + 2u);
    if (mode != SCOPE_TRIG_LVL_PIXELS && mode != SCOPE_TRIG_LVL_UV)
        return FRAME_BAD_PARAM;

    ch = (global_settings[GS_TRIG_SOURCE] != 0u &&
          global_settings[GS_CH2_ENABLED] != 0u) ? 1u : 0u;
    scale_uv = gs_get_u32((ch == 0u) ? GS_CH1_VOLT_SCALE : GS_CH2_VOLT_SCALE);
    if (scale_uv < 25u)
        scale_uv = 1000000u;
    vert_uv = gs_get_i64((ch == 0u) ? GS_CH1_VERT_OFF_UV : GS_CH2_VERT_OFF_UV);
    max_screen_uv = (int64_t)GRID_HALF_PX * (int64_t)(scale_uv / 25u);

    if (mode == SCOPE_TRIG_LVL_PIXELS) {
        int32_t px = val;
        int64_t screen_uv;

        if (px > GRID_HALF_PX)
            px = GRID_HALF_PX;
        if (px < -GRID_HALF_PX)
            px = -GRID_HALF_PX;
        screen_uv = (int64_t)px * (int64_t)(scale_uv / 25u);
        offset_uv = screen_uv - vert_uv;
    } else {
        int64_t screen_uv = vert_uv + (int64_t)val;
        if (screen_uv > max_screen_uv)
            screen_uv = max_screen_uv;
        if (screen_uv < -max_screen_uv)
            screen_uv = -max_screen_uv;
        offset_uv = screen_uv - vert_uv;
    }

    global_settings[GS_TRIG_LEVEL_MODE] = 1u; /* Manual */
    gs_set_i64((ch == 0u) ? GS_CH1_TRIG_OFF_UV : GS_CH2_TRIG_OFF_UV, offset_uv);
    *SCOPE_TRIG_UI_FLAGS |= 2u;
    apply_hw(EVT_APPLY_ONLY);
    return FRAME_OK;
}

static uint8_t op_set_run_state(const uint8_t *p, uint16_t len) {
    uint8_t state;
    uint8_t cur;

    if (len != 2u)
        return FRAME_BAD_PARAM;
    if (scope_ready_for_edit() == 0u)
        return FRAME_BUSY;

    state = p[1];
    if (state > 2u)
        return FRAME_BAD_PARAM;

    cur = global_settings[GS_RUN_STATE];
    if (state == 0u) {
        if (cur != 0u)
            apply_hw(EVT_RUN_STOP_TOGGLE);
    } else if (state == 1u) {
        if (cur == 0u) {
            apply_hw(EVT_RUN_STOP_TOGGLE);
        } else if (cur == 2u) {
            global_settings[GS_RUN_STATE] = 1u;
            global_settings[GS_HOLD_FLAG] = 0u;
            apply_hw(EVT_APPLY_ONLY);
        }
    } else {
        if (global_settings[GS_ROLL_ENABLE] != 0u)
            return FRAME_BUSY;
        apply_hw(EVT_SINGLE_ARM);
    }
    return FRAME_OK;
}

static uint8_t op_action(const uint8_t *p, uint16_t len) {
    uint8_t act;

    if (len != 2u)
        return FRAME_BAD_PARAM;
    if (scope_ready_for_edit() == 0u)
        return FRAME_BUSY;

    act = p[1];
    switch (act) {
    case SCOPE_ACT_AUTO:
        serial_wdt_feed();
        zw_auto_setup_handler(EVT_AUTO_START);
        serial_wdt_feed();
        return FRAME_OK;

    case SCOPE_ACT_CENTER_CH1:
        serial_wdt_feed();
        zw_scope_center_ch1_trace();
        serial_wdt_feed();
        return FRAME_OK;

    case SCOPE_ACT_CENTER_CH2:
        if (global_settings[GS_CH2_ENABLED] == 0u)
            return FRAME_BAD_PARAM;
        serial_wdt_feed();
        zw_scope_center_ch2_trace();
        serial_wdt_feed();
        return FRAME_OK;

    case SCOPE_ACT_TRIG_50PCT:
        global_settings[GS_TRIG_LEVEL_MODE] = 0u; /* Auto 50% */
        apply_hw(EVT_APPLY_ONLY);
        return FRAME_OK;

    default:
        return FRAME_BAD_PARAM;
    }
}

static uint8_t op_set_siggen(const uint8_t *p, uint16_t len) {
    uint8_t mask;
    uint8_t en_req;
    uint8_t pat_req;
    uint16_t duty_req;
    uint32_t freq_req;
    uint8_t eff_pat;
    uint8_t eff_en;
    uint32_t eff_duty;
    uint32_t eff_freq;
    uint32_t max_freq;
    uint8_t was_en;

    if (len != 10u)
        return FRAME_BAD_PARAM;
    if (global_settings[GS_SYSTEM_STATE] != 1u)
        return FRAME_BUSY;

    mask = p[1];
    en_req = p[2];
    pat_req = p[3];
    duty_req = get_le16(p + 4u);
    freq_req = get_le32(p + 6u);

    if ((mask & SCOPE_SG_MASK_RESERVED) != 0u)
        return FRAME_BAD_PARAM;
    if ((mask & SCOPE_SG_MASK_ENABLE) != 0u && en_req > 1u)
        return FRAME_BAD_PARAM;
    if ((mask & SCOPE_SG_MASK_PATTERN) != 0u && pat_req > 7u)
        return FRAME_BAD_PARAM;
    if ((mask & SCOPE_SG_MASK_DUTY) != 0u &&
        (duty_req < SG_DUTY_MIN || duty_req > SG_DUTY_MAX))
        return FRAME_BAD_PARAM;
    if ((mask & SCOPE_SG_MASK_FREQ) != 0u &&
        (freq_req < SG_FREQ_MIN || freq_req > SG_FREQ_MAX_SINE))
        return FRAME_BAD_PARAM;

    was_en = (global_settings[GS_SIGGEN_ENABLE] != 0u) ? 1u : 0u;
    eff_pat = ((mask & SCOPE_SG_MASK_PATTERN) != 0u) ? pat_req : global_settings[GS_SIGGEN_PATTERN];
    eff_en = ((mask & SCOPE_SG_MASK_ENABLE) != 0u) ? en_req : was_en;
    eff_duty = ((mask & SCOPE_SG_MASK_DUTY) != 0u) ? (uint32_t)duty_req : gs_get_u32(GS_SIGGEN_DUTY);
    eff_freq = ((mask & SCOPE_SG_MASK_FREQ) != 0u) ? freq_req : gs_get_u32(GS_SIGGEN_FREQ);

    if (eff_duty < SG_DUTY_MIN)
        eff_duty = SG_DUTY_MIN;
    if (eff_duty > SG_DUTY_MAX)
        eff_duty = SG_DUTY_MAX;

    if ((mask & SCOPE_SG_MASK_PATTERN) != 0u)
        gen_wave_clear_custom();

    max_freq = (eff_pat == 0u && gen_wave_is_custom() == 0u) ? SG_FREQ_MAX_SINE : SG_FREQ_MAX_OTHER;
    if (eff_freq < SG_FREQ_MIN)
        eff_freq = SG_FREQ_MIN;
    if (eff_freq > max_freq)
        eff_freq = max_freq;

    global_settings[GS_SIGGEN_PATTERN] = eff_pat;
    gs_set_u32(GS_SIGGEN_DUTY, eff_duty);
    gs_set_u32(GS_SIGGEN_FREQ, eff_freq);

    serial_wdt_feed();
    if (eff_en != 0u) {
        if ((mask & SCOPE_SG_MASK_PATTERN) != 0u ||
            (was_en == 0u && gen_wave_is_custom() == 0u)) {
            /* zw_siggen_waveform_gen reloads FPGA LUT and reprograms freq/duty */
            zw_siggen_waveform_gen(eff_pat);
        } else if ((mask & (SCOPE_SG_MASK_DUTY | SCOPE_SG_MASK_FREQ)) != 0u) {
            zw_siggen_freq_duty(eff_freq, eff_duty);
        }
        if ((mask & SCOPE_SG_MASK_ENABLE) != 0u && was_en == 0u) {
            global_settings[GS_SIGGEN_ENABLE] = 1u;
            zw_siggen_enable_control(1u);
        }
    } else if ((mask & SCOPE_SG_MASK_ENABLE) != 0u && was_en != 0u) {
        global_settings[GS_SIGGEN_ENABLE] = 0u;
        zw_siggen_enable_control(0u);
    }
    serial_wdt_feed();

    global_settings[GS_SETTINGS_CHANGED] = 1u;
    return FRAME_OK;
}

uint8_t scope_ctrl_apply(const uint8_t *payload, uint16_t len) {
    uint8_t op;

    if (len == 0u)
        return FRAME_OK; /* Empty payload == QUERY */

    op = payload[0];
    switch (op) {
    case SCOPE_OP_QUERY:
        return (len == 1u) ? FRAME_OK : FRAME_BAD_PARAM;
    case SCOPE_OP_SET_TIMEBASE:
        return op_set_timebase(payload, len);
    case SCOPE_OP_SET_VDIV:
        return op_set_vdiv(payload, len);
    case SCOPE_OP_SET_CHANNEL:
        return op_set_channel(payload, len);
    case SCOPE_OP_SET_VERT_OFFSET:
        return op_set_vert_offset(payload, len);
    case SCOPE_OP_SET_TRIGGER:
        return op_set_trigger(payload, len);
    case SCOPE_OP_SET_TRIG_LEVEL:
        return op_set_trig_level(payload, len);
    case SCOPE_OP_SET_RUN_STATE:
        return op_set_run_state(payload, len);
    case SCOPE_OP_ACTION:
        return op_action(payload, len);
    case SCOPE_OP_SET_SIGGEN:
        return op_set_siggen(payload, len);
    default:
        return FRAME_BAD_PARAM;
    }
}

void scope_ctrl_snapshot(uint8_t out[SCOPE_STATE_LEN]) {
    uint8_t flags = 0u;
    uint8_t trig_flags = 0u;
    uint8_t ch2_en = (global_settings[GS_CH2_ENABLED] != 0u) ? 1u : 0u;
    uint8_t trig_src = (global_settings[GS_TRIG_SOURCE] != 0u && ch2_en != 0u) ? 1u : 0u;
    uint16_t trig_adc = gs_get_u16(GS_TRIG_LEVEL_ADC);
    int16_t ch1_voff = clamp_i16(gs_get_i32(GS_CH1_VERT_OFF_PX));
    int16_t ch2_voff = clamp_i16(gs_get_i32(GS_CH2_VERT_OFF_PX));
    int16_t trig_px = clamp_i16(gs_get_i32((trig_src == 0u) ? GS_CH1_TRIG_LVL_PX : GS_CH2_TRIG_LVL_PX));
    int32_t trig_off_uv = clamp_i32_from_i64(gs_get_i64((trig_src == 0u) ? GS_CH1_TRIG_OFF_UV : GS_CH2_TRIG_OFF_UV));
    uint32_t sg_duty = gs_get_u32(GS_SIGGEN_DUTY);
    uint32_t sg_freq = gs_get_u32(GS_SIGGEN_FREQ);

    if (ch2_en != 0u)
        flags |= SCOPE_ST_FLAG_CH2;
    if (global_settings[GS_TRIG_LEVEL_MODE] != 0u)
        flags |= SCOPE_ST_FLAG_TRIG_MANUAL;
    if (global_settings[GS_ROLL_ENABLE] != 0u)
        flags |= SCOPE_ST_FLAG_ROLL;
    if (global_settings[GS_ZOOM_MODE] != 0u)
        flags |= SCOPE_ST_FLAG_ZOOM;
    if ((global_settings[GS_MENU_FLAGS] & 0x01u) != 0u)
        flags |= SCOPE_ST_FLAG_MENU_OPEN;
    if (global_settings[GS_CH1_BW20M] != 0u)
        flags |= SCOPE_ST_FLAG_CH1_BW20M;
    if (global_settings[GS_CH2_BW20M] != 0u)
        flags |= SCOPE_ST_FLAG_CH2_BW20M;
    if (global_settings[GS_SIGGEN_ENABLE] != 0u)
        flags |= SCOPE_ST_FLAG_SIGGEN_EN;

    if (trig_src != 0u)
        trig_flags |= SCOPE_ST_TRIG_SRC_CH2;
    if (global_settings[GS_TRIG_MODE] != 0u)
        trig_flags |= SCOPE_ST_TRIG_MODE_NORM;
    if (global_settings[GS_TRIG_EDGE] != 0u)
        trig_flags |= SCOPE_ST_TRIG_EDGE_FALL;
    if (gen_wave_is_custom() != 0u)
        trig_flags |= SCOPE_ST_SIGGEN_CUSTOM;

    out[0] = FRAME_OK;
    out[1] = global_settings[GS_SYSTEM_STATE];
    out[2] = global_settings[GS_RUN_STATE];
    out[3] = flags;
    out[4] = global_settings[GS_TIMEBASE_IDX];
    out[5] = global_settings[GS_CH1_VDIV_IDX];
    out[6] = (uint8_t)((global_settings[GS_CH1_COUPLING] & 0x01u) |
                       ((global_settings[GS_CH1_PROBE] & 0x03u) << 1));
    out[7] = global_settings[GS_CH2_VDIV_IDX];
    out[8] = (uint8_t)((global_settings[GS_CH2_COUPLING] & 0x01u) |
                       ((global_settings[GS_CH2_PROBE] & 0x03u) << 1));
    out[9] = trig_flags;
    out[10] = (trig_adc > 255u) ? 255u : (uint8_t)trig_adc;
    out[11] = global_settings[GS_SIGGEN_PATTERN];
    put_le16(out + 12u, (uint16_t)ch1_voff);
    put_le16(out + 14u, (uint16_t)ch2_voff);
    put_le16(out + 16u, (uint16_t)trig_px);
    put_le16(out + 18u, (sg_duty > 65535u) ? 65535u : (uint16_t)sg_duty);
    put_le32(out + 20u, sg_freq);
    put_le32(out + 24u, (uint32_t)trig_off_uv);
    put_le32(out + 28u, 0u);
}
