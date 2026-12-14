// Live cursors

#include "zw_api.h"

#define LIVE_CURSOR_MODE 0xfcu
#define LIVE_CURSOR_X_ENABLE 0xfdu
#define LIVE_CURSOR_Y_ENABLE 0xfeu
#define LIVE_CURSOR_SHIFT_LATCH 0x11fu
#define LIVE_CURSOR_MENU_FLAG 0x121u
#define LIVE_CURSOR_HOLD_DELAY_MS 250u
#define LIVE_CURSOR_ACCEL_START_MS 1000u
#define LIVE_CURSOR_ACCEL_RAMP_MS 1000u
#define LIVE_CURSOR_RELEASE_POLLS 3u
#define LIVE_CURSOR_SPEED_START 34u
#define LIVE_CURSOR_SPEED_MAX 112u
#define LIVE_CURSOR_UNITS_PER_PX 1024u
#define LIVE_CURSOR_MAX_STEP_PX 32
static uint8_t live_held_key;
static uint8_t live_release_polls;
static uint32_t live_repeat_started;
static uint32_t live_last_tick;
static uint32_t live_applied_units;


static void live_cursor_reset(void) {
    live_held_key = 0;
    live_release_polls = 0;
    live_repeat_started = 0;
    live_last_tick = 0;
    live_applied_units = 0;
}


static int live_cursor_active(void) {
    return global_settings[1] == 1u &&
           global_settings[LIVE_CURSOR_MODE] == 0u &&
           (global_settings[LIVE_CURSOR_X_ENABLE] != 0u ||
            global_settings[LIVE_CURSOR_Y_ENABLE] != 0u) &&
           global_settings[LIVE_CURSOR_MENU_FLAG] == 0u;
}


static int live_cursor_action(uint8_t raw_key) {
    uint8_t cursor_b = global_settings[LIVE_CURSOR_SHIFT_LATCH] != 0u;

    switch (raw_key) {
    case 0x0b:
        if (global_settings[LIVE_CURSOR_Y_ENABLE] == 0u) return 0;
        return cursor_b ? 0x2d : 0x29;
    case 0x13:
        if (global_settings[LIVE_CURSOR_Y_ENABLE] == 0u) return 0;
        return cursor_b ? 0x2e : 0x2a;
    case 0x03:
        if (global_settings[LIVE_CURSOR_X_ENABLE] == 0u) return 0;
        return cursor_b ? 0x2f : 0x2b;
    case 0x04:
        if (global_settings[LIVE_CURSOR_X_ENABLE] == 0u) return 0;
        return cursor_b ? 0x30 : 0x2c;
    default:
        return 0;
    }
}


static uint32_t live_cursor_speed(uint32_t held_ms) {
    uint32_t elapsed_ms;

    if (held_ms <= LIVE_CURSOR_HOLD_DELAY_MS) return 0;
    elapsed_ms = held_ms - LIVE_CURSOR_HOLD_DELAY_MS;
    if (elapsed_ms <= LIVE_CURSOR_ACCEL_START_MS) return LIVE_CURSOR_SPEED_START;
    elapsed_ms -= LIVE_CURSOR_ACCEL_START_MS;
    if (elapsed_ms >= LIVE_CURSOR_ACCEL_RAMP_MS) return LIVE_CURSOR_SPEED_MAX;
    return LIVE_CURSOR_SPEED_START + (LIVE_CURSOR_SPEED_MAX - LIVE_CURSOR_SPEED_START) * elapsed_ms / LIVE_CURSOR_ACCEL_RAMP_MS;
}


void scope_live_cursor_handler(int action) {
    uint8_t raw_key = key_raw;
    uint32_t now;
    uint32_t delta_ms;
    uint32_t steps;
    int key_action;

    if (!live_cursor_active()) {
        live_cursor_reset();
        if (action != 0) zw_cursor_movement_handler(action);
        return;
    }
    if (action != 0) {
        key_action = live_cursor_action(raw_key);
        if (action < 0x29 || action > 0x30 || key_action == 0) {
            live_cursor_reset();
            zw_cursor_movement_handler(action);
            return;
        }
        if (live_held_key == raw_key) return;
        live_held_key = raw_key;
        live_repeat_started = HAL_GetTick();
        live_last_tick = live_repeat_started;
        live_applied_units = 0;
        live_release_polls = 0;
        zw_cursor_movement_handler(action);
        return;
    }
    if (live_held_key == 0) return;
    if (raw_key != live_held_key) {
        if (++live_release_polls < LIVE_CURSOR_RELEASE_POLLS) return;
        live_cursor_reset();
        return;
    }
    live_release_polls = 0;
    key_action = live_cursor_action(live_held_key);
    if (key_action == 0) {
        live_cursor_reset();
        return;
    }
    now = HAL_GetTick();
    delta_ms = now - live_last_tick;
    if (delta_ms > 250u) delta_ms = 250u;
    live_applied_units += live_cursor_speed(now - live_repeat_started) * delta_ms;
    live_last_tick = now;
    steps = live_applied_units / LIVE_CURSOR_UNITS_PER_PX;
    if (steps == 0u) return;
    if (steps > LIVE_CURSOR_MAX_STEP_PX) steps = LIVE_CURSOR_MAX_STEP_PX;
    live_applied_units -= steps * LIVE_CURSOR_UNITS_PER_PX;
    while (steps-- != 0u) zw_cursor_movement_handler(key_action);
}
