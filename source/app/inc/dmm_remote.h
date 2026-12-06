// Sends DMM data as FS9922-style frames

#ifndef DMM_REMOTE_H
#define DMM_REMOTE_H

#include <stdint.h>

#define DMM_FS9922_LEN      14u
#define DMM_FLAG_VALID      0x01u
#define DMM_FLAG_ENABLED    0x02u
#define DMM_FLAG_FULLSCREEN 0x04u

uint32_t dmm_remote_flush(uint32_t *timer);
void dmm_remote_baud_poll(void);
uint8_t dmm_remote_snapshot(uint8_t *out_packet, uint8_t *out_mode);

#endif
