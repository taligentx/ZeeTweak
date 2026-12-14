#ifndef SERIAL_PAYLOAD_H
#define SERIAL_PAYLOAD_H

#include <stdint.h>

uint32_t serial_payload_crc32(uint32_t crc, uint8_t b);
void serial_payload_put_le32(uint8_t *p, uint32_t v);

#endif
