#include "screenshot_viewer.h"
#include "screenshot_store.h"
#include "fpga_save.h"
#include "serial.h"
#include "serial_protocol.h"
#include "zw_api.h"
#include <string.h>

#define VIEW_RECORD_SIZE 0x800u
#define VIEW_RECORD_SLOTS 64u
#define VIEW_RECORD_SLOT_BASE 0x54u
#define VIEW_SETTINGS_OFFSET 0x4b0u
#define VIEW_RECORD_STATE_OFFSET 0x6ccu
#define SETTINGS_SIZE 340u
#define SETTINGS_SYSTEM_STATE 1u
#define SETTINGS_CH2_ENABLE 2u
#define SETTINGS_MEAS_CH1_MASK 0x6cu
#define SETTINGS_MEAS_CH2_MASK 0xacu
#define SETTINGS_CURSOR_MODE 0xfcu
#define SETTINGS_CURSOR_X_ENABLE 0xfdu
#define SETTINGS_CURSOR_Y_ENABLE 0xfeu
#define SETTINGS_CURSOR_POSITIONS 0x100u
#define SETTINGS_ACTIVE_CHANNEL 0x11eu
#define SETTINGS_SHIFT_LATCH 0x11fu
#define VIEW_TRACE_SEGMENT_SIZE 300u
#define VIEW_MEASUREMENT_SIZE 100u
#define VIEW_CURSOR_BOX_X 10
#define VIEW_CURSOR_BOX_Y 18
#define VIEW_CURSOR_BOX_WIDTH 87
#define VIEW_CURSOR_BOX_HEIGHT 78
#define VIEW_CURSOR_ROW_TOP (VIEW_CURSOR_BOX_Y + 6)
#define VIEW_CURSOR_ROW_PITCH 14
#define VIEW_ACCEL_START_MS 1000u
#define VIEW_ACCEL_RAMP_MS 1000u
#define VIEW_HOLD_DELAY_MS 250u
#define VIEW_RELEASE_POLLS 3u
#define VIEW_SPEED_START 34u
#define VIEW_SPEED_MAX 112u
#define VIEW_UNITS_PER_PX 1024u
#define VIEW_MAX_STEP_PX 32
#define VIEW_MENU_REPEAT_MS 80u
#define VIEW_MENU_REPEAT_DELAY_MS 300u
#define VIEW_SAVE_KEY 0x0eu
#define VIEW_SAVE_LONG_EVENT 0x8eu
#define VIEW_POPUP_CLEAR_MS 1100u
#define VIEW_POPUP_ERROR_CLEAR_MS 1600u
#define VIEW_DELETE_KEY 0x10u
#define VIEW_DELETE_PROMPT_MS 2000u
enum {VIEWER_INACTIVE = 0, VIEWER_ACTIVE, VIEWER_RELOAD};
static uint8_t viewer_load_state;
static uint8_t viewer_clip_cursors;
static uint32_t viewer_cursor_box_height = VIEW_CURSOR_BOX_HEIGHT;
static uint8_t viewer_popup_pending;
static uint32_t viewer_popup_clear_at;
static uint8_t viewer_delete_pending;
static uint32_t viewer_delete_until;
static uint8_t viewer_shift_latched;
static uint8_t viewer_cursor_x_enabled;
static uint8_t viewer_cursor_y_enabled;
static uint8_t viewer_cursor_x_edit;
static uint8_t viewer_cursor_y_edit;
static uint8_t viewer_held_key;
static uint8_t viewer_release_polls;
static uint32_t viewer_repeat_started;
static uint32_t viewer_repeat_at;
static uint32_t viewer_last_tick;
static uint32_t viewer_applied_units;
static int16_t viewer_cursor_positions[4];
static uint32_t viewer_selected_index;
static uint16_t viewer_selected_record;
static uint8_t viewer_record_settings[SETTINGS_SIZE];
static uint8_t viewer_record_is_fpga;
static uint8_t viewer_measure_menu;
static uint8_t viewer_live_menu_selection;


static void viewer_reset_input_state(void) {
    viewer_shift_latched = 0;
    viewer_held_key = 0;
    viewer_measure_menu = 0;
    viewer_cursor_x_edit = 0;
    viewer_cursor_y_edit = 0;
    viewer_release_polls = 0;
    viewer_applied_units = 0;
    viewer_delete_pending = 0;
    viewer_delete_until = 0;
}


