#include "screenshot_store.h"
#include "fpga_save.h"
#include "serial.h"
#include "serial_payload.h"
#include "wm_internal_flash.h"
#include "zw_api.h"
#include <string.h>

#define SCREENSHOT_INDEX_OFFSET     0x29000u
#define SCREENSHOT_INDEX_SIZE       0x88u
#define SCREENSHOT_SLOT_BIAS        0x54u
#define SCREENSHOT_TRACE_LEN        300u
#define SCREENSHOT_SETTINGS_OFF     0x4b0u
#define SCREENSHOT_SETTINGS_LEN     340u
#define SCREENSHOT_MEAS_OFF         0x604u
#define SCREENSHOT_MEAS_LEN         100u
#define SCREENSHOT_STATE_OFF        0x6ccu
#define SCREENSHOT_PREVIEW_TAG_LEN  20u
#define SCREENSHOT_PREVIEW_VERSION  1u
#define SCREENSHOT_INDEX_ENTRIES    63u
#define SCREENSHOT_INDEX_NONE       0xFFFFFFFFu
typedef struct {
    uint16_t slot;
    uint32_t fpga_slot;
    uint32_t sequence;
} preview_entry;
static const uint8_t preview_magic[4] = {'Z', 'W', 'F', 'P'};


static uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}


static uint32_t flash_offset(uint32_t slot) {
    return (slot + SCREENSHOT_SLOT_BIAS) * SCREENSHOT_RECORD_SIZE;
}


static uint32_t preview_crc(const uint8_t *tag) {
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t i;

    for (i = 0u; i < 16u; i++) crc = serial_payload_crc32(crc, tag[i]);
    return crc ^ 0xFFFFFFFFu;
}


static uint32_t preview_tag_valid(const uint8_t *tag, uint32_t slot, uint32_t *fpga_slot, uint32_t *sequence) {
    uint32_t fslot;
    uint32_t seq;

    if (tag[0] != preview_magic[0] || tag[1] != preview_magic[1] || tag[2] != preview_magic[2] || tag[3] != preview_magic[3]) return 0u;
    if (get_le32(tag + 4u) != SCREENSHOT_PREVIEW_VERSION) return 0u;
    fslot = get_le32(tag + 8u);
    if (fslot >= SCREENSHOT_PREVIEW_SLOTS) return 0u;
    if (slot != SCREENSHOT_INDEX_NONE && slot != SCREENSHOT_PREVIEW_BASE + fslot) return 0u;
    seq = get_le32(tag + 12u);
    if (seq == 0u) return 0u;
    if (get_le32(tag + 16u) != preview_crc(tag)) return 0u;
    if (fpga_slot != 0) *fpga_slot = fslot;
    if (sequence != 0) *sequence = seq;
    return 1u;
}


static uint32_t preview_slot_info(uint32_t slot, uint32_t *fpga_slot, uint32_t *sequence) {
    uint8_t tag[SCREENSHOT_PREVIEW_TAG_LEN];

    if (slot < SCREENSHOT_PREVIEW_BASE || slot >= SCREENSHOT_PREVIEW_BASE + SCREENSHOT_PREVIEW_SLOTS) return 0u;
    HAL_FLASH_Read_Offset_0x96000(flash_offset(slot) + SCREENSHOT_PREVIEW_TAG_OFF, tag, sizeof(tag));
    return preview_tag_valid(tag, slot, fpga_slot, sequence);
}


uint32_t screenshot_preview_record(const uint8_t *record) {
    return preview_tag_valid(record + SCREENSHOT_PREVIEW_TAG_OFF, SCREENSHOT_INDEX_NONE, 0, 0);
}


uint32_t screenshot_preview_info(const uint8_t *record, uint32_t *fpga_slot, uint32_t *sequence) {
    return preview_tag_valid(record + SCREENSHOT_PREVIEW_TAG_OFF, SCREENSHOT_INDEX_NONE, fpga_slot, sequence);
}


