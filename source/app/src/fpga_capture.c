#include "fpga_capture.h"
#include "serial_payload.h"
#include "serial_frame.h"
#include "serial.h"
#include "zw_api.h"

#define FPGA_CAPTURE_VERSION     5u
#define FPGA_CAPTURE_HEADER_LEN  128u
#define FPGA_CAPTURE_FLAG_CH2    0x00000001u
#define FPGA_CAPTURE_FLAG_BUSY   0x00000002u
#define FPGA_CAPTURE_FLAG_FULL   0x00000004u
#define FPGA_CAPTURE_PAD         0x1Au
#define FPGA_CAPTURE_CHUNK       3000u
#define FPGA_CAPTURE_SAMPLES_MAX 60000u
#define FPGA_CAPTURE_DIVISIONS   12u
#define GS_CH2_ENABLED      0x02u
#define GS_RECORD_LEN       0x04u
#define GS_RING_LEN         0x0Cu
#define GS_TIMEBASE_NS_L    0x14u
#define GS_TIMEBASE_NS_H    0x18u
#define GS_WIN_ADDR_MS      0x30u
#define GS_CURSOR           0x3Cu
#define GS_SAMPLE_RATE_L    0xC0u
#define GS_PRE_DEPTH        0xC8u
#define GS_SCAN_MODE        0xDCu
#define GS_ROLL_ENABLE      0xDDu
#define FPGA_CAPTURE_SETTINGS_LEN  0x154u
#define FPGA_CAPTURE_MEAS_LEN      100u
#define FPGA_CAPTURE_STATE_LEN     (FPGA_CAPTURE_SETTINGS_LEN + 2u * FPGA_CAPTURE_MEAS_LEN)
#define FPGA_CAPTURE_SETTINGS ((const volatile uint8_t *)global_settings)
#define FPGA_CAPTURE_CODEC_BLOCK       1000u
#define FPGA_CAPTURE_CODEC_BLOCKS_MAX  60u
#define FPGA_CAPTURE_CODEC_RAW         0u
#define FPGA_CAPTURE_CODEC_DELTA       1u
#define FPGA_CAPTURE_CODEC_ESCAPE      15u
typedef struct {
    uint32_t samples;
    uint32_t blocks;
    uint32_t encoded_len;
    uint32_t in_block;
    uint32_t block_bits;
    uint32_t block_samples;
    uint8_t prev;
    uint8_t mode[FPGA_CAPTURE_CODEC_BLOCKS_MAX];
} fpga_capture_codec_plan;


static uint32_t codec_zigzag(int32_t d) {
    return ((uint32_t)d << 1) ^ (uint32_t)(d >> 31);
}


static void fpga_capture_codec_plan_init(fpga_capture_codec_plan *p, uint32_t samples) {
    uint32_t i;

    p->samples = samples;
    p->blocks = 0u;
    p->encoded_len = 0u;
    p->in_block = 0u;
    p->block_bits = 0u;
    p->block_samples = (samples > FPGA_CAPTURE_CODEC_BLOCK) ? FPGA_CAPTURE_CODEC_BLOCK : samples;
    p->prev = 0u;
    for (i = 0u; i < FPGA_CAPTURE_CODEC_BLOCKS_MAX; i++) p->mode[i] = FPGA_CAPTURE_CODEC_RAW;
}


static void fpga_capture_codec_plan_samples(fpga_capture_codec_plan *p, const uint8_t *buf, uint32_t n) {
    uint32_t in_block = p->in_block;
    uint32_t bits = p->block_bits;
    uint32_t block_samples = p->block_samples;
    uint32_t blocks = p->blocks;
    uint32_t encoded = p->encoded_len;
    uint8_t prev = p->prev;

    while (n != 0u) {
        uint32_t take = block_samples - in_block;
        uint32_t i;
        if (take > n) take = n;
        for (i = 0u; i < take; i++) {
            uint8_t s = *buf++;
            int32_t d = (int32_t)s - (int32_t)prev;
            prev = s;
            bits += (codec_zigzag(d) < FPGA_CAPTURE_CODEC_ESCAPE) ? 4u : 12u;
        }
        in_block += take;
        n -= take;
        if (in_block == block_samples) {
            uint32_t bytes = (bits + 7u) >> 3;
            if (bytes < block_samples) {
                p->mode[blocks] = FPGA_CAPTURE_CODEC_DELTA;
                encoded += 1u + bytes;
            }
            else {
                p->mode[blocks] = FPGA_CAPTURE_CODEC_RAW;
                encoded += 1u + block_samples;
            }
            blocks++;
            in_block = 0u;
            bits = 0u;
            {
                uint32_t left = p->samples - blocks * FPGA_CAPTURE_CODEC_BLOCK;
                block_samples = (left > FPGA_CAPTURE_CODEC_BLOCK) ? FPGA_CAPTURE_CODEC_BLOCK : left;
            }
        }
    }
    p->in_block = in_block;
    p->block_bits = bits;
    p->block_samples = block_samples;
    p->blocks = blocks;
    p->encoded_len = encoded;
    p->prev = prev;
}