static void viewer_draw_counter(uint32_t image_index) {
    uint8_t text[5];
    uint32_t number = image_index + 1u;
    uint32_t length = 0u;

    if (viewer_record_is_fpga) text[length++] = (uint8_t)'F';
    if (number >= 10u) {
        text[length++] = (uint8_t)('0' + number / 10u);
        text[length++] = (uint8_t)('0' + number % 10u);
    }
    else text[length++] = (uint8_t)('0' + number);
    if (viewer_record_is_fpga) zw_draw_rect_filled_indexed(286, 0, 26, 15, 0);
    else zw_draw_rect_filled_indexed(290, 0, 22, 15, 0);
    zw_draw_string_small(text, 312u - length * 8u, 2, length, 1, 0);
}


static void viewer_draw_delete_prompt(void) {
    static const uint8_t text[] = "Delete?";
    zw_draw_rect_filled_indexed(119, 100, 82, 22, 2);
    zw_draw_string_large(text, 125, 103, sizeof(text) - 1u, 1, 2);
}


void viewer_draw_cursor_vline(int x, int y, uint32_t height, uint8_t color) {
    int end = y + (int)height;
    int box_right = VIEW_CURSOR_BOX_X + VIEW_CURSOR_BOX_WIDTH;
    int box_bottom = VIEW_CURSOR_BOX_Y + (int)viewer_cursor_box_height;
    int draw_end;

    if (!viewer_clip_cursors || x < VIEW_CURSOR_BOX_X || x >= box_right || end <= VIEW_CURSOR_BOX_Y || y >= box_bottom) {
        zw_draw_line_vertical_dashed(x, y, height, color);
        return;
    }
    if (y < VIEW_CURSOR_BOX_Y) {
        draw_end = end < VIEW_CURSOR_BOX_Y ? end : VIEW_CURSOR_BOX_Y;
        if (draw_end > y) zw_draw_line_vertical_dashed(x, y, (uint32_t)(draw_end - y), color);
    }
    if (end > box_bottom) {
        int start = y > box_bottom ? y : box_bottom;
        zw_draw_line_vertical_dashed(x, start, (uint32_t)(end - start), color);
    }
}

void viewer_draw_cursor_hline(int x, int y, uint32_t width, uint8_t color) {
    int end = x + (int)width;
    int box_right = VIEW_CURSOR_BOX_X + VIEW_CURSOR_BOX_WIDTH;
    int draw_end;

    if (!viewer_clip_cursors || y < VIEW_CURSOR_BOX_Y || y >= VIEW_CURSOR_BOX_Y + (int)viewer_cursor_box_height || end <= VIEW_CURSOR_BOX_X || x >= box_right) {
        zw_draw_line_horizontal_dashed(x, y, width, color);
        return;
    }
    if (x < VIEW_CURSOR_BOX_X) {
        draw_end = end < VIEW_CURSOR_BOX_X ? end : VIEW_CURSOR_BOX_X;
        if (draw_end > x) zw_draw_line_horizontal_dashed(x, y, (uint32_t)(draw_end - x), color);
    }
    if (end > box_right) {
        int start = x > box_right ? x : box_right;
        zw_draw_line_horizontal_dashed(start, y, (uint32_t)(end - start), color);
    }
}


extern const uint8_t rodata_080558FC[];
static const uint8_t viewer_label_t[] = "T:";
static const uint8_t viewer_label_f[] = "F:";
static const uint8_t viewer_label_y1[] = "Y1:";
static const uint8_t viewer_label_y2[] = "Y2:";
static const uint8_t viewer_label_dy[] = "dY:";


static uint32_t viewer_read_u32(const uint8_t *p) {
    uint32_t value;
    memcpy(&value, p, sizeof(value));
    return value;
}


static int16_t viewer_read_i16(const uint8_t *p) {
    int16_t value;
    memcpy(&value, p, sizeof(value));
    return value;
}


static int32_t viewer_mul_div25(int32_t a, int32_t b) {
    int32_t product = (int32_t)((uint32_t)a * (uint32_t)b);
    return product / 25;
}


static void viewer_draw_value64(int64_t value, int x, int y, uint32_t param4, uint32_t format) {
    uint32_t position = ((uint32_t)x & 0xffffu) | (((uint32_t)y & 0xffffu) << 16);
    zw_scope_int_values((uint32_t)value, (int32_t)((uint64_t)value >> 32), position, param4, format, 0u);
}


static void viewer_draw_value32(int32_t value, int x, int y, uint32_t param4, uint32_t format) {
    uint32_t position = ((uint32_t)x & 0xffffu) | (((uint32_t)y & 0xffffu) << 16);
    zw_scope_int_values((uint32_t)value, value < 0 ? -1 : 0, position, param4, format, 0u);
}


static void viewer_draw_x_lines(uint8_t line_color) {
    int16_t pos_a = viewer_read_i16(global_settings + SETTINGS_CURSOR_POSITIONS);
    int16_t pos_b = viewer_read_i16(global_settings + SETTINGS_CURSOR_POSITIONS + 2);

    viewer_draw_cursor_vline((int)pos_a + 160, VIEW_CURSOR_BOX_Y, 200u, line_color);
    viewer_draw_cursor_vline((int)pos_b + 160, VIEW_CURSOR_BOX_Y, 200u, line_color);
}


