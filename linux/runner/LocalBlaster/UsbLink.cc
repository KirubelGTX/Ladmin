// UsbLink.cc — defines the USB link state: g_linkMode switches the wire between pcap (LOCAL) and usbc.so (USB).
// LINK_USB covers both WAN (NetCon pipe, no usbc.so handle) and USB (usbc.so loaded). Boot calls pipe_link_start (WAN);
// SWITCH WAN / USB / LOCAL (in Commands.cc) flip it at runtime; all send paths + the listener read it.
#include "UsbLink.h"

std::atomic<int> g_linkMode(LINK_LOCAL);
void* g_usbc_handle = nullptr;
int (*g_usbc_init)(void) = nullptr;
int (*g_usbc_send_fn)(uint8_t, const void*, size_t) = nullptr;
int (*g_usbc_recv_fn)(uint8_t*, void*, size_t) = nullptr;
int (*g_usbc_deinit)(void) = nullptr;
