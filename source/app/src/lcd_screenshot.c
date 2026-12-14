#include "lcd_screenshot.h"
#include "serial_payload.h"
#include "serial_frame.h"
#include "serial.h"
#include "zw_api.h"

#define LCD_SCREENSHOT_FB   ((const uint8_t *)framebuffer)
#define LCD_SCREENSHOT_PAL  ((const uint8_t *)scope_palette_RAM)
static uint8_t lcd_screenshot_header[LCD_SCREENSHOT_HEADER_LEN];
static uint32_t lcd_screenshot_fb_crc;
static uint32_t lcd_screenshot_pal_crc;
static uint32_t lcd_screenshot_mode;
static uint32_t lcd_screenshot_total_bytes;
static uint32_t lcd_screenshot_offset;
typedef struct {
    const uint8_t *next;
    uint32_t left;
    uint8_t segment;
} payload_cursor;
static payload_cursor lcd_screenshot_payload;


static void lcd_screenshot_payload_init(payload_cursor *c, const uint8_t *pal) {
    c->next = pal;
    c->left = LCD_SCREENSHOT_PAL_LEN;
    c->segment = 0u;
}


static void lcd_screenshot_payload_next(payload_cursor *c, const uint8_t *fb) {
    c->next++;
    c->left--;
    if (c->left == 0u && c->segment == 0u) {
        c->next = fb;
        c->left = LCD_SCREENSHOT_FB_LEN;
        c->segment = 1u;
    }
}


static uint32_t lcd_screenshot_rle_size(const uint8_t *fb, const uint8_t *pal) {
    payload_cursor c;
    uint32_t n = 0u;
    uint32_t run = 0u;
    uint32_t seen = 0u;
    uint32_t feed_at = 0x1000u;
    uint8_t v = 0u;

    lcd_screenshot_payload_init(&c, pal);
    while (c.left != 0u && n < LCD_SCREENSHOT_PAYLOAD_LEN) {
        uint8_t b = *c.next;
        if (run != 0u && b == v && run < 255u) run++;
        else {
            if (run != 0u) n += 2u;
            v = b;
            run = 1u;
        }
        lcd_screenshot_payload_next(&c, fb);
        seen++;
        if (seen >= feed_at) {
            feed_at = seen + 0x1000u;
            serial_wdt_feed();
        }
    }
    if (run != 0u) n += 2u;
    return n;
}


static payload_cursor lcd_screenshot_encoder;
static uint32_t lcd_screenshot_encoder_phase;
static uint8_t lcd_screenshot_encoder_value;


static void lcd_screenshot_encoder_reset(const uint8_t *pal) {
    lcd_screenshot_payload_init(&lcd_screenshot_encoder, pal);
    lcd_screenshot_encoder_phase = 0u;
    lcd_screenshot_encoder_value = 0u;
}


static uint8_t lcd_screenshot_encoder_next(const uint8_t *fb) {
    if (lcd_screenshot_encoder_phase != 0u) {
        lcd_screenshot_encoder_phase = 0u;
        return lcd_screenshot_encoder_value;
    }
    uint8_t v = *lcd_screenshot_encoder.next;
    uint32_t run = 0u;
    while (lcd_screenshot_encoder.left != 0u && run < 255u && *lcd_screenshot_encoder.next == v) {
        lcd_screenshot_payload_next(&lcd_screenshot_encoder, fb);
        run++;
    }
    lcd_screenshot_encoder_value = v;
    lcd_screenshot_encoder_phase = 1u;
    return (uint8_t)run;
}