static uint32_t fpga_capture_codec_encode_block(uint8_t mode, uint8_t prev, const uint8_t *in, uint32_t n, uint8_t *out) {
    uint32_t pos = 0u;
    uint32_t i;
    uint32_t acc = 0u;
    uint32_t nbits = 0u;

    out[pos++] = mode;
    if (mode == FPGA_CAPTURE_CODEC_RAW) {
        for (i = 0u; i < n; i++) out[pos++] = in[i];
        return pos;
    }
    for (i = 0u; i < n; i++) {
        uint8_t s = in[i];
        int32_t d = (int32_t)s - (int32_t)prev;
        uint32_t z = codec_zigzag(d);
        prev = s;
        if (z < FPGA_CAPTURE_CODEC_ESCAPE) {
            acc = (acc << 4) | z;
            nbits += 4u;
        }
        else {
            acc = (acc << 4) | FPGA_CAPTURE_CODEC_ESCAPE;
            nbits += 4u;
            while (nbits >= 8u) {
                nbits -= 8u;
                out[pos++] = (uint8_t)(acc >> nbits);
            }
            acc = (acc << 8) | s;
            nbits += 8u;
        }
        while (nbits >= 8u) {
            nbits -= 8u;
            out[pos++] = (uint8_t)(acc >> nbits);
        }
        if (nbits != 0u) acc &= (1u << nbits) - 1u;
    }
    if (nbits != 0u) out[pos++] = (uint8_t)(acc << (8u - nbits));
    return pos;
}


static uint8_t fpga_capture_state[FPGA_CAPTURE_STATE_LEN];
static uint8_t fpga_capture_header[FPGA_CAPTURE_HEADER_LEN];
static uint32_t fpga_capture_samples;
static uint32_t fpga_capture_ch2;
static uint32_t fpga_capture_window_len;
static int32_t  fpga_capture_window_start;
static uint32_t fpga_capture_trigger;
static uint32_t fpga_capture_record_start;
static uint32_t fpga_capture_fetch_delta;
static uint32_t fpga_capture_ring;
static uint32_t fpga_capture_encoding;
static uint32_t fpga_capture_encoded_len;
static uint32_t fpga_capture_total_bytes;
static uint32_t fpga_capture_offset;
static fpga_capture_codec_plan fpga_capture_plan[2];


static uint32_t settings_u32(uint32_t off) {
    return (uint32_t)fpga_capture_state[off] |
           ((uint32_t)fpga_capture_state[off + 1u] << 8) |
           ((uint32_t)fpga_capture_state[off + 2u] << 16) |
           ((uint32_t)fpga_capture_state[off + 3u] << 24);
}


static uint32_t ring_wrap(int64_t value, uint32_t ring) {
    value %= (int64_t)ring;
    if (value < 0) value += (int64_t)ring;
    return (uint32_t)value;
}


static void fpga_capture_fetch(uint32_t offset, uint32_t count) {
    uint32_t addr = fpga_capture_fetch_delta + offset;

    if (addr >= fpga_capture_ring) addr -= fpga_capture_ring;
    zw_scope_fetch_samples_generic((int32_t)addr, count);
    serial_wdt_feed();
}


static uint32_t fpga_capture_crc32_bytes(const uint8_t *p, uint32_t n) {
    uint32_t crc = 0xFFFFFFFFu;

    while (n-- != 0u) crc = serial_payload_crc32(crc, *p++);
    return crc ^ 0xFFFFFFFFu;
}


static void fpga_capture_copy_bytes(uint8_t *dst, const volatile uint8_t *src, uint32_t n) {
    while (n-- != 0u) *dst++ = *src++;
}