static void viewer_draw_x_block(int y) {
    int16_t pos_a = viewer_read_i16(global_settings + SETTINGS_CURSOR_POSITIONS);
    int16_t pos_b = viewer_read_i16(global_settings + SETTINGS_CURSOR_POSITIONS + 2);
    int32_t delta_px = (int32_t)pos_a - (int32_t)pos_b;
    int64_t scale;
    int64_t delta;
    int64_t frequency;

    if (delta_px < 0) delta_px = -delta_px;
    if (delta_px == 0) delta_px = 1;
    if (global_settings[0x135] == 0u) scale = (int64_t)((uint64_t)viewer_read_u32(global_settings + 0x14) | ((uint64_t)viewer_read_u32(global_settings + 0x18) << 32));
    else {
        const uint8_t *entry = rodata_080558FC + (uint32_t)global_settings[0x134] * 8u;
        scale = (int64_t)((uint64_t)viewer_read_u32(entry) | ((uint64_t)viewer_read_u32(entry + 4) << 32));
    }
    delta = (int64_t)((uint64_t)scale * (uint64_t)(uint32_t)delta_px) / 25;
    delta = (int64_t)((uint64_t)delta * 1000u);
    frequency = 1000000000000000000LL / delta;
    viewer_draw_value64(delta, 29, y, 13, 0x02000003u);
    viewer_draw_value64(frequency, 29, y + VIEW_CURSOR_ROW_PITCH, 13, 0x01000003u);
    zw_draw_string_small(viewer_label_t, 13, y, 2, 13, 32);
    zw_draw_string_small(viewer_label_f, 13, y + VIEW_CURSOR_ROW_PITCH, 2, 13, 32);
}


static void viewer_draw_y_lines(uint8_t line_color) {
    int16_t pos_a = viewer_read_i16(global_settings + 0x104);
    int16_t pos_b = viewer_read_i16(global_settings + 0x106);

    viewer_draw_cursor_hline(VIEW_CURSOR_BOX_X, 118 - (int)pos_a, 300u, line_color);
    viewer_draw_cursor_hline(VIEW_CURSOR_BOX_X, 118 - (int)pos_b, 300u, line_color);
}


static void viewer_draw_y_block(int y) {
    int16_t pos_a = viewer_read_i16(global_settings + 0x104);
    int16_t pos_b = viewer_read_i16(global_settings + 0x106);
    int32_t max_pos = pos_a > pos_b ? pos_a : pos_b;
    int32_t min_pos = pos_a < pos_b ? pos_a : pos_b;
    int32_t offset;
    int32_t scale;
    uint32_t param4;
    uint32_t format;
    uint8_t probe;
    int32_t value_a;
    int32_t value_b;
    int32_t value_delta;

    if (global_settings[SETTINGS_ACTIVE_CHANNEL] == 0u) {
        offset = (int32_t)viewer_read_u32(global_settings + 0x48);
        scale = (int32_t)viewer_read_u32(global_settings + 0x44);
        param4 = 0x3au;
        probe = global_settings[0x69];
    }
    else {
        offset = (int32_t)viewer_read_u32(global_settings + 0x88);
        scale = (int32_t)viewer_read_u32(global_settings + 0x84);
        param4 = 0x5au;
        probe = global_settings[0xa9];
    }
    format = ((uint32_t)probe << 16) | 0x00000003u;
    value_a = viewer_mul_div25((int32_t)((uint32_t)max_pos - (uint32_t)offset), scale);
    value_b = viewer_mul_div25((int32_t)((uint32_t)min_pos - (uint32_t)offset), scale);
    value_delta = viewer_mul_div25((int32_t)((uint32_t)max_pos - (uint32_t)min_pos), scale);
    viewer_draw_value32(value_a, 37, y, param4, format);
    zw_draw_string_small(viewer_label_y1, 12, y, 3, 13, 32);
    y += VIEW_CURSOR_ROW_PITCH;
    viewer_draw_value32(value_b, 37, y, param4, format);
    zw_draw_string_small(viewer_label_y2, 12, y, 3, 13, 32);
    y += VIEW_CURSOR_ROW_PITCH;
    viewer_draw_value32(value_delta, 37, y, param4, format);
    zw_draw_string_small(viewer_label_dy, 12, y, 3, 13, 32);
}


void viewer_defer_measurement_labels(void) {
}


