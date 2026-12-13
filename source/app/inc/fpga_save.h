// FPGA waveform save and download

#ifndef FPGA_SAVE_H
#define FPGA_SAVE_H

#include <stdint.h>

void fpga_save_poll(void);
void fpga_save_invalidate(uint32_t slot);
uint32_t fpga_save_send_capture(uint32_t slot, uint32_t sequence);

#endif