static void preview_write_tag(uint8_t *record, uint32_t fpga_slot, uint32_t sequence) {
    uint8_t *tag = record + SCREENSHOT_PREVIEW_TAG_OFF;

    memcpy(tag, preview_magic, sizeof(preview_magic));
    serial_payload_put_le32(tag + 4u, SCREENSHOT_PREVIEW_VERSION);
    serial_payload_put_le32(tag + 8u, fpga_slot);
    serial_payload_put_le32(tag + 12u, sequence);
    serial_payload_put_le32(tag + 16u, preview_crc(tag));
}


static void build_record(uint32_t fpga_slot, uint32_t sequence) {
    uint8_t *buf = screenshot_image_buffer;
    uint32_t state;

    memset(buf, 0, SCREENSHOT_RECORD_SIZE);
    memcpy(buf, scope_render_record_ch1 + 6u, SCREENSHOT_TRACE_LEN);
    memcpy(buf + SCREENSHOT_TRACE_LEN, scope_render_record_ch1 + 0x132u, SCREENSHOT_TRACE_LEN);
    memcpy(buf + 2u * SCREENSHOT_TRACE_LEN, scope_render_record_ch2 + 6u, SCREENSHOT_TRACE_LEN);
    memcpy(buf + 3u * SCREENSHOT_TRACE_LEN, scope_render_record_ch2 + 0x132u, SCREENSHOT_TRACE_LEN);
    memcpy(buf + SCREENSHOT_SETTINGS_OFF, global_settings, SCREENSHOT_SETTINGS_LEN);
    memcpy(buf + SCREENSHOT_MEAS_OFF, scope_measurement_array_ch1, SCREENSHOT_MEAS_LEN);
    memcpy(buf + SCREENSHOT_MEAS_OFF + SCREENSHOT_MEAS_LEN, scope_measurement_array_ch2, SCREENSHOT_MEAS_LEN);
    state = screenshot_viewer_copy_state;
    memcpy(buf + SCREENSHOT_STATE_OFF, &state, sizeof(state));
    if (fpga_slot < SCREENSHOT_PREVIEW_SLOTS) preview_write_tag(buf, fpga_slot, sequence);
}


static uint32_t write_record(uint32_t slot) {
    serial_wdt_feed();
    return HAL_FLASH_Write_Offset_0x96000(flash_offset(slot), screenshot_image_buffer, SCREENSHOT_RECORD_SIZE) == HAL_OK;
}


static uint32_t write_index(void) {
    serial_wdt_feed();
    return HAL_FLASH_Write_Offset_0x96000(SCREENSHOT_INDEX_OFFSET, screenshot_index_buffer, SCREENSHOT_INDEX_SIZE) == HAL_OK;
}


static uint16_t index_slot(uint32_t index) {
    uint16_t slot;

    memcpy(&slot, screenshot_index_buffer + index * sizeof(slot), sizeof(slot));
    return slot;
}


static void set_index_slot(uint32_t index, uint16_t slot) {
    memcpy(screenshot_index_buffer + index * sizeof(slot), &slot, sizeof(slot));
}


static void sort_previews(preview_entry *previews, uint32_t count) {
    uint32_t i;
    uint32_t j;

    for (i = 1u; i < count; i++) {
        preview_entry key = previews[i];
        j = i;
        while (j > 0u && (int32_t)(previews[j - 1u].sequence - key.sequence) < 0) {
            previews[j] = previews[j - 1u];
            j--;
        }
        previews[j] = key;
    }
}


static uint32_t collect_previews(preview_entry *previews, uint32_t max) {
    uint32_t count = screenshot_count;
    uint32_t i;
    uint32_t j;
    uint32_t n = 0u;
    uint32_t fslot;
    uint32_t sequence;
    uint32_t found;
    uint16_t slot;

    if (count > SCREENSHOT_INDEX_ENTRIES) count = SCREENSHOT_INDEX_ENTRIES;
    for (i = 0u; i < count; i++) {
        slot = index_slot(i);
        if (slot < SCREENSHOT_PREVIEW_BASE || slot >= SCREENSHOT_PREVIEW_BASE + SCREENSHOT_PREVIEW_SLOTS) continue;
        if (preview_slot_info(slot, &fslot, &sequence) == 0u) continue;
        found = 0u;
        for (j = 0u; j < n; j++) {
            if (previews[j].fpga_slot == fslot) {
                if ((int32_t)(sequence - previews[j].sequence) > 0) {
                    previews[j].slot = slot;
                    previews[j].sequence = sequence;
                }
                found = 1u;
                break;
            }
        }
        if (found == 0u && n < max) {
            previews[n].slot = slot;
            previews[n].fpga_slot = fslot;
            previews[n].sequence = sequence;
            n++;
        }
    }
    sort_previews(previews, n);
    return n;
}


