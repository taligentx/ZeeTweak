// Sends DMM data as FS9922-style frames

#ifndef DMM_SERIAL_H
#define DMM_SERIAL_H

#include <stdint.h>

#define DMM_FS9922_LEN      14u
#define DMM_FLAG_VALID      0x01u
#define DMM_FLAG_ENABLED    0x02u
#define DMM_FLAG_FULLSCREEN 0x04u

uint32_t dmm_serial_flush(uint32_t *timer);
void dmm_serial_poll(void);
uint8_t dmm_serial_snapshot(uint8_t *out_packet, uint8_t *out_mode);

#endif
