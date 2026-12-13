// Serial protocol

#ifndef SERIAL_PROTOCOL_H
#define SERIAL_PROTOCOL_H

#include <stdint.h>

void serial_protocol_poll(void);
uint32_t serial_protocol_host_connected(void);

#endif
