// Live arbitrary waveform upload to signal generator FPGA LUT

#ifndef GEN_WAVE_H
#define GEN_WAVE_H

#include <stdint.h>

#define GEN_WAVE_LEN            256u
#define GEN_WAVE_REQ_MIN_LEN    2u
#define GEN_WAVE_STATUS_LEN     8u

#define GEN_WAVE_FLAG_COMMIT    0x01u
#define GEN_WAVE_FLAG_ENABLE    0x02u
#define GEN_WAVE_FLAG_RAW       0x04u
#define GEN_WAVE_FLAG_RESTORE   0x08u
#define GEN_WAVE_FLAG_DISABLE   0x10u
#define GEN_WAVE_FLAG_RESERVED  0xE0u

#define GEN_STATUS_ENABLED      0x01u
#define GEN_STATUS_CUSTOM       0x02u

uint8_t gen_wave_apply(uint8_t offset, uint8_t flags,
                       const uint8_t *samples, uint16_t len);
void gen_wave_status(uint8_t out[GEN_WAVE_STATUS_LEN]);
uint8_t gen_wave_is_custom(void);
void gen_wave_clear_custom(void);

#endif
