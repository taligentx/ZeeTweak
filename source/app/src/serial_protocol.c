#include "serial_protocol.h"
#include "dmm_serial.h"
#include "envelope.h"
#include "serial_frame.h"
#include "flash_backup.h"
#include "fpga_capture.h"
#include "gen_wave.h"
#include "scope_ctrl.h"
#include "lcd_screenshot.h"
#include "serial.h"
#include "zw_api.h"

#define CONTAINER_ZWSHOT 1u
#define CONTAINER_ZWDUMP 2u
#define CONTAINER_ZWFLSH 3u
#define CONTAINER_ZWENV  4u
#define PROTOCOL_CAP_BASE     0x0Fu /* bits 0-3: base protocol */
#define PROTOCOL_CAP_ENVELOPE 0x10u /* bit 4: fast live envelope */
#define PROTOCOL_CAP_DMM      0x20u /* bit 5: framed DMM reading */
#define PROTOCOL_CAP_GEN_WAVE 0x40u /* bit 6: live arbitrary waveform upload */
#define PROTOCOL_CAP_FLASH    0x80u /* bit 7: persistent flash reads */
#define PROTOCOL_CAP_CONTROL  0x100u /* bit 8: remote scope & siggen control */
#define PROTOCOL_CAP_WINDOW   0x200u /* bit 9: pipelined sliding-window DATA_ACK */
#define PROTOCOL_CAPS         (PROTOCOL_CAP_BASE | PROTOCOL_CAP_ENVELOPE | PROTOCOL_CAP_DMM | PROTOCOL_CAP_GEN_WAVE | PROTOCOL_CAP_FLASH | PROTOCOL_CAP_CONTROL | PROTOCOL_CAP_WINDOW)
#define PROTOCOL_MAX_WINDOW   4u
#define PROTOCOL_ACK_MIN_MS    500u
#define PROTOCOL_ACK_MARGIN_MS 100u
#define PROTOCOL_RETRIES       3u
#define PROTOCOL_BAUD_WINDOW_MS 1000u
#define PROTOCOL_DUMP_WAIT_MS  2000u
#define PROTOCOL_RX_GAP_MS     100u
typedef struct {
    uint8_t begin_type;
    uint8_t container;
    void (*prepare)(void);
    uint32_t (*total)(void);
    void (*start)(void);
    void (*read)(uint8_t *dst, uint32_t len);
} container_ops;
static const container_ops shot_ops = {FRAME_SHOT_BEGIN, CONTAINER_ZWSHOT, lcd_screenshot_prepare, lcd_screenshot_total, lcd_screenshot_start, lcd_screenshot_read};
static const container_ops dump_ops = {FRAME_DUMP_BEGIN, CONTAINER_ZWDUMP, fpga_capture_prepare, fpga_capture_total, fpga_capture_start, fpga_capture_read};
static const container_ops persist_ops = {FRAME_PERSIST_BEGIN, CONTAINER_ZWFLSH, flash_backup_prepare, flash_backup_total, flash_backup_start, flash_backup_read};
static const container_ops env_ops = {FRAME_ENVELOPE_BEGIN, CONTAINER_ZWENV, envelope_prepare, envelope_total, envelope_start, envelope_read};
typedef enum {
    ACK_NONE = 0,
    ACK_ADVANCE,
    ACK_RETRY,
    ACK_ABORTED,
    ACK_TIMEOUT
} ack_result;
typedef struct {
    uint16_t xid;
    uint16_t base;
    uint16_t next_send;
    uint16_t abort_seq;
    uint8_t begin;
    uint8_t window;
    ack_result result;
} ack_ctx;
static uint8_t uart_masked;
static uint8_t host_seen;
static uint8_t dump_pending;
static uint16_t dump_xid;
static uint32_t dump_deadline;
static uint8_t transfer_active;
static uint16_t transfer_xid;
static uint8_t rx_valid_seen;
static uint32_t rx_last_tick;
static ack_ctx *current_ack;
static uint8_t win_buf[PROTOCOL_MAX_WINDOW][FRAME_MAX_DATA];
static uint16_t win_len[PROTOCOL_MAX_WINDOW];


static void protocol_parse(frame_handler handler);
static void handle_request(const frame_view *f);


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


static uint16_t get_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}


static uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}


static void send_error(uint8_t code, uint8_t request_type, uint16_t seq, uint16_t detail) {
    uint8_t payload[4];

    payload[0] = code;
    payload[1] = request_type;
    put_le16(payload + 2, detail);
    serial_frame_send(FRAME_ERROR, seq, payload, 4u);
}


