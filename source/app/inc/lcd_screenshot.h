// Sends a screenshot of the current LCD display

#ifndef LCD_SCREENSHOT_H
#define LCD_SCREENSHOT_H

#include <stdint.h>

#define LCD_SCREENSHOT_WIDTH        320u
#define LCD_SCREENSHOT_HEIGHT       240u
#define LCD_SCREENSHOT_FB_LEN       (LCD_SCREENSHOT_WIDTH * LCD_SCREENSHOT_HEIGHT)
#define LCD_SCREENSHOT_PAL_LEN      512u
#define LCD_SCREENSHOT_VERSION      7u
#define LCD_SCREENSHOT_HEADER_LEN   64u
#define LCD_SCREENSHOT_PAYLOAD_LEN  (LCD_SCREENSHOT_PAL_LEN + LCD_SCREENSHOT_FB_LEN)
#define LCD_SCREENSHOT_MODE_RAW     0u
#define LCD_SCREENSHOT_MODE_RLE     1u

void lcd_screenshot_prepare(void);
uint32_t lcd_screenshot_total(void);
void lcd_screenshot_start(void);
void lcd_screenshot_read(uint8_t *dst, uint32_t len);

#endif