void viewer_cursor_measurements_window(void) {
    uint8_t x_enabled;
    uint8_t y_enabled;
    uint8_t line_color;
    uint8_t outline_color;
    int rows;
    int box_height;
    int row_y;

    if (global_settings[SETTINGS_CURSOR_MODE] != 0u) zw_scope_cursor_measurements_window();
    else {
        x_enabled = global_settings[SETTINGS_CURSOR_X_ENABLE] != 0u;
        y_enabled = global_settings[SETTINGS_CURSOR_Y_ENABLE] != 0u;
        if (x_enabled || y_enabled) {
            rows = (x_enabled ? 2 : 0) + (y_enabled ? 3 : 0);
            box_height = rows * VIEW_CURSOR_ROW_PITCH + 8;
            viewer_cursor_box_height = (uint32_t)box_height;
            line_color = global_settings[0x112] != 0u ? 3u : 6u;
            outline_color = global_settings[SETTINGS_ACTIVE_CHANNEL] == 0u ? 56u : 88u;
            if (x_enabled) viewer_draw_x_lines(line_color);
            if (y_enabled) viewer_draw_y_lines(line_color);
            zw_draw_rect_filled_indexed(VIEW_CURSOR_BOX_X + 1, VIEW_CURSOR_BOX_Y + 1, VIEW_CURSOR_BOX_WIDTH - 2, (uint32_t)box_height - 2, 0);
            zw_draw_rect_indexed(VIEW_CURSOR_BOX_X, VIEW_CURSOR_BOX_Y, VIEW_CURSOR_BOX_WIDTH, (uint32_t)box_height, outline_color);
            row_y = VIEW_CURSOR_ROW_TOP;
            if (x_enabled) {
                viewer_draw_x_block(row_y);
                row_y += 2 * VIEW_CURSOR_ROW_PITCH;
            }
            if (y_enabled) viewer_draw_y_block(row_y);
        }
    }
    zw_scope_update_measurement_labels();
}


static void viewer_restore_scope_settings(void) {
    memcpy(global_settings, screenshot_saved_settings, SETTINGS_SIZE);
    global_settings[1] = 3;
    global_settings[0x121] = 0;
    global_settings[0xe9] = 0;
    global_settings[0x12e] = 0;
    global_settings[300] = 0;
    global_settings[0x12d] = 0;
}


static void viewer_restore_frame_state(void) {
    uint32_t state_value;
    memcpy(&state_value, screenshot_image_buffer + VIEW_RECORD_STATE_OFFSET, sizeof(state_value));
    screenshot_viewer_copy_state = state_value;
}


static void viewer_stage_settings(void) {
    memcpy(global_settings, viewer_record_settings, SETTINGS_SIZE);
    global_settings[SETTINGS_SYSTEM_STATE] = 3;
    global_settings[0x125] = screenshot_saved_settings[0x125];
    global_settings[0x121] &= 0xfeu;
    global_settings[0x122] = 0;
    global_settings[SETTINGS_CURSOR_MODE] = 0;
    global_settings[SETTINGS_SHIFT_LATCH] = viewer_shift_latched ? 1u : 0u;
    global_settings[0xe6] = 0;
    global_settings[0x12a] = 0;
    global_settings[0x12e] = 0;
    global_settings[300] = 0;
    global_settings[SETTINGS_CURSOR_X_ENABLE] = viewer_cursor_x_enabled;
    global_settings[SETTINGS_CURSOR_Y_ENABLE] = viewer_cursor_y_enabled;
    memcpy(global_settings + SETTINGS_CURSOR_POSITIONS, viewer_cursor_positions, sizeof(viewer_cursor_positions));
}


static void viewer_draw(void) {
    uint32_t previous_view_state = screenshot_viewer_copy_state;

    viewer_stage_settings();
    viewer_restore_frame_state();
    zw_screenshot_copy_fb_to_buffer();
    viewer_clip_cursors = 1;
    zw_scope_ui_refresh(0);
    viewer_clip_cursors = 0;
    if (viewer_measure_menu != 0) zw_scope_menu_Meas(viewer_measure_menu - 1u);
    viewer_draw_counter(viewer_selected_index);
    if (viewer_delete_pending) viewer_draw_delete_prompt();
    st7789_flush_framebuffer_indexed();
    screenshot_viewer_copy_state = previous_view_state;
    viewer_restore_scope_settings();
}


static void viewer_apply_cursor_steps(int cursor_action, int steps) {
    int i;

    viewer_stage_settings();
    for (i = 0; i < steps; i++) zw_cursor_movement_handler(cursor_action);
    memcpy(viewer_cursor_positions, global_settings + SETTINGS_CURSOR_POSITIONS, sizeof(viewer_cursor_positions));
    viewer_restore_scope_settings();
}


static void viewer_redraw_with_cursors(int cursor_action) {
    if (cursor_action != 0) viewer_apply_cursor_steps(cursor_action, 1);
    viewer_draw();
}


