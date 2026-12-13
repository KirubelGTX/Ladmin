// protocol.h — declares protocol_handle so layer2_engine.cpp can call it
// from on_packet after echo shield. protocol.cpp owns all drq/dhr/echo logic. 🧠
#pragma once
#include <string>

// function:protocol_handle — call this from on_packet with the raw packet text.
// returns true if packet was handled by protocol, false if caller should log it raw.
bool protocol_handle(const std::string& text);