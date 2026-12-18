// UsbLink.h — USB link mode state: LinkMode enum, g_linkMode and the usbc.so function pointers.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstddef>

enum LinkMode { LINK_LOCAL = 0, LINK_USB = 1 };
extern std::atomic<int> g_linkMode;
extern void* g_usbc_handle;
extern int (*g_usbc_init)(void);
extern int (*g_usbc_send_fn)(uint8_t, const void*, size_t);
extern int (*g_usbc_recv_fn)(uint8_t*, void*, size_t);
extern int (*g_usbc_deinit)(void);