static uint32_t collect_normals(uint16_t *normals, uint32_t max) {
    uint8_t used[SCREENSHOT_NORMAL_SLOTS];
    uint32_t count = screenshot_count;
    uint32_t i;
    uint32_t n = 0u;
    uint16_t slot;

    memset(used, 0, sizeof(used));
    if (count > SCREENSHOT_INDEX_ENTRIES) count = SCREENSHOT_INDEX_ENTRIES;
    for (i = 0u; i < count; i++) {
        slot = index_slot(i);
        if (slot >= SCREENSHOT_NORMAL_SLOTS) continue;
        if (used[slot] != 0u) continue;
        used[slot] = 1u;
        if (n < max) normals[n++] = slot;
    }
    return n;
}


static uint32_t index_matches(const preview_entry *previews, uint32_t preview_count, const uint16_t *normals, uint32_t normal_count) {
    uint32_t i;
    uint32_t total = preview_count + normal_count;

    if (total > SCREENSHOT_INDEX_ENTRIES) return 0u;
    if (screenshot_count != total) return 0u;
    for (i = 0u; i < preview_count; i++) if (index_slot(i) != previews[i].slot) return 0u;
    for (i = 0u; i < normal_count; i++) if (index_slot(preview_count + i) != normals[i]) return 0u;
    return 1u;
}


static void rebuild_index(const preview_entry *previews, uint32_t preview_count, const uint16_t *normals, uint32_t normal_count) {
    uint32_t out = 0u;
    uint32_t i;

    for (i = 0u; i < preview_count && out < SCREENSHOT_INDEX_ENTRIES; i++) set_index_slot(out++, previews[i].slot);
    for (i = 0u; i < normal_count && out < SCREENSHOT_INDEX_ENTRIES; i++) set_index_slot(out++, normals[i]);
    screenshot_count = out;
}


static void pin_index(void) {
    preview_entry previews[SCREENSHOT_PREVIEW_SLOTS];
    uint16_t normals[SCREENSHOT_NORMAL_SLOTS];
    uint32_t preview_count;
    uint32_t normal_count;

    preview_count = collect_previews(previews, SCREENSHOT_PREVIEW_SLOTS);
    normal_count = collect_normals(normals, SCREENSHOT_NORMAL_SLOTS);
    if (index_matches(previews, preview_count, normals, normal_count) == 0u) {
        rebuild_index(previews, preview_count, normals, normal_count);
        write_index();
    }
    if (screenshot_count == 0u || screenshot_browser_index >= screenshot_count) screenshot_browser_index = 0u;
}


void screenshot_preview_poll(void) {
    static uint32_t last_count = 0xFFFFFFFFu;
    static uint32_t last_top = 0xFFFFFFFFu;
    uint32_t count = screenshot_count;
    uint16_t top = 0u;

    if (count != 0u) memcpy(&top, screenshot_index_buffer, sizeof(top));
    if (count == last_count && (uint32_t)top == last_top) return;
    if (global_settings[1] == 3u) return;
    pin_index();
    last_count = screenshot_count;
    last_top = 0u;
    if (last_count != 0u) {
        memcpy(&top, screenshot_index_buffer, sizeof(top));
        last_top = top;
    }
}