void lcd_screenshot_prepare(void) {
    const uint8_t *fb = LCD_SCREENSHOT_FB;
    const uint8_t *pal = LCD_SCREENSHOT_PAL;
    uint32_t crc;
    uint32_t encoded_len;
    uint32_t mode;
    uint32_t blocks;
    uint32_t i;

    serial_wdt_feed();
    for (i = 0u; i < LCD_SCREENSHOT_HEADER_LEN; i++) lcd_screenshot_header[i] = 0u;
    lcd_screenshot_header[0] = (uint8_t)'Z';
    lcd_screenshot_header[1] = (uint8_t)'W';
    lcd_screenshot_header[2] = (uint8_t)'S';
    lcd_screenshot_header[3] = (uint8_t)'H';
    lcd_screenshot_header[4] = (uint8_t)'O';
    lcd_screenshot_header[5] = (uint8_t)'T';
    crc = 0xFFFFFFFFu;
    for (i = 0u; i < LCD_SCREENSHOT_PAL_LEN; i++) {
        crc = serial_payload_crc32(crc, pal[i]);
        if ((i & 0xFFFu) == 0u) serial_wdt_feed();
    }
    lcd_screenshot_pal_crc = crc ^ 0xFFFFFFFFu;
    crc = 0xFFFFFFFFu;
    for (i = 0u; i < LCD_SCREENSHOT_FB_LEN; i++) {
        crc = serial_payload_crc32(crc, fb[i]);
        if ((i & 0xFFFu) == 0u) serial_wdt_feed();
    }
    lcd_screenshot_fb_crc = crc ^ 0xFFFFFFFFu;
    encoded_len = lcd_screenshot_rle_size(fb, pal);
    if (encoded_len < LCD_SCREENSHOT_PAYLOAD_LEN) mode = LCD_SCREENSHOT_MODE_RLE;
    else {
        mode = LCD_SCREENSHOT_MODE_RAW;
        encoded_len = LCD_SCREENSHOT_PAYLOAD_LEN;
    }
    blocks = (LCD_SCREENSHOT_HEADER_LEN + encoded_len + FRAME_MAX_DATA - 1u) / FRAME_MAX_DATA;
    serial_payload_put_le32(lcd_screenshot_header + 8u, LCD_SCREENSHOT_VERSION);
    serial_payload_put_le32(lcd_screenshot_header + 12u, LCD_SCREENSHOT_WIDTH);
    serial_payload_put_le32(lcd_screenshot_header + 16u, LCD_SCREENSHOT_HEIGHT);
    serial_payload_put_le32(lcd_screenshot_header + 20u, LCD_SCREENSHOT_FB_LEN);
    serial_payload_put_le32(lcd_screenshot_header + 24u, LCD_SCREENSHOT_PAL_LEN);
    serial_payload_put_le32(lcd_screenshot_header + 28u, LCD_SCREENSHOT_PAYLOAD_LEN);
    serial_payload_put_le32(lcd_screenshot_header + 32u, lcd_screenshot_fb_crc);
    serial_payload_put_le32(lcd_screenshot_header + 36u, lcd_screenshot_pal_crc);
    serial_payload_put_le32(lcd_screenshot_header + 40u, FRAME_MAX_DATA);
    serial_payload_put_le32(lcd_screenshot_header + 44u, blocks);
    serial_payload_put_le32(lcd_screenshot_header + 48u, mode);
    serial_payload_put_le32(lcd_screenshot_header + 52u, encoded_len);
    lcd_screenshot_mode = mode;
    lcd_screenshot_total_bytes = LCD_SCREENSHOT_HEADER_LEN + encoded_len;
}


uint32_t lcd_screenshot_total(void) {
    return lcd_screenshot_total_bytes;
}


void lcd_screenshot_start(void) {
    lcd_screenshot_offset = 0u;
    lcd_screenshot_payload_init(&lcd_screenshot_payload, LCD_SCREENSHOT_PAL);
    lcd_screenshot_encoder_reset(LCD_SCREENSHOT_PAL);
}


void lcd_screenshot_read(uint8_t *dst, uint32_t len) {
    const uint8_t *fb = LCD_SCREENSHOT_FB;

    while (len-- != 0u) {
        if (lcd_screenshot_offset < LCD_SCREENSHOT_HEADER_LEN) *dst++ = lcd_screenshot_header[lcd_screenshot_offset];
        else if (lcd_screenshot_mode == LCD_SCREENSHOT_MODE_RAW) {
            *dst++ = *lcd_screenshot_payload.next;
            lcd_screenshot_payload_next(&lcd_screenshot_payload, fb);
        }
        else *dst++ = lcd_screenshot_encoder_next(fb);
        lcd_screenshot_offset++;
    }
}