static void fpga_capture_state_snapshot(void) {
    fpga_capture_copy_bytes(fpga_capture_state, FPGA_CAPTURE_SETTINGS, FPGA_CAPTURE_SETTINGS_LEN);
    fpga_capture_copy_bytes(fpga_capture_state + FPGA_CAPTURE_SETTINGS_LEN, scope_measurement_array_ch1, FPGA_CAPTURE_MEAS_LEN);
    fpga_capture_copy_bytes(fpga_capture_state + FPGA_CAPTURE_SETTINGS_LEN + FPGA_CAPTURE_MEAS_LEN, scope_measurement_array_ch2, FPGA_CAPTURE_MEAS_LEN);
}


static uint32_t fpga_capture_record_len(void) {
    uint32_t record = settings_u32(GS_RECORD_LEN);
    uint32_t ring = settings_u32(GS_RING_LEN);

    if (record > ring) record = ring;
    if (record > FPGA_CAPTURE_SAMPLES_MAX) record = FPGA_CAPTURE_SAMPLES_MAX;
    return record;
}


static void fpga_capture_window(uint32_t record) {
    uint32_t ring = settings_u32(GS_RING_LEN);
    uint64_t tb_ns;
    uint64_t win_ms;
    uint64_t win_samples;
    uint64_t span;
    uint64_t window_len;
    uint32_t rate;
    uint32_t pre;

    fpga_capture_window_len = 0u;
    fpga_capture_window_start = 0;
    fpga_capture_trigger = 0u;
    fpga_capture_record_start = 0u;
    fpga_capture_fetch_delta = 0u;
    if (ring == 0u) ring = record;
    fpga_capture_ring = (ring != 0u) ? ring : 1u;
    if (record == 0u) return;
    win_ms = (uint64_t)settings_u32(GS_WIN_ADDR_MS) |
             ((uint64_t)settings_u32(GS_WIN_ADDR_MS + 4u) << 32);
    win_samples = win_ms / 1000u;
    if (win_samples > 0x7FFFFFFFu) win_samples = 0x7FFFFFFFu;
    pre = settings_u32(GS_PRE_DEPTH);
    if (pre > record) pre = record;
    fpga_capture_fetch_delta = ring_wrap((int64_t)win_samples - (int64_t)pre, fpga_capture_ring);
    fpga_capture_record_start = ring_wrap((int64_t)settings_u32(GS_CURSOR) - (int64_t)pre, fpga_capture_ring);
    fpga_capture_window_start = (int32_t)pre - (int32_t)win_samples;
    fpga_capture_trigger = pre;
    tb_ns = (uint64_t)settings_u32(GS_TIMEBASE_NS_L) | ((uint64_t)settings_u32(GS_TIMEBASE_NS_H) << 32);
    rate = settings_u32(GS_SAMPLE_RATE_L);
    if (tb_ns == 0u || rate == 0u) window_len = record;
    else {
        span = tb_ns * FPGA_CAPTURE_DIVISIONS;
        window_len = (span / 1000000000u) * rate + ((span % 1000000000u) * rate) / 1000000000u;
        if (window_len == 0u) window_len = 1u;
        else if (window_len > 0xFFFFFFFFu) window_len = 0xFFFFFFFFu;
    }
    fpga_capture_window_len = (uint32_t)window_len;
}


