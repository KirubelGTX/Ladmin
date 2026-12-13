// dart_bridge_init.cc — shared Dart API dynamic-linking setup for Ladmin.
// Any file that posts messages to Dart via Dart_PostCObject_DL (packet
// sniffing, Bluetooth, etc) needs this initialized once at startup first.
// Neutral file, owned by no single feature. Pure C++ only, no Flutter. 🧠
#include "dart_api_dl.h"

// function:InitDartApiDL — initializes the Dart API dynamic linking layer so C++ can post messages to Dart ports. calls: Dart_InitializeApiDL.
extern "C" __attribute__((visibility("default"))) intptr_t InitDartApiDL(void* data) {
    return Dart_InitializeApiDL(data);
}