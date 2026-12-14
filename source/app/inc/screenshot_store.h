// Normal screenshot and FPGA preview storage

#ifndef SCREENSHOT_STORE_H
#define SCREENSHOT_STORE_H

#include <stdint.h>

#define SCREENSHOT_RECORD_SIZE      0x800u
#define SCREENSHOT_NORMAL_SLOTS     60u
#define SCREENSHOT_PREVIEW_SLOTS    3u
#define SCREENSHOT_PREVIEW_BASE     60u
#define SCREENSHOT_PREVIEW_TAG_OFF  0x700u
#define SCREENSHOT_SAVE_FAILED      0xFFFFFFFFu

uint32_t screenshot_save_normal(int key);
uint32_t screenshot_save_preview(uint32_t fpga_slot, uint32_t sequence);
void screenshot_preview_poll(void);
uint32_t screenshot_preview_record(const uint8_t *record);
uint32_t screenshot_preview_info(const uint8_t *record, uint32_t *fpga_slot, uint32_t *sequence);
void app_screenshot_save(int key);
void app_screenshot_delete(uint8_t *list, uint32_t index);

#endif