static void fpga_capture_build_header(uint32_t flags, uint32_t samples,
                              uint32_t ch2, uint32_t crc_ch1,
                              uint32_t crc_ch2, uint32_t payload_len,
                              uint32_t encoding, uint32_t encoded_len,
                              uint32_t blocks) {
    uint32_t i;

    for (i = 0u; i < FPGA_CAPTURE_HEADER_LEN; i++) fpga_capture_header[i] = 0u;
    fpga_capture_header[0] = (uint8_t)'Z';
    fpga_capture_header[1] = (uint8_t)'W';
    fpga_capture_header[2] = (uint8_t)'D';
    fpga_capture_header[3] = (uint8_t)'U';
    fpga_capture_header[4] = (uint8_t)'M';
    fpga_capture_header[5] = (uint8_t)'P';

    serial_payload_put_le32(fpga_capture_header + 8u, FPGA_CAPTURE_VERSION);
    serial_payload_put_le32(fpga_capture_header + 12u, flags);
    serial_payload_put_le32(fpga_capture_header + 16u, samples);
    serial_payload_put_le32(fpga_capture_header + 20u, (ch2 != 0u) ? samples : 0u);
    serial_payload_put_le32(fpga_capture_header + 24u, 1u);
    serial_payload_put_le32(fpga_capture_header + 28u, settings_u32(GS_SAMPLE_RATE_L));
    serial_payload_put_le32(fpga_capture_header + 32u, settings_u32(GS_TIMEBASE_NS_L));
    serial_payload_put_le32(fpga_capture_header + 36u, settings_u32(GS_TIMEBASE_NS_H));
    serial_payload_put_le32(fpga_capture_header + 40u, crc_ch1);
    serial_payload_put_le32(fpga_capture_header + 44u, crc_ch2);
    serial_payload_put_le32(fpga_capture_header + 48u, payload_len);
    serial_payload_put_le32(fpga_capture_header + 52u, FRAME_MAX_DATA);
    serial_payload_put_le32(fpga_capture_header + 56u, blocks);
    serial_payload_put_le32(fpga_capture_header + 60u, settings_u32(GS_RING_LEN));
    serial_payload_put_le32(fpga_capture_header + 64u, FPGA_CAPTURE_SETTINGS_LEN);
    serial_payload_put_le32(fpga_capture_header + 68u, fpga_capture_crc32_bytes(fpga_capture_state, FPGA_CAPTURE_SETTINGS_LEN));
    serial_payload_put_le32(fpga_capture_header + 72u, FPGA_CAPTURE_MEAS_LEN);
    serial_payload_put_le32(fpga_capture_header + 76u, fpga_capture_crc32_bytes(fpga_capture_state + FPGA_CAPTURE_SETTINGS_LEN, FPGA_CAPTURE_MEAS_LEN));
    serial_payload_put_le32(fpga_capture_header + 80u, FPGA_CAPTURE_MEAS_LEN);
    serial_payload_put_le32(fpga_capture_header + 84u, fpga_capture_crc32_bytes(fpga_capture_state + FPGA_CAPTURE_SETTINGS_LEN + FPGA_CAPTURE_MEAS_LEN, FPGA_CAPTURE_MEAS_LEN));
    serial_payload_put_le32(fpga_capture_header + 88u, FPGA_CAPTURE_STATE_LEN);
    serial_payload_put_le32(fpga_capture_header + 92u, encoding);
    serial_payload_put_le32(fpga_capture_header + 96u, encoded_len);
    serial_payload_put_le32(fpga_capture_header + 100u, FPGA_CAPTURE_CODEC_BLOCK);
    serial_payload_put_le32(fpga_capture_header + 104u, (uint32_t)fpga_capture_window_start);
    serial_payload_put_le32(fpga_capture_header + 108u, fpga_capture_window_len);
    serial_payload_put_le32(fpga_capture_header + 112u, fpga_capture_record_start);
    serial_payload_put_le32(fpga_capture_header + 116u, fpga_capture_trigger);
}


static void fpga_capture_analyse(uint32_t samples, uint32_t ch2,
                         uint32_t *crc_ch1, uint32_t *crc_ch2,
                         fpga_capture_codec_plan *plan1, fpga_capture_codec_plan *plan2) {
    uint32_t c1 = 0xFFFFFFFFu;
    uint32_t c2 = 0xFFFFFFFFu;
    uint32_t off;

    fpga_capture_codec_plan_init(plan1, samples);
    if (ch2 != 0u) fpga_capture_codec_plan_init(plan2, samples);
    for (off = 0u; off < samples; off += FPGA_CAPTURE_CHUNK) {
        uint32_t len = samples - off;
        uint32_t i;
        if (len > FPGA_CAPTURE_CHUNK) len = FPGA_CAPTURE_CHUNK;
        fpga_capture_fetch(off, len);
        for (i = 0u; i < len; i++) c1 = serial_payload_crc32(c1, scope_acq_destination_ch1[i]);
        fpga_capture_codec_plan_samples(plan1, scope_acq_destination_ch1, len);
        if (ch2 != 0u) {
            for (i = 0u; i < len; i++) c2 = serial_payload_crc32(c2, scope_acq_destination_ch2[i]);
            fpga_capture_codec_plan_samples(plan2, scope_acq_destination_ch2, len);
        }
    }
    *crc_ch1 = c1 ^ 0xFFFFFFFFu;
    *crc_ch2 = c2 ^ 0xFFFFFFFFu;
}


static uint32_t fpga_capture_snapshot_busy(void) {
    return (fpga_capture_state[GS_SCAN_MODE] != 0u &&
            fpga_capture_state[GS_ROLL_ENABLE] == 0u) ? 1u : 0u;
}