static void viewer_toggle_channel_priority(void) {
    if (viewer_record_settings[SETTINGS_CH2_ENABLE] != 1u) return;
    viewer_record_settings[SETTINGS_ACTIVE_CHANNEL] =
        viewer_record_settings[SETTINGS_ACTIVE_CHANNEL] == 0u ? 1u : 0u;
    viewer_redraw_with_cursors(0);
}


static void viewer_schedule_popup_clear(uint32_t delay_ms) {
    viewer_popup_clear_at = HAL_GetTick() + delay_ms;
    viewer_popup_pending = 1;
}


static void viewer_poll_popup(void) {
    if (!viewer_popup_pending || (int32_t)(HAL_GetTick() - viewer_popup_clear_at) < 0) return;
    viewer_popup_pending = 0;
    viewer_draw();
}


static void viewer_poll_delete(void) {
    if (!viewer_delete_pending || (int32_t)(HAL_GetTick() - viewer_delete_until) < 0) return;
    viewer_delete_pending = 0;
    viewer_delete_until = 0;
    viewer_draw();
}


static void viewer_send_record(void) {
    uint32_t fpga_slot;
    uint32_t sequence;
    uint32_t record_index;

    if (serial_protocol_host_connected() == 0u) return;
    if (viewer_record_is_fpga &&
        screenshot_preview_info(screenshot_image_buffer, &fpga_slot, &sequence) != 0u &&
        fpga_save_send_capture(fpga_slot, sequence) != 0u) return;
    for (record_index = 0u; record_index < VIEW_RECORD_SIZE; record_index++) serial_putc(screenshot_image_buffer[record_index]);
}


static int viewer_cursor_action(uint8_t raw_key, uint8_t move_cursor_b) {
    switch (raw_key) {
    case 0x03: return move_cursor_b ? 0x2f : 0x2b;
    case 0x04: return move_cursor_b ? 0x30 : 0x2c;
    case 0x0b: return move_cursor_b ? 0x2d : 0x29;
    case 0x13: return move_cursor_b ? 0x2e : 0x2a;
    default: return 0;
    }
}


static int viewer_is_arrow_key(uint8_t raw_key) {
    return raw_key == 0x03 || raw_key == 0x04 || raw_key == 0x0b || raw_key == 0x13;
}


static int viewer_browser_passthrough(uint8_t event) {
    switch (event) {
    case 0x02:  // OK
    case 0x03:  // Left
    case 0x04:  // Right
    case 0x08:
    case VIEW_SAVE_KEY:
    case 0x18:  // DMM
        return 1;
    default:
        return 0;
    }
}


static int viewer_cursor_action_for_key(uint8_t raw_key) {
    if ((raw_key == 0x03 || raw_key == 0x04) && viewer_cursor_x_edit) return viewer_cursor_action(raw_key, viewer_shift_latched);
    if ((raw_key == 0x0b || raw_key == 0x13) && viewer_cursor_y_edit) return viewer_cursor_action(raw_key, viewer_shift_latched);
    return 0;
}


static void viewer_anchor_cursor_hold(uint8_t raw_key) {
    viewer_repeat_started = HAL_GetTick();
    viewer_last_tick = viewer_repeat_started;
    viewer_applied_units = 0;
    viewer_release_polls = 0;
    viewer_held_key = raw_key;
}


static void viewer_begin_cursor_hold(uint8_t raw_key, int cursor_action) {
    viewer_anchor_cursor_hold(raw_key);
    viewer_apply_cursor_steps(cursor_action, 1);
    viewer_draw();
}


static uint32_t viewer_cursor_speed(uint32_t held_ms) {
    uint32_t elapsed_ms;

    if (held_ms <= VIEW_HOLD_DELAY_MS) return 0;
    elapsed_ms = held_ms - VIEW_HOLD_DELAY_MS;
    if (elapsed_ms <= VIEW_ACCEL_START_MS) return VIEW_SPEED_START;
    elapsed_ms -= VIEW_ACCEL_START_MS;
    if (elapsed_ms >= VIEW_ACCEL_RAMP_MS) return VIEW_SPEED_MAX;
    return VIEW_SPEED_START + (VIEW_SPEED_MAX - VIEW_SPEED_START) * elapsed_ms / VIEW_ACCEL_RAMP_MS;
}