static void send_info(uint16_t seq) {
    uint8_t payload[9];

    payload[0] = FRAME_VERSION;
    put_le16(payload + 1, FRAME_MAX_CONTROL);
    put_le16(payload + 3, FRAME_MAX_DATA);
    put_le32(payload + 5, PROTOCOL_CAPS);
    serial_frame_send(FRAME_INFO, seq, payload, 9u);
}


static void send_baud_status(uint16_t seq, uint8_t status) {
    serial_frame_send(FRAME_BAUD_STATUS, seq, &status, 1u);
}

static void send_dmm_data(uint16_t seq) {
    uint8_t payload[2u + DMM_FS9922_LEN];
    uint8_t mode = 0u;

    payload[0] = dmm_serial_snapshot(payload + 2u, &mode);
    payload[1] = mode;
    serial_frame_send(FRAME_DMM_DATA, seq, payload, (uint16_t)sizeof(payload));
}

static void send_gen_wave_status(uint16_t seq) {
    uint8_t payload[GEN_WAVE_STATUS_LEN];

    gen_wave_status(payload);
    serial_frame_send(FRAME_GEN_WAVE_STATUS, seq, payload, (uint16_t)sizeof(payload));
}

static void send_scope_state(uint16_t seq) {
    uint8_t payload[SCOPE_STATE_LEN];

    scope_ctrl_snapshot(payload);
    serial_frame_send(FRAME_SCOPE_STATE, seq, payload, (uint16_t)sizeof(payload));
}

static void send_begin(uint8_t type, uint16_t xid, uint8_t container, uint32_t total) {
    uint8_t payload[10];

    payload[0] = FRAME_OK;
    put_le16(payload + 1, xid);
    payload[3] = container;
    put_le16(payload + 4, FRAME_MAX_DATA);
    put_le32(payload + 6, total);
    serial_frame_send(type, xid, payload, 10u);
}


static uint32_t ack_timeout_ms(uint8_t window) {
    uint32_t baud = serial_baud();
    uint32_t frame_ms = ((uint32_t)(FRAME_MAX_DATA + 12u) * 10u * 1000u) /
                        baud;
    uint32_t timeout = ((uint32_t)window + 1u) * frame_ms +
                       PROTOCOL_ACK_MARGIN_MS;

    return (timeout < PROTOCOL_ACK_MIN_MS) ? PROTOCOL_ACK_MIN_MS : timeout;
}


static void protocol_parse(frame_handler handler) {
    frame_view view;

    while (serial_rx_count() != 0u) {
        uint8_t b = serial_getc();

        rx_last_tick = HAL_GetTick();
        switch (serial_frame_parser_feed(b, &view)) {
        case FRAME_PARSE_FRAME:
            host_seen = 1u;
            rx_valid_seen = 1u;
            handler(&view);
            if (current_ack == 0 || current_ack->result != ACK_NONE)
                return;
            break;
        case FRAME_PARSE_BAD_VERSION:
            rx_valid_seen = 1u;
            send_error(FRAME_BAD_VERSION, view.type, view.seq, view.seq);
            break;
        case FRAME_PARSE_BAD_LENGTH:
            rx_valid_seen = 1u;
            send_error(FRAME_BAD_LENGTH, view.type, view.seq, view.seq);
            break;
        default:
            break;
        }
    }
    if (serial_frame_parser_busy() != 0u && (uint32_t)(HAL_GetTick() - rx_last_tick) >= PROTOCOL_RX_GAP_MS) serial_frame_parser_reset();
}


static ack_result transfer_wait(ack_ctx *ctx);


