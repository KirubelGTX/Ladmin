// protocol.h — declares protocol_handle so layer2_engine.cpp can call it
// from on_packet after echo shield. protocol.cpp owns all drq/dhr/echo logic. 🧠
#pragma once
#include <string>

// function:protocol_handle — handles a raw packet, false means caller logs it. calls: see protocol.cc.
bool protocol_handle(const std::string& text);