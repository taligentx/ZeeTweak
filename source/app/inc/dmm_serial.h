// Sends DMM data as FS9922-style frames

#ifndef DMM_SERIAL_H
#define DMM_SERIAL_H

#include <stdint.h>

uint32_t dmm_serial_flush(uint32_t *timer);
void dmm_serial_poll(void);

#endif