static void ack_frame(const frame_view *f) {
    ack_ctx *ctx = current_ack;

    if (ctx == 0) return;
    if (f->type == FRAME_DATA_ACK) {
        uint16_t xid;
        uint16_t next;

        if (f->len != 5u && f->len != 6u) {
            send_error(FRAME_BAD_PARAM, f->type, f->seq, f->seq);
            return;
        }
        xid = get_le16(f->payload);
        next = get_le16(f->payload + 2);
        if (xid != ctx->xid) return;
        if (ctx->begin != 0u) {
            if (f->payload[4] == FRAME_OK && next == 0u) {
                uint8_t w = (f->len == 6u) ? f->payload[5] : 1u;
                if (w == 0u)
                    w = 1u;
                else if (w > PROTOCOL_MAX_WINDOW)
                    w = PROTOCOL_MAX_WINDOW;
                ctx->window = w;
                ctx->result = ACK_ADVANCE;
            } else if (f->payload[4] == FRAME_CRC_ERROR ||
                       f->payload[4] == FRAME_OUT_OF_ORDER) {
                ctx->result = ACK_RETRY;
            }
            return;
        }

        if (ctx->window <= 1u) {
            if (f->payload[4] == FRAME_OK) {
                if (next == (uint16_t)(ctx->base + 1u)) {
                    ctx->base = next;
                    ctx->result = ACK_ADVANCE;
                } else if (next <= ctx->base) {
                    ctx->result = ACK_RETRY;
                }
            } else if (f->payload[4] == FRAME_CRC_ERROR ||
                       f->payload[4] == FRAME_OUT_OF_ORDER) {
                ctx->result = ACK_RETRY;
            }
            return;
        }
        if (f->payload[4] == FRAME_OK) {
            if (next > ctx->base && next <= ctx->next_send) {
                ctx->base = next;
                ctx->result = ACK_ADVANCE;
            }
        } else if (f->payload[4] == FRAME_CRC_ERROR ||
                   f->payload[4] == FRAME_OUT_OF_ORDER) {
            if (next > ctx->base && next <= ctx->next_send) {
                ctx->base = next;
                ctx->result = ACK_ADVANCE;
            } else if (next == ctx->base) {
                ctx->result = ACK_RETRY;
            }
        }
        else if (f->payload[4] == FRAME_CRC_ERROR || f->payload[4] == FRAME_OUT_OF_ORDER) ctx->result = ACK_RETRY;
        return;
    }
    if (f->type == FRAME_ABORT) {
        uint16_t xid;

        if (f->len != 2u) {
            send_error(FRAME_BAD_PARAM, f->type, f->seq, f->seq);
            return;
        }
        xid = get_le16(f->payload);
        if (xid == 0u || xid == ctx->xid) {
            ctx->abort_seq = f->seq;
            ctx->result = ACK_ABORTED;
        }
        return;
    }
    send_error(FRAME_BUSY, f->type, f->seq, ctx->xid);
}


static ack_result transfer_wait(ack_ctx *ctx) {
    uint32_t timeout = ack_timeout_ms(1u);
    uint32_t start = HAL_GetTick();

    current_ack = ctx;
    ctx->result = ACK_NONE;
    for (;;) {
        protocol_parse(ack_frame);
        if (ctx->result != ACK_NONE) break;
        if ((uint32_t)(HAL_GetTick() - start) >= timeout) {
            ctx->result = ACK_TIMEOUT;
            break;
        }
        serial_wdt_feed();
    }
    current_ack = 0;
    return ctx->result;
}

static ack_result poll_acks(ack_ctx *ctx, uint8_t *advanced, uint8_t *retry) {
    *advanced = 0u;
    *retry = 0u;

    current_ack = ctx;
    while (serial_rx_count() != 0u) {
        ctx->result = ACK_NONE;
        protocol_parse(ack_frame);
        if (ctx->result == ACK_ABORTED) {
            current_ack = 0;
            return ACK_ABORTED;
        }
        if (ctx->result == ACK_ADVANCE) {
            *advanced = 1u;
            *retry = 0u;
        } else if (ctx->result == ACK_RETRY) {
            *retry = 1u;
        } else {
            break;
        }
    }
    current_ack = 0;
    return ACK_NONE;
}