static void viewer_continue_cursor_hold(void) {
    uint32_t now = HAL_GetTick();
    uint32_t delta_ms;
    uint32_t steps;
    int cursor_action;
    int16_t before_positions[4];

    if (viewer_held_key == 0) {
        viewer_release_polls = 0;
        return;
    }
    if (key_raw != viewer_held_key) {
        if (++viewer_release_polls < VIEW_RELEASE_POLLS) return;
        viewer_held_key = 0;
        viewer_release_polls = 0;
        return;
    }
    viewer_release_polls = 0;
    cursor_action = viewer_cursor_action_for_key(viewer_held_key);
    if (cursor_action == 0) {
        viewer_held_key = 0;
        return;
    }
    delta_ms = now - viewer_last_tick;
    if (delta_ms > 250u) delta_ms = 250u;
    viewer_applied_units += viewer_cursor_speed(now - viewer_repeat_started) * delta_ms;
    viewer_last_tick = now;
    steps = viewer_applied_units / VIEW_UNITS_PER_PX;
    if (steps == 0) return;
    if (steps > VIEW_MAX_STEP_PX) steps = VIEW_MAX_STEP_PX;
    viewer_applied_units -= steps * VIEW_UNITS_PER_PX;
    before_positions[0] = viewer_cursor_positions[0];
    before_positions[1] = viewer_cursor_positions[1];
    before_positions[2] = viewer_cursor_positions[2];
    before_positions[3] = viewer_cursor_positions[3];
    viewer_apply_cursor_steps(cursor_action, (int)steps);
    if (before_positions[0] == viewer_cursor_positions[0] &&
        before_positions[1] == viewer_cursor_positions[1] &&
        before_positions[2] == viewer_cursor_positions[2] &&
        before_positions[3] == viewer_cursor_positions[3]) return;
    viewer_draw();
}


static void viewer_measure_menu_action(uint8_t action) {
    uint32_t mask;
    uint32_t offset = viewer_measure_menu == 1 ? SETTINGS_MEAS_CH1_MASK : SETTINGS_MEAS_CH2_MASK;

    memcpy(global_settings, viewer_record_settings, SETTINGS_SIZE);
    global_settings[SETTINGS_SYSTEM_STATE] = 3;
    if (action == 2 && scope_menu_selection == 0x0eu) {
        memcpy(&mask, global_settings + offset, sizeof(mask));
        mask = (mask & 0x7fffu) == 0x7fffu ? 0u : 0x7fffu;
        memcpy(global_settings + offset, &mask, sizeof(mask));
    }
    else if (viewer_measure_menu == 1) zw_scope_ch1_measurements_menu(action);
    else zw_scope_calibration_menu_handler(action);
    memcpy(viewer_record_settings + SETTINGS_MEAS_CH1_MASK, global_settings + SETTINGS_MEAS_CH1_MASK, 4);
    memcpy(viewer_record_settings + SETTINGS_MEAS_CH2_MASK, global_settings + SETTINGS_MEAS_CH2_MASK, 4);
}


static void viewer_measure_menu_toggle(uint8_t page) {
    viewer_measure_menu = viewer_measure_menu == page ? 0 : page;
    viewer_held_key = 0;
    viewer_redraw_with_cursors(0);
}


static void viewer_measure_menu_poll_raw(void) {
    if (!viewer_is_arrow_key(key_raw) && key_raw != 0x02) {
        viewer_held_key = 0;
        return;
    }
    if (key_raw == viewer_held_key) return;
    viewer_held_key = key_raw;
    viewer_measure_menu_action(key_raw);
    viewer_redraw_with_cursors(0);
    viewer_repeat_at = HAL_GetTick() + VIEW_MENU_REPEAT_DELAY_MS;
}


static void viewer_start_held_key(void) {
    int cursor_action;

    if (viewer_measure_menu != 0 || key_raw == 0 || key_raw == viewer_held_key || !viewer_is_arrow_key(key_raw)) return;
    cursor_action = viewer_cursor_action_for_key(key_raw);
    if (cursor_action == 0) return;
    viewer_begin_cursor_hold(key_raw, cursor_action);
}


static void viewer_repeat_held_key(void) {
    if (viewer_measure_menu != 0) {
        if (viewer_held_key == 0 || key_raw != viewer_held_key) {
            viewer_held_key = 0;
            return;
        }
        if (!viewer_is_arrow_key(viewer_held_key) || (int32_t)(HAL_GetTick() - viewer_repeat_at) < 0) return;
        viewer_measure_menu_action(viewer_held_key);
        viewer_redraw_with_cursors(0);
        viewer_repeat_at = HAL_GetTick() + VIEW_MENU_REPEAT_MS;
        return;
    }
    viewer_continue_cursor_hold();
}


static void viewer_set_record_cursor_state(void) {
    memcpy(viewer_record_settings, screenshot_image_buffer + VIEW_SETTINGS_OFFSET, SETTINGS_SIZE);
    viewer_cursor_x_enabled = viewer_record_settings[SETTINGS_CURSOR_X_ENABLE] != 0u;
    viewer_cursor_y_enabled = viewer_record_settings[SETTINGS_CURSOR_Y_ENABLE] != 0u;
    viewer_cursor_x_edit = 0;
    viewer_cursor_y_edit = 0;
    memcpy(viewer_cursor_positions, viewer_record_settings + SETTINGS_CURSOR_POSITIONS, sizeof(viewer_cursor_positions));
}


