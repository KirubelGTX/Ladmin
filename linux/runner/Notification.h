// Notification.h — declares Notification::post so any C++ file can show a
// desktop toast with one call. 🔔
#pragma once

namespace Notification {
    // function:post — call this with any message to show it as a desktop toast.
    void post(const char* message);

    // function:postRich — call this with icon path + optional image path to show
    // a rich desktop toast with icon and big picture via D-Bus. 🖼️
    void postRich(const char* appName, const char* message,
                  const char* iconPath, const char* imagePath);
}