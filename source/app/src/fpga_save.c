#include "fpga_save.h"
#include "fpga_capture.h"
#include "screenshot_store.h"
#include "serial.h"
#include "serial_payload.h"
#include "wm_internal_flash.h"
#include "zw_api.h"

#define STORE_SLOT_COUNT        3u
#define STORE_SLOT_SIZE         0xF000u
#define STORE_HEADER_LEN        64u
#define STORE_CAPTURE_OFFSET    STORE_HEADER_LEN
#define STORE_CAPTURE_CAPACITY  (STORE_SLOT_SIZE - STORE_CAPTURE_OFFSET)
#define STORE_FORMAT_VERSION    1u
#define STORE_COMMIT            0x45564153u
#define STORE_DUMP_OVERHEAD     (128u + 340u + 2u * 100u)
#define STORE_SAVE_WAIT_MS      2000u
#define STORE_RESULT_POPUP_MS   1000u
#define STORE_HDR_VERSION       8u
#define STORE_HDR_HEADER_LEN    12u
#define STORE_HDR_SEQUENCE      16u
#define STORE_HDR_CAPTURE_LEN   20u
#define STORE_HDR_CAPTURE_CRC   24u
#define STORE_HDR_SLOT          28u
#define STORE_HDR_HEADER_CRC    32u
#define STORE_HDR_COMMIT        36u
#define STORE_SAVE_LONG_EVENT   0x8Eu
#define STORE_SYSTEM_STATE      1u
#define STORE_SYSTEM_SCOPE      1u
static const uint32_t store_slot_base[STORE_SLOT_COUNT] = {0x08087000u, 0x080E0000u, 0x080EF000u};
static uint8_t store_sector[INSIDE_FLS_SECTOR_SIZE];
static uint8_t store_save_pending;
static uint32_t store_save_deadline;
typedef struct {
    uint32_t valid;
    uint32_t sequence;
} store_slot_info;


static uint32_t store_get_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}


static uint32_t store_crc32_update(uint32_t crc, const volatile uint8_t *p, uint32_t len) {
    uint32_t i;

    for (i = 0u; i < len; i++) {
        crc = serial_payload_crc32(crc, p[i]);
        if ((i & 0xFFFu) == 0xFFFu) serial_wdt_feed();
    }
    return crc;
}


static uint32_t store_crc32(const volatile uint8_t *p, uint32_t len) {
    return store_crc32_update(0xFFFFFFFFu, p, len) ^ 0xFFFFFFFFu;
}


static const volatile uint8_t *store_flash(uint32_t addr) {
    return (const volatile uint8_t *)(uintptr_t)addr;
}


static uint32_t store_flash_write(uint32_t addr, uint8_t *buf, uint32_t len) {
    return HAL_FLASH_Write(addr - INSIDE_FLS_BASE_ADDR, buf, len) == HAL_OK;
}


static void store_read_header(uint32_t slot, uint8_t *header);


void fpga_save_invalidate(uint32_t slot) {
    uint8_t invalidate[4] = {0u, 0u, 0u, 0u};

    if (slot >= STORE_SLOT_COUNT) return;
    (void)store_flash_write(store_slot_base[slot] + STORE_HDR_COMMIT,
                            invalidate, sizeof(invalidate));
}


uint32_t fpga_save_send_capture(uint32_t slot, uint32_t sequence) {
    uint8_t header[STORE_HEADER_LEN];
    const volatile uint8_t *capture;
    uint32_t capture_len;
    uint32_t i;

    if (slot >= STORE_SLOT_COUNT) return 0u;
    store_read_header(slot, header);
    if (header[0] != (uint8_t)'Z' || header[1] != (uint8_t)'W' ||
        header[2] != (uint8_t)'F' || header[3] != (uint8_t)'C' ||
        header[4] != (uint8_t)'A' || header[5] != (uint8_t)'P') return 0u;
    if (store_get_le32(header + STORE_HDR_VERSION) != STORE_FORMAT_VERSION ||
        store_get_le32(header + STORE_HDR_HEADER_LEN) != STORE_HEADER_LEN ||
        store_get_le32(header + STORE_HDR_SLOT) != slot ||
        store_get_le32(header + STORE_HDR_COMMIT) != STORE_COMMIT ||
        store_get_le32(header + STORE_HDR_SEQUENCE) != sequence ||
        store_get_le32(header + STORE_HDR_HEADER_CRC) != store_crc32(header, STORE_HDR_HEADER_CRC)) return 0u;
    capture_len = store_get_le32(header + STORE_HDR_CAPTURE_LEN);
    if (capture_len <= STORE_DUMP_OVERHEAD || capture_len > STORE_CAPTURE_CAPACITY) return 0u;
    capture = store_flash(store_slot_base[slot] + STORE_CAPTURE_OFFSET);
    for (i = 0u; i < capture_len; i++) {
        serial_putc(capture[i]);
        if ((i & 0xFFFu) == 0xFFFu) serial_wdt_feed();
    }
    return 1u;
}