static int viewer_load_record(uint32_t image_index) {
    uint16_t slot;

    if (image_index >= screenshot_count) return 0;
    memcpy(&slot, screenshot_index_buffer + image_index * sizeof(slot), sizeof(slot));
    if (slot >= VIEW_RECORD_SLOTS) return 0;
    HAL_FLASH_Read_Offset_0x96000(((uint32_t)slot + VIEW_RECORD_SLOT_BASE) * VIEW_RECORD_SIZE, screenshot_image_buffer, VIEW_RECORD_SIZE);
    viewer_record_is_fpga = (slot >= SCREENSHOT_PREVIEW_BASE && screenshot_preview_record(screenshot_image_buffer)) ? 1u : 0u;
    memcpy(scope_render_record_ch1 + 6u, screenshot_image_buffer, VIEW_TRACE_SEGMENT_SIZE);
    memcpy(scope_render_record_ch1 + 0x132u, screenshot_image_buffer + VIEW_TRACE_SEGMENT_SIZE, VIEW_TRACE_SEGMENT_SIZE);
    memcpy(scope_render_record_ch2 + 6u, screenshot_image_buffer + 2u * VIEW_TRACE_SEGMENT_SIZE, VIEW_TRACE_SEGMENT_SIZE);
    memcpy(scope_render_record_ch2 + 0x132u, screenshot_image_buffer + 3u * VIEW_TRACE_SEGMENT_SIZE, VIEW_TRACE_SEGMENT_SIZE);
    memcpy(scope_measurement_array_ch1, screenshot_image_buffer + 0x604u, VIEW_MEASUREMENT_SIZE);
    memcpy(scope_measurement_array_ch2, screenshot_image_buffer + 0x668u, VIEW_MEASUREMENT_SIZE);
    if (viewer_load_state == VIEWER_INACTIVE) viewer_live_menu_selection = scope_menu_selection;
    viewer_selected_index = image_index;
    viewer_selected_record = slot;
    viewer_load_state = VIEWER_ACTIVE;
    viewer_reset_input_state();
    viewer_set_record_cursor_state();
    return 1;
}


static void viewer_save_image(void) {
    uint32_t slot;
    uint32_t new_index = 0u;
    uint32_t i;
    uint16_t entry;

    viewer_stage_settings();
    global_settings[1] = 1u;
    viewer_restore_frame_state();
    slot = screenshot_save_normal(VIEW_SAVE_KEY);
    viewer_restore_scope_settings();
    if (slot == SCREENSHOT_SAVE_FAILED) {
        viewer_schedule_popup_clear(VIEW_POPUP_ERROR_CLEAR_MS);
        viewer_draw();
        return;
    }
    for (i = 0u; i < screenshot_count; i++) {
        memcpy(&entry, screenshot_index_buffer + i * sizeof(entry), sizeof(entry));
        if (entry == slot) {
            new_index = i;
            break;
        }
    }
    viewer_schedule_popup_clear(VIEW_POPUP_CLEAR_MS);
    screenshot_browser_index = new_index;
    if (viewer_load_record(new_index)) {
        viewer_draw();
        viewer_send_record();
    }
}


void app_screenshot_viewer(int image_index) {
    uint16_t slot;

    if (image_index < 0 || (uint32_t)image_index >= screenshot_count) return;
    if (viewer_load_state == VIEWER_ACTIVE && viewer_selected_index == (uint32_t)image_index) {
        memcpy(&slot, screenshot_index_buffer + (uint32_t)image_index * sizeof(slot), sizeof(slot));
        if (viewer_selected_record == slot) return;
    }
    if (!viewer_load_record((uint32_t)image_index)) return;
    viewer_draw();
    viewer_send_record();
}


