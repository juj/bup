// How the Finder extension (finder_sync.mm) and bup_ui (finder.mm) talk.
//
// The extension runs in a sandbox and cannot read the backup trees. It asks
// bup_ui through a message port named bup_instance_name() + ".finder". When
// states may have changed, bup_ui posts a distributed notification of the same
// name, and the extension asks again about all that is on the screen.
#pragma once

#include "common/os.h"
#include "common/sha256.h"
#include "common/util.h"

#include <string>

enum FinderMessage {
    FINDER_TREES = 1,   // reply: the backup trees, each followed by a 0 byte
    FINDER_STATES = 2,  // paths, each followed by a 0 byte; reply: one FinderState per path
};

enum FinderState : char { FINDER_NONE = 'n', FINDER_OK = 'o', FINDER_PENDING = 'p' };

// Entry of the extension's Info.plist with the port's name.
#define FINDER_PORT_KEY @"BupPort"

// Unique per home directory, so that tests do not meet the user's bup_ui.
inline std::string bup_instance_name()
{
    std::string home = os_fold_case(home_dir());
    return "io.github.juj.bup." + sha256_bytes(home.data(), home.size()).hex().substr(0, 16);
}

inline std::string finder_port_name() { return bup_instance_name() + ".finder"; }
