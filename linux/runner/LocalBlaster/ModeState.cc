// ModeState.cc — owns the global state machine variable "mode" and turns it into a readable name.
#include "ModeState.h"

// mode — global state machine variable, daemon checks this constantly to know what to do with incoming data.
std::atomic<Mode> mode(NAPPING);

// function:mode_name — converts the current Mode enum into a readable lowercase string for error/status replies. calls: nothing.
const char* mode_name() {
    switch (mode) {
        case NAPPING: return "napping";
        case WAITING_IFACE: return "waiting iface";
        case WAITING_SRC_MAC: return "waiting sender mac";
        case WAITING_DST_MAC: return "waiting receiver mac";
        case CONFIRM: return "confirm";
        case BLASTING: return "blasting";
        case PATH_WAITING: return "path waiting";
        case DAEMON_WAITING: return "daemon waiting";
        case FILE_SENDING: return "file sending";
        case FILE_RECEIVING: return "file receiving";
        case CONFIRMATION_WAIT: return "confirmation wait";
        default: return "unknown";
    }
}