static void store_read_header(uint32_t slot, uint8_t *header) {
    const volatile uint8_t *src = store_flash(store_slot_base[slot]);
    uint32_t i;

    for (i = 0u; i < STORE_HEADER_LEN; i++) header[i] = src[i];
}


static void store_build_header(uint8_t *header, uint32_t slot, uint32_t sequence, uint32_t capture_len, uint32_t capture_crc) {
    uint32_t i;
    uint32_t crc;

    for (i = 0u; i < STORE_HEADER_LEN; i++) header[i] = 0xFFu;
    header[0] = (uint8_t)'Z';
    header[1] = (uint8_t)'W';
    header[2] = (uint8_t)'F';
    header[3] = (uint8_t)'C';
    header[4] = (uint8_t)'A';
    header[5] = (uint8_t)'P';
    header[6] = 0u;
    header[7] = 0u;
    serial_payload_put_le32(header + STORE_HDR_VERSION, STORE_FORMAT_VERSION);
    serial_payload_put_le32(header + STORE_HDR_HEADER_LEN, STORE_HEADER_LEN);
    serial_payload_put_le32(header + STORE_HDR_SEQUENCE, sequence);
    serial_payload_put_le32(header + STORE_HDR_CAPTURE_LEN, capture_len);
    serial_payload_put_le32(header + STORE_HDR_CAPTURE_CRC, capture_crc);
    serial_payload_put_le32(header + STORE_HDR_SLOT, slot);
    crc = store_crc32(header, STORE_HDR_HEADER_CRC);
    serial_payload_put_le32(header + STORE_HDR_HEADER_CRC, crc);
    serial_payload_put_le32(header + STORE_HDR_COMMIT, STORE_COMMIT);
}


static uint32_t store_slot_valid(uint32_t slot, uint32_t *sequence) {
    uint8_t header[STORE_HEADER_LEN];
    const volatile uint8_t *capture;
    uint32_t capture_len;
    uint32_t capture_crc;
    uint32_t i;

    store_read_header(slot, header);
    if (header[0] != (uint8_t)'Z' || header[1] != (uint8_t)'W' ||
        header[2] != (uint8_t)'F' || header[3] != (uint8_t)'C' ||
        header[4] != (uint8_t)'A' || header[5] != (uint8_t)'P' ||
        header[6] != 0u || header[7] != 0u) return 0u;
    if (store_get_le32(header + STORE_HDR_VERSION) != STORE_FORMAT_VERSION ||
        store_get_le32(header + STORE_HDR_HEADER_LEN) != STORE_HEADER_LEN ||
        store_get_le32(header + STORE_HDR_SLOT) != slot ||
        store_get_le32(header + STORE_HDR_COMMIT) != STORE_COMMIT ||
        store_get_le32(header + STORE_HDR_HEADER_CRC) != store_crc32(header, STORE_HDR_HEADER_CRC)) return 0u;
    for (i = 40u; i < STORE_HEADER_LEN; i++) if (header[i] != 0xFFu) return 0u;
    *sequence = store_get_le32(header + STORE_HDR_SEQUENCE);
    capture_len = store_get_le32(header + STORE_HDR_CAPTURE_LEN);
    if (*sequence == 0u || capture_len <= STORE_DUMP_OVERHEAD || capture_len > STORE_CAPTURE_CAPACITY) return 0u;
    capture = store_flash(store_slot_base[slot] + STORE_CAPTURE_OFFSET);
    capture_crc = store_crc32(capture, capture_len);
    if (capture_crc != store_get_le32(header + STORE_HDR_CAPTURE_CRC)) return 0u;
    return 1u;
}


static uint32_t store_sequence_older(uint32_t a, uint32_t b) {
    return (int32_t)(a - b) < 0;
}


