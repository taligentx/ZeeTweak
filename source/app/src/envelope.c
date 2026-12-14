#include "envelope.h"
#include "serial_payload.h"
#include "serial.h"
#include "zw_api.h"

#define ENV_RENDER_MIN_OFF 6u
#define ENV_RENDER_MAX_OFF 306u

#define ENV_GS_CH2_ENABLED 0x02u
#define ENV_GS_SCAN_MODE   0xDCu
#define ENV_GS_ROLL_ENABLE 0xDDu
#define ENV_GS_ZOOM_MODE   0x135u

#define ENV_HDR_MAGIC      0u
#define ENV_HDR_VERSION    8u
#define ENV_HDR_FLAGS      12u
#define ENV_HDR_COLUMNS    16u
#define ENV_HDR_STATE_LEN  20u
#define ENV_HDR_TICK_MS    24u
#define ENV_HDR_CRC32      28u

#define ENV_MAX_TRACE_LEN  (4u * ENVELOPE_COLUMNS)
#define ENV_MAX_TOTAL_LEN  (ENVELOPE_HEADER_LEN + ENV_MAX_TRACE_LEN + ENVELOPE_STATE_LEN)
#define ENV_SETTINGS       ((const volatile uint8_t *)global_settings)

static uint8_t env_buf[ENV_MAX_TOTAL_LEN];
static uint32_t env_total_bytes;
static uint32_t env_offset;

static void env_copy(uint8_t *dst, const volatile uint8_t *src, uint32_t n) {
    while (n-- != 0u)
        *dst++ = *src++;
}

static uint32_t env_crc32(const uint8_t *p, uint32_t n) {
    uint32_t crc = 0xFFFFFFFFu;

    while (n-- != 0u)
        crc = serial_payload_crc32(crc, *p++);
    return crc ^ 0xFFFFFFFFu;
}

void envelope_prepare(void) {
    uint32_t flags = 0u;
    uint32_t ch2;
    uint32_t pos = ENVELOPE_HEADER_LEN;
    uint32_t state_off;
    uint32_t payload_len;
    uint32_t tick_ms;
    uint32_t i;

    serial_wdt_feed();
    tick_ms = HAL_GetTick();

    ch2 = (ENV_SETTINGS[ENV_GS_CH2_ENABLED] != 0u) ? 1u : 0u;

    env_copy(env_buf + pos, scope_render_record_ch1 + ENV_RENDER_MIN_OFF, ENVELOPE_COLUMNS);
    pos += ENVELOPE_COLUMNS;
    env_copy(env_buf + pos, scope_render_record_ch1 + ENV_RENDER_MAX_OFF, ENVELOPE_COLUMNS);
    pos += ENVELOPE_COLUMNS;

    if (ch2 != 0u) {
        flags |= ENVELOPE_FLAG_CH2;
        env_copy(env_buf + pos, scope_render_record_ch2 + ENV_RENDER_MIN_OFF, ENVELOPE_COLUMNS);
        pos += ENVELOPE_COLUMNS;
        env_copy(env_buf + pos, scope_render_record_ch2 + ENV_RENDER_MAX_OFF, ENVELOPE_COLUMNS);
        pos += ENVELOPE_COLUMNS;
    }

    state_off = pos;
    env_copy(env_buf + pos, ENV_SETTINGS, ENVELOPE_SETTINGS_LEN);
    pos += ENVELOPE_SETTINGS_LEN;
    env_copy(env_buf + pos, scope_measurement_array_ch1, ENVELOPE_MEAS_LEN);
    pos += ENVELOPE_MEAS_LEN;
    env_copy(env_buf + pos, scope_measurement_array_ch2, ENVELOPE_MEAS_LEN);
    pos += ENVELOPE_MEAS_LEN;

    if (env_buf[state_off + ENV_GS_SCAN_MODE] != 0u &&
        env_buf[state_off + ENV_GS_ROLL_ENABLE] == 0u)
        flags |= ENVELOPE_FLAG_BUSY;
    if (env_buf[state_off + ENV_GS_ROLL_ENABLE] != 0u)
        flags |= ENVELOPE_FLAG_ROLL;
    if (env_buf[state_off + ENV_GS_ZOOM_MODE] != 0u)
        flags |= ENVELOPE_FLAG_ZOOM;

    payload_len = pos - ENVELOPE_HEADER_LEN;
    env_total_bytes = pos;

    for (i = 0u; i < ENVELOPE_HEADER_LEN; i++)
        env_buf[i] = 0u;
    env_buf[ENV_HDR_MAGIC + 0u] = (uint8_t)'Z';
    env_buf[ENV_HDR_MAGIC + 1u] = (uint8_t)'W';
    env_buf[ENV_HDR_MAGIC + 2u] = (uint8_t)'E';
    env_buf[ENV_HDR_MAGIC + 3u] = (uint8_t)'N';
    env_buf[ENV_HDR_MAGIC + 4u] = (uint8_t)'V';

    serial_payload_put_le32(env_buf + ENV_HDR_VERSION, ENVELOPE_VERSION);
    serial_payload_put_le32(env_buf + ENV_HDR_FLAGS, flags);
    serial_payload_put_le32(env_buf + ENV_HDR_COLUMNS, ENVELOPE_COLUMNS);
    serial_payload_put_le32(env_buf + ENV_HDR_STATE_LEN, ENVELOPE_STATE_LEN);
    serial_payload_put_le32(env_buf + ENV_HDR_TICK_MS, tick_ms);
    serial_payload_put_le32(env_buf + ENV_HDR_CRC32,
                       env_crc32(env_buf + ENVELOPE_HEADER_LEN, payload_len));
}

uint32_t envelope_total(void) {
    return env_total_bytes;
}

void envelope_start(void) {
    env_offset = 0u;
}

void envelope_read(uint8_t *dst, uint32_t len) {
    while (len-- != 0u) {
        if (env_offset < env_total_bytes) {
            *dst++ = env_buf[env_offset];
            env_offset++;
        } else {
            *dst++ = 0u;
        }
    }
}
