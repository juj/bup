// Which backup state does Explorer or the Finder show for a file or folder?
#pragma once

#include <string>
#include <vector>

enum OverlayState {
    OVERLAY_NONE,     // not backed up (outside every tree, ignored, special file)
    OVERLAY_OK,       // on every enabled silo in its current form
    OVERLAY_PENDING,  // new or changed since the last successful backup
};

// `path` in bup's form ("C:/dir/file"). Fast enough to call for every
// item that is shown: paths outside backup trees cost no disk access.
//
// A folder is PENDING if any selected file below it is. Finding that out can
// take a while, so a background thread does it: the first call for a folder
// returns NONE (later calls: the previous answer). When the answer changes,
// Explorer is notified; on macOS, the function set below is called.
OverlayState overlay_state(const std::string& path);

#ifdef __APPLE__
// The backup trees, if there is a silo to back them up to.
std::vector<std::string> overlay_trees();
// Called on a background thread when the state of some folder has changed.
// Set it before the first call of overlay_state().
void overlay_set_listener(void (*changed)());
// Something changed directly in `dir`; "" if it can be anything, such as a
// configuration. Folders are only looked at again after this, or after a while.
void overlay_files_changed(const std::string& dir);
#endif