void screenshot_viewer_poll(void) {
    uint8_t event = keypress_with_short_long_flag;
    uint8_t raw_key = event & 0x7fu;
    uint32_t selected_index;
    uint16_t selected_record;
    int cursor_action;

    if (global_settings[SETTINGS_SYSTEM_STATE] != 3 || screenshot_browser_view_mode != 0 || screenshot_count == 0 || screenshot_browser_index >= screenshot_count) {
        if (viewer_load_state != VIEWER_INACTIVE) scope_menu_selection = viewer_live_menu_selection;
        viewer_load_state = VIEWER_INACTIVE;
        viewer_reset_input_state();
        viewer_popup_pending = 0;
        return;
    }
    viewer_poll_popup();
    viewer_poll_delete();
    selected_index = screenshot_browser_index;
    if (selected_index < screenshot_count) memcpy(&selected_record, screenshot_index_buffer + selected_index * 2u, sizeof(selected_record));
    else selected_record = 0;
    if (viewer_load_state == VIEWER_INACTIVE ||
        viewer_selected_index != selected_index ||
        viewer_selected_record != selected_record) {
        if (viewer_load_state == VIEWER_INACTIVE) viewer_live_menu_selection = scope_menu_selection;
        viewer_selected_index = selected_index;
        viewer_selected_record = selected_record;
        viewer_load_state = VIEWER_RELOAD;
        viewer_reset_input_state();
    }
    if (viewer_load_state == VIEWER_RELOAD) {
        viewer_set_record_cursor_state();
        viewer_load_state = VIEWER_ACTIVE;
    }
    if (viewer_measure_menu != 0) viewer_measure_menu_poll_raw();
    else viewer_start_held_key();
    if (event == 0) {
        viewer_repeat_held_key();
        return;
    }
    if (event == VIEW_SAVE_LONG_EVENT) {
        keypress_with_short_long_flag = 0;
        viewer_held_key = 0;
        viewer_save_image();
        return;
    }
    if (event == VIEW_DELETE_KEY) {
        if (viewer_delete_pending) {
            viewer_delete_pending = 0;
            viewer_delete_until = 0;
            return;
        }
        viewer_delete_pending = 1;
        viewer_delete_until = HAL_GetTick() + VIEW_DELETE_PROMPT_MS;
        keypress_with_short_long_flag = 0;
        viewer_held_key = 0;
        viewer_draw();
        return;
    }
    if (viewer_delete_pending) {
        viewer_delete_pending = 0;
        viewer_delete_until = 0;
        viewer_draw();
    }
    if (event == 0x0c) {
        keypress_with_short_long_flag = 0;
        viewer_shift_latched ^= 1u;
        viewer_held_key = 0;
        viewer_redraw_with_cursors(0);
        return;
    }
    if (event == 0x8c) {
        keypress_with_short_long_flag = 0;
        return;
    }
    if (raw_key == 0x07) {
        keypress_with_short_long_flag = 0;
        viewer_held_key = 0;
        if (event == raw_key && viewer_measure_menu == 0) viewer_toggle_channel_priority();
        return;
    }
    if (raw_key == 0x0a || raw_key == 0x12) {
        keypress_with_short_long_flag = 0;
        if (event == raw_key) viewer_measure_menu_toggle(raw_key == 0x0a ? 1u : 2u);
        return;
    }
    if (viewer_measure_menu != 0) {
        if (raw_key == 0x06) {
            keypress_with_short_long_flag = 0;
            if (event == raw_key) {
                viewer_measure_menu = 0;
                viewer_held_key = 0;
                viewer_redraw_with_cursors(0);
            }
            return;
        }
        if (viewer_is_arrow_key(raw_key) || raw_key == 0x02) {
            keypress_with_short_long_flag = 0;
            return;
        }
        viewer_measure_menu = 0;
        viewer_held_key = 0;
        viewer_redraw_with_cursors(0);
    }
    if (viewer_shift_latched && (raw_key == 0x11 || raw_key == 0x09) && event == raw_key) {
        keypress_with_short_long_flag = 0;
        viewer_shift_latched = 0;
        viewer_held_key = 0;
        if (raw_key == 0x11) {
            viewer_cursor_x_enabled ^= 1u;
            viewer_cursor_x_edit = viewer_cursor_x_enabled;
        }
        else {
            viewer_cursor_y_enabled ^= 1u;
            viewer_cursor_y_edit = viewer_cursor_y_enabled;
        }
        viewer_redraw_with_cursors(0);
        return;
    }
    if (viewer_is_arrow_key(raw_key) && (viewer_cursor_x_edit || viewer_cursor_y_edit)) {
        keypress_with_short_long_flag = 0;
        if (event == raw_key && viewer_held_key != raw_key && key_raw == raw_key) {
            cursor_action = viewer_cursor_action_for_key(raw_key);
            if (cursor_action != 0) viewer_begin_cursor_hold(raw_key, cursor_action);
        }
        else if (viewer_held_key == 0 && key_raw == raw_key) viewer_anchor_cursor_hold(raw_key);
        return;
    }
    if (!viewer_browser_passthrough(event)) {
        keypress_with_short_long_flag = 0;
        global_settings[SETTINGS_SHIFT_LATCH] = 0;
        viewer_shift_latched = 0;
        viewer_held_key = 0;
        return;
    }
    global_settings[SETTINGS_SHIFT_LATCH] = 0;
    viewer_shift_latched = 0;
    if (key_raw == 0) viewer_held_key = 0;
}
