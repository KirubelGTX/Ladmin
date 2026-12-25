// main.cc — Ladmin entry point: relaunches as root, quits if another copy is alive,
// then starts SocketManager and runs the GTK app.
#include "my_application.h"
#include "SingleInstance.h"
#include <gtk/gtk.h>
#include <unistd.h>

// forward declaration from SocketManager.cc 🔗
extern "C" void Create();
#include <cstdlib>
#include <cstdio>
#include <vector>
#include <string>

// function:relaunch_as_root — if not already root, re-executes this same binary via pkexec, passing through DISPLAY and XAUTHORITY so the GUI can still open as root. If pkexec fails or is cancelled, quits entirely rather than running unprivileged. calls: geteuid, readlink, getenv, execvp, exit.
static void relaunch_as_root(int argc, char** argv) {
  if (geteuid() == 0) return; // already root, nothing to do

  char selfPath[4096];
  ssize_t len = readlink("/proc/self/exe", selfPath, sizeof(selfPath) - 1);
  if (len == -1) {
    fprintf(stderr, "Ladmin: could not resolve own path, cannot elevate — quitting\n");
    exit(1);
  }
  selfPath[len] = '\0';

  const char* display = getenv("DISPLAY");
  const char* xauthority = getenv("XAUTHORITY");
  const char* dbusAddr = getenv("DBUS_SESSION_BUS_ADDRESS");
  const char* waylandDisplay = getenv("WAYLAND_DISPLAY");
  const char* xdgRuntimeDir = getenv("XDG_RUNTIME_DIR");

  std::string displayArg = std::string("DISPLAY=") + (display ? display : ":0");
  std::string xauthArg = std::string("XAUTHORITY=") + (xauthority ? xauthority : "");
  // fallback matches the standard XDG session bus socket path if the var isn't set 🚌
  std::string dbusArg = std::string("DBUS_SESSION_BUS_ADDRESS=") +
      (dbusAddr ? dbusAddr : ("unix:path=/run/user/" + std::to_string(getuid()) + "/bus"));
  // wl-paste (clipboard_watcher.cc) needs these two to find the Wayland socket as root 📋
  std::string waylandArg = std::string("WAYLAND_DISPLAY=") + (waylandDisplay ? waylandDisplay : "wayland-0");
  // fallback matches the standard per-user XDG runtime dir path if the var isn't set 📁
  std::string xdgRuntimeArg = std::string("XDG_RUNTIME_DIR=") +
      (xdgRuntimeDir ? xdgRuntimeDir : ("/run/user/" + std::to_string(getuid())));

  std::vector<const char*> newArgv;
  newArgv.push_back("pkexec");
  newArgv.push_back("env");
  newArgv.push_back(displayArg.c_str());
  newArgv.push_back(xauthArg.c_str());
  newArgv.push_back(dbusArg.c_str());
  newArgv.push_back(waylandArg.c_str());
  newArgv.push_back(xdgRuntimeArg.c_str());
  newArgv.push_back(selfPath);
  for (int i = 1; i < argc; i++) newArgv.push_back(argv[i]);
  newArgv.push_back(nullptr);

  execvp("pkexec", const_cast<char* const*>(newArgv.data()));

  // execvp only returns on failure — pkexec missing, denied, or cancelled 💀
  fprintf(stderr, "Ladmin: root elevation failed or was cancelled — quitting\n");
  exit(1);
}



// main — starts Ladmin; calls relaunch_as_root, OtherCopyAlive, Create, my_application_new, g_application_run.
int main(int argc, char** argv) {

  relaunch_as_root(argc, argv);

  if (OtherCopyAlive()) return 0; // another ladmin lives, bye 🚪

  Create(); // start SocketManager on /data/admin/mainsocket 🔌

  g_autoptr(MyApplication) app = my_application_new();
  return g_application_run(G_APPLICATION(app), argc, argv);
}