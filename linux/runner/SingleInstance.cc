// SingleInstance.cc — checks if another copy of ladmin is already alive.
// Runs "pidof ladmin" and ignores this process's own pid.
#include "SingleInstance.h"
#include <cstdio>
#include <unistd.h>

// OtherCopyAlive — true if "pidof ladmin" shows a pid that isn't mine; calls popen, fscanf, getpid, pclose.
bool OtherCopyAlive() {
  FILE* pipe = popen("pidof ladmin", "r");
  if (!pipe) return false;

  int pid = 0;
  bool found = false;
  while (fscanf(pipe, "%d", &pid) == 1) {
    if (pid != getpid()) found = true;
  }

  pclose(pipe);
  return found;
}
