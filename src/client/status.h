// Has a file changed since it was last backed up? Used by `bup status` and by
// the icon overlays in Explorer and the Finder.
#pragma once

#include "client/config.h"
#include "client/scan.h"

#include <stdint.h>

#include <string>

// When a change is this recent or newer (unix ns), it is not on every enabled
// silo yet: the start of the oldest of the silos' latest successful backups
// that covered `dir`. 0 if some silo has none.
int64_t backup_covered_since_ns(const GlobalConfig& g, const std::string& dir);

// Tells the desktop's file manager that the state shown for these files may
// have changed: every entry of `scan` that was modified at or after
// `since_ns`, and the directories above. Windows only: on macOS,
// bup_ui watches the trees itself.
void notify_backup_state_changed(const ScanResult& scan, int64_t since_ns);
