// Which backup state does Explorer show for a file or folder?
#pragma once

#include <string>

enum OverlayState {
    OVERLAY_NONE,     // not backed up (outside every tree, ignored, special file)
    OVERLAY_OK,       // on every enabled silo in its current form
    OVERLAY_PENDING,  // new or changed since the last successful backup
};

// `path` in bup's form ("C:/dir/file"). Fast enough for Explorer to call for
// every item it shows: paths outside backup trees cost no disk access.
//
// A folder is PENDING if any selected file below it is. Finding that out can
// take a while, so a background thread does it: the first call for a folder
// returns NONE (later calls: the previous answer), and Explorer is notified
// when the answer changes.
OverlayState overlay_state(const std::string& path);