uint32_t fpga_capture_busy(void) {
    return (FPGA_CAPTURE_SETTINGS[GS_SCAN_MODE] != 0u &&
            FPGA_CAPTURE_SETTINGS[GS_ROLL_ENABLE] == 0u) ? 1u : 0u;
}


typedef struct {
    uint32_t channels;
    uint32_t samples;
    uint32_t channel;
    uint32_t index;
    uint32_t chunk_start;
    uint32_t chunk_len;
} fpga_capture_cursor;


static void fpga_capture_cursor_init(fpga_capture_cursor *c, uint32_t samples, uint32_t ch2) {
    c->channels = (ch2 != 0u) ? 2u : 1u;
    c->samples = samples;
    c->channel = 0u;
    c->index = 0u;
    c->chunk_start = 0u;
    c->chunk_len = 0u;
}


static const uint8_t *fpga_capture_channel_buffer(uint32_t channel) {
    return (channel == 0u) ? scope_acq_destination_ch1 : scope_acq_destination_ch2;
}


static uint8_t fpga_capture_next_byte(fpga_capture_cursor *c) {
    for (;;) {
        const uint8_t *buf;
        if (c->channel >= c->channels) return (uint8_t)FPGA_CAPTURE_PAD;
        if (c->index < c->chunk_start + c->chunk_len) {
            uint8_t b;
            buf = fpga_capture_channel_buffer(c->channel);
            b = buf[c->index - c->chunk_start];
            c->index++;
            return b;
        }
        if (c->index >= c->samples) {
            c->channel++;
            c->index = 0u;
            c->chunk_start = 0u;
            c->chunk_len = 0u;
            continue;
        }
        {
            uint32_t len = c->samples - c->index;
            if (len > FPGA_CAPTURE_CHUNK) len = FPGA_CAPTURE_CHUNK;
            fpga_capture_fetch(c->index, len);
            c->chunk_start = c->index;
            c->chunk_len = len;
        }
    }
}


#define FPGA_CAPTURE_ENC_BUF_LEN (1u + (FPGA_CAPTURE_CODEC_BLOCK * 3u) / 2u)
typedef struct {
    const fpga_capture_codec_plan *plans;
    uint32_t channels;
    uint32_t channel;
    uint32_t index;
    uint32_t block;
    uint32_t chunk_start;
    uint32_t chunk_len;
    uint8_t prev;
    uint32_t enc_pos;
    uint32_t enc_len;
    uint8_t enc[FPGA_CAPTURE_ENC_BUF_LEN];
} fpga_capture_encode_cursor;
static fpga_capture_encode_cursor fpga_capture_encoder;
static fpga_capture_cursor fpga_capture_raw_cursor;


static void fpga_capture_encode_init(fpga_capture_encode_cursor *c, const fpga_capture_codec_plan *plans, uint32_t channels) {
    c->plans = plans;
    c->channels = channels;
    c->channel = 0u;
    c->index = 0u;
    c->block = 0u;
    c->chunk_start = 0u;
    c->chunk_len = 0u;
    c->prev = 0u;
    c->enc_pos = 0u;
    c->enc_len = 0u;
}


static void fpga_capture_encode_fill(fpga_capture_encode_cursor *c) {
    const fpga_capture_codec_plan *p;
    const uint8_t *buf;
    uint32_t n;

    c->enc_pos = 0u;
    c->enc_len = 0u;
    while (c->channel < c->channels) {
        p = &c->plans[c->channel];
        if (c->index >= p->samples) {
            c->channel++;
            c->index = 0u;
            c->block = 0u;
            c->chunk_start = 0u;
            c->chunk_len = 0u;
            c->prev = 0u;
            continue;
        }
        n = p->samples - c->index;
        if (n > FPGA_CAPTURE_CODEC_BLOCK) n = FPGA_CAPTURE_CODEC_BLOCK;
        if (c->index < c->chunk_start ||
            c->index + n > c->chunk_start + c->chunk_len) {
            uint32_t len = p->samples - c->index;
            if (len > FPGA_CAPTURE_CHUNK) len = FPGA_CAPTURE_CHUNK;
            fpga_capture_fetch(c->index, len);
            c->chunk_start = c->index;
            c->chunk_len = len;
        }
        buf = fpga_capture_channel_buffer(c->channel) + (c->index - c->chunk_start);
        c->enc_len = fpga_capture_codec_encode_block(p->mode[c->block], c->prev, buf, n, c->enc);
        c->prev = buf[n - 1u];
        c->index += n;
        c->block++;
        return;
    }
}


