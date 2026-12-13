// Notification.cc — permanent desktop toast poster for Ladmin, via the
// standard freedesktop.org D-Bus notification service (works on KDE, GNOME,
// XFCE, etc out of the box). Any C++ file calls Notification::post(msg) to
// show a popup. notification_post() is the extern "C" wrapper so Dart FFI
// can trigger it too. Pure C++ only. 🧠
#include "Notification.h"
#include <string>
#include <cstdio>
#include <cstdlib>
#include <csignal>

// function:escape_single_quotes — escapes single quotes for shell safety. 🛡️
static std::string escape_single_quotes(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    return out;
}

// function:resolve_user — resolves username + uid for pkexec context.
// fills outUid and outUsername. calls: getenv, popen.
static void resolve_user(std::string& outUid, std::string& outUsername) {
    const char* pkexecUid = getenv("PKEXEC_UID");
    outUid = pkexecUid ? std::string(pkexecUid) : "1000";

    if (pkexecUid && *pkexecUid) {
        FILE* pipe = popen(("id -nu " + outUid).c_str(), "r");
        if (pipe) {
            char buf[256];
            if (fgets(buf, sizeof(buf), pipe)) outUsername = buf;
            pclose(pipe);
            while (!outUsername.empty() &&
                   (outUsername.back() == '\n' || outUsername.back() == '\r'))
                outUsername.pop_back();
        }
    }
}

// function:build_sudo_prefix — builds "sudo -u <user> DBUS=... " prefix
// so D-Bus calls work from root pkexec context. calls: resolve_user.
static std::string build_sudo_prefix(const std::string& uid,
                                     const std::string& username) {
    if (username.empty()) return "";
    return "sudo -u " + username +
           " DBUS_SESSION_BUS_ADDRESS='unix:path=/run/user/" + uid + "/bus' ";
}

// function:post — sends msg as a desktop popup via notify-send shell command.
// calls: system, getenv.
void Notification::post(const char* message) {
    std::string safeMsg = (message && *message) ? message : " ";
    std::string escaped = escape_single_quotes(safeMsg);

    std::string uid, username;
    resolve_user(uid, username);
    std::string prefix = build_sudo_prefix(uid, username);

    std::string cmd = prefix + "notify-send 'Ladmin' '" + escaped + "'";

    void (*oldSigpipe)(int) = signal(SIGPIPE, SIG_DFL);
    system(cmd.c_str());
    signal(SIGPIPE, oldSigpipe);
}

// function:postRich — sends a rich desktop notification with icon + optional
// big image via gdbus call to org.freedesktop.Notifications directly.
// icon is passed as image-path hint, big image as image-path override.
// falls back to plain post() if gdbus call fails. calls: system, getenv.
//
// D-Bus Notify signature:
// Notify(app_name, replaces_id, app_icon, summary, body, actions, hints, timeout)
// hints we use:
//   image-path (s) — big picture shown in notification body 🖼️
//   (icon is passed as app_icon arg directly) 🔔
void Notification::postRich(const char* appName,
                             const char* message,
                             const char* iconPath,
                             const char* imagePath) {
    std::string safeApp  = (appName  && *appName)  ? appName  : "Ladmin";
    std::string safeMsg  = (message  && *message)  ? message  : " ";
    std::string safeIcon = (iconPath && *iconPath) ? iconPath : "";
    std::string safeImg  = (imagePath && *imagePath) ? imagePath : "";

    std::string escapedApp  = escape_single_quotes(safeApp);
    std::string escapedMsg  = escape_single_quotes(safeMsg);
    std::string escapedIcon = escape_single_quotes(safeIcon);
    std::string escapedImg  = escape_single_quotes(safeImg);

    std::string uid, username;
    resolve_user(uid, username);
    std::string prefix = build_sudo_prefix(uid, username);

    // build hints dict — image-path for big picture if provided 🖼️
    // D-Bus dict format: {'key': <'value'>, ...}
    std::string hints = "{}";
    if (!safeImg.empty()) {
        hints = "{'image-path': <'" + escapedImg + "'>}";
    }

    // gdbus call to org.freedesktop.Notifications Notify method 📡
    // args: app_name  replaces_id  app_icon  summary  body  actions  hints  timeout(-1=default)
    std::string cmd = prefix +
        "gdbus call --session "
        "--dest org.freedesktop.Notifications "
        "--object-path /org/freedesktop/Notifications "
        "--method org.freedesktop.Notifications.Notify "
        "'" + escapedApp  + "' "   // app_name
        "0 "                        // replaces_id (0 = new notif)
        "'" + escapedIcon + "' "   // app_icon (icon path) 🔔
        "'" + escapedApp  + "' "   // summary
        "'" + escapedMsg  + "' "   // body
        "[] "                       // actions (empty)
        + hints + " "              // hints dict
        "-- -1"                     // timeout (-1 = default, -- stops flag parsing)
        " > /dev/null 2>&1";

    void (*oldSigpipe)(int) = signal(SIGPIPE, SIG_DFL);
    int ret = system(cmd.c_str());
    signal(SIGPIPE, oldSigpipe);

    // fallback to plain notify-send if gdbus failed 😬
    if (ret != 0) {
        post(message);
    }
}

// function:notification_post — extern "C" wrapper so Dart FFI can call
// Notification::post directly. calls: Notification::post.
extern "C" __attribute__((visibility("default"))) void notification_post(const char* message) {
    Notification::post(message);
}

// function:notification_post_rich — extern "C" wrapper so Dart FFI can call
// Notification::postRich directly. calls: Notification::postRich.
extern "C" __attribute__((visibility("default"))) void notification_post_rich(
        const char* appName,
        const char* message,
        const char* iconPath,
        const char* imagePath) {
    Notification::postRich(appName, message, iconPath, imagePath);
}