uint32_t screenshot_save_normal(int key) {
    preview_entry previews[SCREENSHOT_PREVIEW_SLOTS];
    uint16_t normals[SCREENSHOT_NORMAL_SLOTS];
    uint16_t result_normals[SCREENSHOT_NORMAL_SLOTS];
    uint8_t used[SCREENSHOT_NORMAL_SLOTS];
    uint32_t preview_count;
    uint32_t normal_count;
    uint32_t result_count = 0u;
    uint32_t target = SCREENSHOT_NORMAL_SLOTS;
    uint32_t i;
    uint16_t slot;

    if (key != 0x0e) return SCREENSHOT_SAVE_FAILED;
    if (global_settings[1] != 1u || global_settings[0xe9] != 0u || global_settings[0x135] != 0u) {
        zw_screenshot_save(key);
        return SCREENSHOT_SAVE_FAILED;
    }
    preview_count = collect_previews(previews, SCREENSHOT_PREVIEW_SLOTS);
    normal_count = collect_normals(normals, SCREENSHOT_NORMAL_SLOTS);
    memset(used, 0, sizeof(used));
    for (i = 0u; i < normal_count; i++) used[normals[i]] = 1u;
    for (i = 0u; i < SCREENSHOT_NORMAL_SLOTS; i++) {
        if (used[i] == 0u) {
            target = i;
            break;
        }
    }
    if (target == SCREENSHOT_NORMAL_SLOTS) {
        if (normal_count == 0u) target = 0u;
        else target = normals[normal_count - 1u];
    }
    build_record(SCREENSHOT_INDEX_NONE, 0u);
    if (write_record(target) == 0u) {
        static const uint8_t failed[] = "Save failed";
        zw_draw_popup_message(failed, sizeof(failed) - 1u, 1000u, 0u, 3u);
        return SCREENSHOT_SAVE_FAILED;
    }
    result_normals[result_count++] = (uint16_t)target;
    for (i = 0u; i < normal_count && result_count < SCREENSHOT_NORMAL_SLOTS; i++) {
        slot = normals[i];
        if (slot == target) continue;
        result_normals[result_count++] = slot;
    }
    rebuild_index(previews, preview_count, result_normals, result_count);
    write_index();
    {
        static const uint8_t saved[] = "Saved";
        zw_draw_popup_message(saved, sizeof(saved) - 1u, 1000u, 0u, 3u);
    }
    return target;
}


uint32_t screenshot_save_preview(uint32_t fpga_slot, uint32_t sequence) {
    preview_entry previews[SCREENSHOT_PREVIEW_SLOTS];
    uint16_t normals[SCREENSHOT_NORMAL_SLOTS];
    uint32_t preview_count;
    uint32_t normal_count;
    uint32_t i;
    uint32_t found;
    uint32_t target;

    if (fpga_slot >= SCREENSHOT_PREVIEW_SLOTS || sequence == 0u) return 0u;
    if (global_settings[1] != 1u || global_settings[0xe9] != 0u || global_settings[0x135] != 0u) return 0u;
    target = SCREENSHOT_PREVIEW_BASE + fpga_slot;
    build_record(fpga_slot, sequence);
    if (write_record(target) == 0u) return 0u;
    preview_count = collect_previews(previews, SCREENSHOT_PREVIEW_SLOTS);
    found = 0u;
    for (i = 0u; i < preview_count; i++) {
        if (previews[i].fpga_slot == fpga_slot) {
            previews[i].slot = (uint16_t)target;
            previews[i].sequence = sequence;
            found = 1u;
            break;
        }
    }
    if (found == 0u && preview_count < SCREENSHOT_PREVIEW_SLOTS) {
        previews[preview_count].slot = (uint16_t)target;
        previews[preview_count].fpga_slot = fpga_slot;
        previews[preview_count].sequence = sequence;
        preview_count++;
    }
    sort_previews(previews, preview_count);
    normal_count = collect_normals(normals, SCREENSHOT_NORMAL_SLOTS);
    rebuild_index(previews, preview_count, normals, normal_count);
    write_index();
    return 1u;
}


void app_screenshot_save(int key) {
    (void)screenshot_save_normal(key);
}


void app_screenshot_delete(uint8_t *list, uint32_t index) {
    uint16_t slot;
    uint32_t fpga_slot;

    if (list != 0 && index < screenshot_count) {
        memcpy(&slot, list + index * sizeof(slot), sizeof(slot));
        if (preview_slot_info(slot, &fpga_slot, 0) != 0u) fpga_save_invalidate(fpga_slot);
    }
    zw_screenshot_delete_handler(list, index);
}