static uint8_t fpga_capture_encode_next(fpga_capture_encode_cursor *c) {
    if (c->enc_pos >= c->enc_len) fpga_capture_encode_fill(c);
    if (c->enc_pos >= c->enc_len) return (uint8_t)FPGA_CAPTURE_PAD;
    return c->enc[c->enc_pos++];
}


void fpga_capture_prepare(void) {
    uint32_t flags = 0u;
    uint32_t crc_ch1 = 0u;
    uint32_t crc_ch2 = 0u;
    uint32_t payload_len;
    uint32_t blocks;

    serial_wdt_feed();
    fpga_capture_state_snapshot();
    fpga_capture_samples = 0u;
    fpga_capture_ch2 = 0u;
    fpga_capture_encoding = 0u;
    fpga_capture_encoded_len = 0u;
    fpga_capture_window_len = 0u;
    fpga_capture_window_start = 0;
    fpga_capture_trigger = 0u;
    fpga_capture_record_start = 0u;
    fpga_capture_fetch_delta = 0u;
    if (fpga_capture_snapshot_busy() == 0u) {
        uint32_t coded;
        fpga_capture_ch2 = (fpga_capture_state[GS_CH2_ENABLED] != 0u) ? 1u : 0u;
        fpga_capture_samples = fpga_capture_record_len();
        fpga_capture_window(fpga_capture_samples);
        flags |= FPGA_CAPTURE_FLAG_FULL;
        if (fpga_capture_ch2 != 0u) flags |= FPGA_CAPTURE_FLAG_CH2;
        fpga_capture_analyse(fpga_capture_samples, fpga_capture_ch2, &crc_ch1, &crc_ch2, &fpga_capture_plan[0], &fpga_capture_plan[1]);
        payload_len = fpga_capture_samples * ((fpga_capture_ch2 != 0u) ? 2u : 1u);
        coded = fpga_capture_plan[0].encoded_len;
        if (fpga_capture_ch2 != 0u) coded += fpga_capture_plan[1].encoded_len;
        if (coded < payload_len) {
            fpga_capture_encoding = 1u;
            fpga_capture_encoded_len = coded;
        }
        else fpga_capture_encoded_len = payload_len;
    }
    else {
        flags |= FPGA_CAPTURE_FLAG_BUSY;
        payload_len = 0u;
    }
    blocks = (FPGA_CAPTURE_HEADER_LEN + fpga_capture_encoded_len + FPGA_CAPTURE_STATE_LEN + FRAME_MAX_DATA - 1u) / FRAME_MAX_DATA;
    fpga_capture_build_header(flags, fpga_capture_samples, fpga_capture_ch2, crc_ch1, crc_ch2, payload_len, fpga_capture_encoding, fpga_capture_encoded_len, blocks);
    fpga_capture_total_bytes = FPGA_CAPTURE_HEADER_LEN + fpga_capture_encoded_len + FPGA_CAPTURE_STATE_LEN;
}


uint32_t fpga_capture_total(void) {
    return fpga_capture_total_bytes;
}


void fpga_capture_start(void) {
    fpga_capture_offset = 0u;
    fpga_capture_cursor_init(&fpga_capture_raw_cursor, fpga_capture_samples, fpga_capture_ch2);
    fpga_capture_encode_init(&fpga_capture_encoder, fpga_capture_plan, (fpga_capture_ch2 != 0u) ? 2u : 1u);
}


void fpga_capture_read(uint8_t *dst, uint32_t len) {
    uint32_t payload_end = FPGA_CAPTURE_HEADER_LEN + fpga_capture_encoded_len;

    while (len-- != 0u) {
        uint8_t b;
        if (fpga_capture_offset < FPGA_CAPTURE_HEADER_LEN) b = fpga_capture_header[fpga_capture_offset];
        else if (fpga_capture_offset < payload_end) b = (fpga_capture_encoding != 0u) ? fpga_capture_encode_next(&fpga_capture_encoder) : fpga_capture_next_byte(&fpga_capture_raw_cursor);
        else b = fpga_capture_state[fpga_capture_offset - payload_end];
        *dst++ = b;
        fpga_capture_offset++;
    }
}
