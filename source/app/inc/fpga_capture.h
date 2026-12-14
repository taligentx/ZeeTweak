// FPGA waveform live capture

#ifndef FPGA_CAPTURE_H
#define FPGA_CAPTURE_H

#include <stdint.h>

void fpga_capture_prepare(void);
uint32_t fpga_capture_total(void);
void fpga_capture_start(void);
void fpga_capture_read(uint8_t *dst, uint32_t len);
uint32_t fpga_capture_busy(void);

#endif
