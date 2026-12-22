// bup client configuration.
//
// System-wide: ~/.bup/config.json
// {
//   "machine_name": "JOHN",              // default account name on silos (hostname)
//   "silos": [ { "name": "home", "host": "nas.lan", "port": 47474, "account": "JOHN",
//                "password": "...", "fingerprint": "SHA256:...", "enabled": true } ],
//   "global_ignore": ["*.pdb"],          // applied to every backup tree
//   "roots": ["/home/john/projects"],    // trees created with 'bup include', for 'backup --all'
//   "schedule": { "enabled": true,        // automatic backups by bup_ui
//                 "interval_hours": 24,   // back up this often...
//                 "idle_minutes": 30,     // ...once the user has been idle this long
//                 "retry_minutes": 60 }   // after a failed run, try again this soon
// }
//
// Per directory tree: <dir>/.bup/config.json
// {
//   "include": ["*"],                     // what to back up (git-style patterns)
//   "ignore":  ["*.pdb", "build/"],       // what to leave out ("!pat" re-includes)
//   "back_up_hidden": true                // false leaves out files and folders with the
//                                         // hidden attribute (NTFS on Windows only).
//                                         // Unset: as in the enclosing tree, or else true
// }
// Because ~/.bup is itself a ".bup" directory, ~/.bup/config.json may also
// carry these keys for the home directory tree.
#pragma once

#include <stdint.h>

#include <optional>
#include <string>
#include <vector>

struct SiloEntry {
    std::string name;
    std::string host;
    uint16_t port = 0;
    std::string account;
    std::string password;
    std::string fingerprint;
    bool enabled = true;
};

struct ScheduleConfig {
    bool enabled = true;
    double interval_hours = 24;
    int idle_minutes = 30;
    int retry_minutes = 60;
};

struct GlobalConfig {
    std::string path;
    std::string machine_name;
    std::vector<SiloEntry> silos;
    std::vector<std::string> global_ignore;
    std::vector<std::string> roots;
    ScheduleConfig schedule;
    // Directory-level keys of ~/.bup/config.json are preserved untouched.
    std::string extra_json;
};

struct DirConfig {
    std::string dir;   // directory containing .bup/
    std::string path;  // .../.bup/config.json
    std::vector<std::string> include;
    std::vector<std::string> ignore;
    std::optional<bool> back_up_hidden;
    std::string extra_json;  // unknown keys, preserved on save
};

std::string global_config_path();
bool load_global_config(GlobalConfig* cfg, std::string* err);
bool save_global_config(const GlobalConfig& cfg, std::string* err);

// Loads <dir>/.bup/config.json. A missing file yields an empty config and
// returns true; a malformed one returns false.
bool load_dir_config(const std::string& dir, DirConfig* cfg, std::string* err);
bool save_dir_config(const DirConfig& cfg, std::string* err);

bool has_bup_dir(const std::string& dir);
