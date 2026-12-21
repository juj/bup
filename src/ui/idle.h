// User idle time from the desktop session.
#pragma once

#include <stdint.h>

#include <string>

// Seconds since the last keyboard/mouse input, or -1 if the session does
// not tell. Asks GNOME's Mutter idle monitor, then the freedesktop
// screensaver interface (KDE and others).
int64_t session_idle_seconds(std::string* source);
