#include "client/status.h"
#include "client/backup_run.h"
#include "common/os.h"
#include "common/util.h"

#include <algorithm>
#include <set>

#ifdef _WIN32
#include "common/os_win.h"

#include <windows.h>
#include <shlobj.h>
#endif

int64_t backup_covered_since_ns(const GlobalConfig& g, const std::string& dir)
{
    int64_t since = INT64_MAX;
    for (const SiloStatus& s : silo_statuses(g, {dir})) since = std::min(since, s.never ? 0 : s.covered_since_ns);
    return since == INT64_MAX ? 0 : since;
}

void notify_backup_state_changed(const ScanResult& scan, int64_t since_ns)
{
#ifdef _WIN32
    // Above this, one global refresh is cheaper for Explorer.
    static const size_t MAX_ITEMS = 5000;
    std::set<std::string> dirs;
    std::vector<std::string> files;
    for (const DirJob& d : scan.dirs) {
        size_t before = files.size();
        for (const LocalEntry& e : d.entries)
            if (e.w.type != ENT_DIR && std::max(e.w.mtime_ns, e.ctime_ns) >= since_ns) files.push_back(e.local_path);
        if (files.size() == before) continue;
        for (std::string p = d.dir; dirs.insert(p).second && !path_equal(p, scan.top) && !is_root_path(p);)
            p = path_dirname(p);
        if (files.size() + dirs.size() > MAX_ITEMS) break;
    }
    if (files.empty()) return;
    // The overlay handler may have looked at the old state moments ago; let
    // its short-lived cache expire first (see overlay_state.cpp).
    os_sleep_ms(300);
    if (files.size() + dirs.size() > MAX_ITEMS) {
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
        return;
    }
    files.insert(files.end(), dirs.begin(), dirs.end());
    for (const std::string& f : files) SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW, os_wide_native(f).c_str(), nullptr);
    SHChangeNotify(0, SHCNF_FLUSHNOWAIT, nullptr, nullptr);
#else
    (void)scan;
    (void)since_ns;
#endif
}
