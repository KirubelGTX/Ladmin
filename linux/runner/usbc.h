// usbc.h — shared interface for the USB bulk transport layer.
// Same 4 functions on Android and PC. Android uses /proc + kernel module,
// PC uses libusb, both expose identical API to callers.
#ifndef USBC_H
#define USBC_H

#include <stdint.h>
#include <stddef.h>

#define USBC_TYPE_NORMAL   0x01
#define USBC_TYPE_STREAM   0x02

int  usbc_init(void);
int  usbc_send(uint8_t type, const void *buf, size_t len);
int  usbc_recv(uint8_t *type, void *buf, size_t maxlen);
void usbc_deinit(void);

#endif