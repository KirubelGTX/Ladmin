// ModeState.h — the Mode enum (daemon state machine) plus the global mode variable and mode_name().
#pragma once
#include <atomic>

enum Mode {
    NAPPING,
    WAITING_IFACE,
    WAITING_SRC_MAC,
    WAITING_DST_MAC,
    CONFIRM,
    BLASTING,
    PATH_WAITING,
    DAEMON_WAITING,
    FILE_SENDING,
    FILE_RECEIVING,
    CONFIRMATION_WAIT
};

extern std::atomic<Mode> mode;
const char* mode_name();