static void run_transfer(const container_ops *ops, uint16_t xid, uint8_t request_type) {
    ack_ctx ctx;
    uint32_t total;
    uint32_t produced_offset;
    uint16_t total_frames;
    uint16_t produced;
    uint32_t tries;
    uint32_t timeout;
    uint32_t frame_ms;
    uint32_t base_tick;
    uint32_t retry_tick;
    uint8_t retry_guard_active;

    transfer_active = 1u;
    transfer_xid = xid;
    ops->prepare();
    total = ops->total();
    ctx.xid = xid;
    ctx.base = 0u;
    ctx.next_send = 0u;
    ctx.abort_seq = xid;
    ctx.window = 1u;
    ctx.result = ACK_NONE;
    for (tries = 0u; ; tries++) {
        send_begin(ops->begin_type, xid, ops->container, total);
        ctx.begin = 1u;
        if (transfer_wait(&ctx) == ACK_ADVANCE)
            break;
        if (ctx.result == ACK_ABORTED) {
            send_error(FRAME_ABORTED, FRAME_ABORT, ctx.abort_seq, xid);
            goto done;
        }
        if (tries >= PROTOCOL_RETRIES) {
            send_error(FRAME_TIMEOUT, request_type, xid, xid);
            goto done;
        }
    }
    ops->start();
    ctx.begin = 0u;
    ctx.base = 0u;
    ctx.next_send = 0u;
    produced = 0u;
    produced_offset = 0u;
    total_frames = (total == 0u) ? 1u :
                   (uint16_t)((total + FRAME_MAX_DATA - 1u) / FRAME_MAX_DATA);
    tries = 0u;
    timeout = ack_timeout_ms(ctx.window);
    frame_ms = ((uint32_t)(FRAME_MAX_DATA + 12u) * 10u * 1000u) / serial_baud();
    if (frame_ms == 0u)
        frame_ms = 1u;
    base_tick = HAL_GetTick();
    retry_tick = 0u;
    retry_guard_active = 0u;

    while (ctx.base < total_frames) {
        uint8_t advanced;
        uint8_t retry;

        if (poll_acks(&ctx, &advanced, &retry) == ACK_ABORTED) {
            send_error(FRAME_ABORTED, FRAME_ABORT, ctx.abort_seq, xid);
            goto done;
        }
        if (advanced != 0u) {
            if (ctx.next_send < ctx.base)
                ctx.next_send = ctx.base;
            tries = 0u;
            retry_guard_active = 0u;
            base_tick = HAL_GetTick();
            if (ctx.base >= total_frames)
                break;
        }
        if (retry != 0u) {
            if (ctx.window > 1u && retry_guard_active != 0u &&
                (uint32_t)(HAL_GetTick() - retry_tick) < frame_ms) {
                /* Ignore duplicate in-flight NAK from the same corrupted window. */
            } else if (tries >= PROTOCOL_RETRIES) {
                send_error(FRAME_TIMEOUT, request_type, xid, xid);
                goto done;
            } else {
                tries++;
                ctx.next_send = ctx.base;
                base_tick = HAL_GetTick();
                retry_tick = base_tick;
                retry_guard_active = 1u;
            }
        }

        if ((uint16_t)(ctx.next_send - ctx.base) < ctx.window &&
            ctx.next_send < total_frames) {
            uint16_t slot = (uint16_t)(ctx.next_send & (PROTOCOL_MAX_WINDOW - 1u));

            if (ctx.next_send == ctx.base)
                base_tick = HAL_GetTick();
            if (ctx.next_send == produced) {
                uint32_t len = total - produced_offset;

                if (len > FRAME_MAX_DATA)
                    len = FRAME_MAX_DATA;
                if (len != 0u)
                    ops->read(win_buf[slot], len);
                win_len[slot] = (uint16_t)len;
                produced_offset += len;
                produced++;
            }
            serial_frame_send(FRAME_DATA, ctx.next_send, win_buf[slot], win_len[slot]);
            ctx.next_send++;
            continue;
        }

        serial_wdt_feed();
        if ((uint32_t)(HAL_GetTick() - base_tick) >= timeout) {
            if (tries >= PROTOCOL_RETRIES) {
                send_error(FRAME_TIMEOUT, request_type, xid, xid);
                goto done;
            }
            tries++;
            ctx.next_send = ctx.base;
            base_tick = HAL_GetTick();
            retry_tick = base_tick;
            retry_guard_active = 1u;
        }
    }
done:
    transfer_active = 0u;
}


static void set_baud(uint16_t seq, uint32_t rate) {
    uint32_t old = serial_baud();
    uint32_t start;

    if (rate == 0u || serial_baud_valid(rate) == 0u) {
        send_baud_status(seq, FRAME_BAD_RATE);
        return;
    }
    send_baud_status(seq, FRAME_OK);
    if (rate == old) return;
    serial_drain();
    serial_frame_parser_reset();
    serial_set_baud(rate);
    rx_valid_seen = 0u;
    start = HAL_GetTick();
    while (rx_valid_seen == 0u) {
        protocol_parse(handle_request);
        if (rx_valid_seen != 0u) return;
        if ((uint32_t)(HAL_GetTick() - start) >= PROTOCOL_BAUD_WINDOW_MS) break;
        serial_wdt_feed();
        HAL_Delay(1u);
    }
    serial_drain();
    serial_frame_parser_reset();
    serial_set_baud(old);
}


static void abort_idle(uint16_t xid, const frame_view *f) {
    if (dump_pending != 0u && (xid == 0u || xid == dump_xid)) {
        dump_pending = 0u;
        send_error(FRAME_ABORTED, FRAME_ABORT, f->seq, dump_xid);
    }
}


