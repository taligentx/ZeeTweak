// Fast live 300-column waveform envelope snapshot

#ifndef ENVELOPE_H
#define ENVELOPE_H

#include <stdint.h>

#define ENVELOPE_VERSION      1u
#define ENVELOPE_HEADER_LEN   32u
#define ENVELOPE_COLUMNS      300u
#define ENVELOPE_SETTINGS_LEN 0x154u
#define ENVELOPE_MEAS_LEN     100u
#define ENVELOPE_STATE_LEN    (ENVELOPE_SETTINGS_LEN + 2u * ENVELOPE_MEAS_LEN)

#define ENVELOPE_FLAG_CH2     0x00000001u
#define ENVELOPE_FLAG_BUSY    0x00000002u
#define ENVELOPE_FLAG_ROLL    0x00000004u
#define ENVELOPE_FLAG_ZOOM    0x00000008u

void envelope_prepare(void);
uint32_t envelope_total(void);
void envelope_start(void);
void envelope_read(uint8_t *dst, uint32_t len);

#endif