static uint32_t store_select_slot(uint32_t *sequence) {
    store_slot_info slots[STORE_SLOT_COUNT];
    uint32_t newest = 0u;
    uint32_t target = STORE_SLOT_COUNT;
    uint32_t i;

    for (i = 0u; i < STORE_SLOT_COUNT; i++) {
        slots[i].sequence = 0u;
        slots[i].valid = store_slot_valid(i, &slots[i].sequence);
        if (slots[i].valid == 0u && target == STORE_SLOT_COUNT) target = i;
        if (slots[i].valid != 0u &&
            (newest == 0u || store_sequence_older(newest, slots[i].sequence))) newest = slots[i].sequence;
    }
    if (target == STORE_SLOT_COUNT) {
        target = 0u;
        for (i = 1u; i < STORE_SLOT_COUNT; i++) if (store_sequence_older(slots[i].sequence, slots[target].sequence)) target = i;
    }
    *sequence = newest + 1u;
    if (*sequence == 0u) *sequence = 1u;
    return target;
}


static uint32_t store_save(uint32_t *saved_slot, uint32_t *saved_sequence) {
    uint8_t header[STORE_HEADER_LEN];
    uint8_t invalidate[4] = {0u, 0u, 0u, 0u};
    uint32_t capture_len;
    uint32_t capture_crc;
    uint32_t sequence;
    uint32_t slot;
    uint32_t base;
    uint32_t written;
    uint32_t crc;

    fpga_capture_prepare();
    capture_len = fpga_capture_total();
    if (capture_len <= STORE_DUMP_OVERHEAD) return 1u;
    if (capture_len > STORE_CAPTURE_CAPACITY) return 2u;
    slot = store_select_slot(&sequence);
    base = store_slot_base[slot];
    if (store_flash_write(base + STORE_HDR_COMMIT, invalidate, sizeof(invalidate)) == 0u) return 3u;
    fpga_capture_start();
    written = 0u;
    crc = 0xFFFFFFFFu;
    while (written < capture_len) {
        uint32_t addr = base + STORE_CAPTURE_OFFSET + written;
        uint32_t len = INSIDE_FLS_SECTOR_SIZE - (addr & (INSIDE_FLS_SECTOR_SIZE - 1u));
        if (len > capture_len - written) len = capture_len - written;
        fpga_capture_read(store_sector, len);
        crc = store_crc32_update(crc, store_sector, len);
        if (store_flash_write(addr, store_sector, len) == 0u) return 3u;
        written += len;
        serial_wdt_feed();
    }
    capture_crc = crc ^ 0xFFFFFFFFu;
    store_build_header(header, slot, sequence, capture_len, capture_crc);
    if (store_flash_write(base, header, STORE_HEADER_LEN) == 0u) return 3u;
    if (store_slot_valid(slot, &sequence) == 0u) return 3u;
    *saved_slot = slot;
    *saved_sequence = sequence;
    return 0u;
}


static void store_draw_result(uint32_t result) {
    static const uint8_t no_data[] = "No FPGA data";
    static const uint8_t too_large[] = "FPGA too large";
    static const uint8_t failed[] = "FPGA save failed";
    static const uint8_t busy[] = "Scope busy";
    static const uint8_t saved[] = "Saved FPGA";
    const uint8_t *text;
    uint32_t len;

    if (result == 0u) {
        text = saved;
        len = sizeof(saved) - 1u;
    }
    else if (result == 1u) {
        text = no_data;
        len = sizeof(no_data) - 1u;
    }
    else if (result == 2u) {
        text = too_large;
        len = sizeof(too_large) - 1u;
    }
    else if (result == 4u) {
        text = busy;
        len = sizeof(busy) - 1u;
    }
    else {
        text = failed;
        len = sizeof(failed) - 1u;
    }
    zw_draw_popup_message(text, len, STORE_RESULT_POPUP_MS, 0u, 3u);
}


static void store_finish_save(void) {
    uint32_t slot = 0u;
    uint32_t sequence = 0u;
    uint32_t result;

    if (fpga_capture_busy() != 0u) result = 4u;
    else result = store_save(&slot, &sequence);
    if (result == 0u) (void)screenshot_save_preview(slot, sequence);
    store_draw_result(result);
}


void fpga_save_poll(void) {
    if (store_save_pending != 0u) {
        if (fpga_capture_busy() != 0u && (int32_t)(store_save_deadline - HAL_GetTick()) > 0) return;
        store_save_pending = 0u;
        store_finish_save();
        return;
    }
    if (keypress_with_short_long_flag != STORE_SAVE_LONG_EVENT || global_settings[STORE_SYSTEM_STATE] != STORE_SYSTEM_SCOPE) return;
    keypress_with_short_long_flag = 0u;
    if (fpga_capture_busy() != 0u) {
        store_save_pending = 1u;
        store_save_deadline = HAL_GetTick() + STORE_SAVE_WAIT_MS;
        return;
    }
    store_finish_save();
}