static void handle_request(const frame_view *f) {
    if (f->type == FRAME_ABORT) {
        if (f->len != 2u) send_error(FRAME_BAD_PARAM, f->type, f->seq, f->seq);
        else abort_idle(get_le16(f->payload), f);
        return;
    }
    if (f->type == FRAME_DATA_ACK) {
        if (f->len != 5u && f->len != 6u)
            send_error(FRAME_BAD_PARAM, f->type, f->seq, f->seq);
        return;
    }
    switch (f->type) {
    case FRAME_HELLO:
        if (f->len != 0u) send_error(FRAME_BAD_PARAM, f->type, f->seq, f->seq);
        else send_info(f->seq);
        break;

    case FRAME_SET_BAUD:
        if (f->len != 4u) send_error(FRAME_BAD_PARAM, f->type, f->seq, f->seq);
        else set_baud(f->seq, get_le32(f->payload));
        break;
    case FRAME_SCREENSHOT:
        if (f->len != 0u || f->seq == 0u) {
            send_error(FRAME_BAD_PARAM, f->type, f->seq, f->seq);
            break;
        }
        run_transfer(&shot_ops, f->seq, FRAME_SCREENSHOT);
        break;

    case FRAME_DUMP:
        if (f->len != 0u || f->seq == 0u) {
            send_error(FRAME_BAD_PARAM, f->type, f->seq, f->seq);
            break;
        }
        if (fpga_capture_busy() != 0u) {
            dump_pending = 1u;
            dump_xid = f->seq;
            dump_deadline = HAL_GetTick() + PROTOCOL_DUMP_WAIT_MS;
        }
        else run_transfer(&dump_ops, f->seq, FRAME_DUMP);
        break;

    case FRAME_ENVELOPE:
        if (f->len != 0u || f->seq == 0u) {
            send_error(FRAME_BAD_PARAM, f->type, f->seq, f->seq);
            break;
        }
        run_transfer(&env_ops, f->seq, FRAME_ENVELOPE);
        break;

    case FRAME_DMM_READ:
        if (f->len != 0u)
            send_error(FRAME_BAD_PARAM, f->type, f->seq, f->seq);
        else
            send_dmm_data(f->seq);
        break;

    case FRAME_SET_GEN_WAVE:
        if (f->len < GEN_WAVE_REQ_MIN_LEN) {
            send_error(FRAME_BAD_PARAM, f->type, f->seq, f->seq);
            break;
        }
        if (gen_wave_apply(f->payload[0], f->payload[1],
                           f->payload + GEN_WAVE_REQ_MIN_LEN,
                           (uint16_t)(f->len - GEN_WAVE_REQ_MIN_LEN)) == 0u) {
            send_error(FRAME_BAD_PARAM, f->type, f->seq, f->seq);
            break;
        }
        send_gen_wave_status(f->seq);
        break;

    case FRAME_SCOPE_CTRL: {
        uint8_t rc = scope_ctrl_apply(f->payload, f->len);
        if (rc != FRAME_OK) {
            send_error(rc, f->type, f->seq, f->seq);
            break;
        }
        send_scope_state(f->seq);
        break;
    }

    case FRAME_PERSIST:
        if (f->len != FRAME_PERSIST_REQ_LEN || f->seq == 0u) {
            send_error(FRAME_BAD_PARAM, f->type, f->seq, f->seq);
            break;
        }
        if (flash_backup_range(get_le32(f->payload), get_le32(f->payload + 4u)) == 0u) {
            send_error(FRAME_BAD_PARAM, f->type, f->seq, f->seq);
            break;
        }
        run_transfer(&persist_ops, f->seq, FRAME_PERSIST);
        break;

    default:
        send_error(FRAME_UNKNOWN_TYPE, f->type, f->seq, f->seq);
        break;
    }
}


static void dump_poll(void) {
    if (dump_pending == 0u) return;
    if (fpga_capture_busy() != 0u && (int32_t)(dump_deadline - HAL_GetTick()) > 0) return;
    dump_pending = 0u;
    run_transfer(&dump_ops, dump_xid, FRAME_DUMP);
}


void serial_protocol_poll(void) {
    if (uart_masked == 0u) {
        serial_mask_irqs();
        uart_masked = 1u;
    }
    protocol_parse(handle_request);
    dump_poll();
}


uint32_t serial_protocol_host_connected(void) {
    return host_seen != 0u;
}
