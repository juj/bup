#include "overlay/overlay_state.h"
#include "client/config.h"
#include "client/backup_run.h"
#include "client/rules.h"
#include "client/scan.h"
#include "client/status.h"
#include "common/os.h"
#include "common/util.h"

#ifdef _WIN32
#include "common/os_win.h"

#include <windows.h>
#include <shlobj.h>
#else
#include <pthread.h>
#endif

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

// How long configuration and backup logs are trusted before their timestamps
// are looked at again. notify_backup_state_changed() waits longer than this.
static const double RECHECK_S = 0.2;
// A folder's state is recomputed when it is asked for and older than this, or
// than FOLDER_COST times what it took to compute, whichever is longer.
static const double FOLDER_AGE_S = 3.0;
static const double FOLDER_COST = 20.0;
#ifdef __APPLE__
// Without a reported change, only after this time: network volumes do not
// report the changes that other computers make.
static const double FOLDER_UNCHANGED_AGE_S = 60.0;
#endif

struct PathLess {
    bool operator()(const std::string& a, const std::string& b) const { return os_name_compare(a, b) < 0; }
};

// ---- configuration -----------------------------------------------------------------

struct Config {
    GlobalConfig g;
    std::vector<std::string> trees;
    bool usable = false;  // some silo is enabled
};

// What applies to the entries directly inside one directory.
struct DirRules {
    std::string stamp;
    double checked = 0;
    bool selected = false;  // a backup descends into this directory
    RuleChain chain;
    int64_t covered_since_ns = 0;
};

static std::mutex g_mu;  // guards everything below
static std::shared_ptr<const Config> g_cfg;
static std::string g_cfg_stamp;
static double g_cfg_checked = -1;
static double g_reported_change = -1;  // see overlay_files_changed(); looked at again if older
static std::map<std::string, std::shared_ptr<const DirRules>, PathLess> g_dirs;

static std::string file_stamp(const std::string& path)
{
    FileInfo fi;
    if (!os_stat(path, true, &fi)) return "-;";
    return std::to_string(fi.mtime_ns) + "," + std::to_string(fi.size) + ";";
}

static std::shared_ptr<const Config> current_config()
{
    double now = monotonic_seconds();
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_cfg && now - g_cfg_checked < RECHECK_S && g_cfg_checked > g_reported_change) return g_cfg;
    g_cfg_checked = now;
    std::string stamp = file_stamp(global_config_path());
    if (g_cfg && stamp == g_cfg_stamp) return g_cfg;
    auto c = std::make_shared<Config>();
    std::string err;
    if (load_global_config(&c->g, &err)) {
        c->trees = registered_trees(c->g);
        for (const SiloEntry& s : c->g.silos) c->usable |= s.enabled;
    }
    g_cfg = c;
    g_cfg_stamp = stamp;
    g_dirs.clear();
    return g_cfg;
}

static const std::string* tree_of(const Config& c, const std::string& path)
{
    for (const std::string& t : c.trees)
        if (path_is_within(path, t)) return &t;
    return nullptr;
}

static std::shared_ptr<const DirRules> rules_for(const Config& c, const std::string& tree, const std::string& dir)
{
    std::shared_ptr<const DirRules> old;
    double now = monotonic_seconds();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_dirs.find(dir);
        if (it != g_dirs.end()) old = it->second;
        if (old && now - old->checked < RECHECK_S && old->checked > g_reported_change) return old;
    }

    auto r = std::make_shared<DirRules>();
    std::vector<std::string> chain = path_chain(dir);
    for (const std::string& d : chain)
        r->stamp += file_stamp(path_join(d, ".bup/config.json")) + file_stamp(path_join(d, ".bup/bup.log"));
    if (old && old->stamp == r->stamp) {
        *r = *old;
    } else {
        std::string err;
        r->selected = rules_build_chain(dir, c.g.global_ignore, &r->chain, &err) && r->chain.has_includes();
        for (const std::string& d : chain) {
            if (!r->selected || !path_is_within(d, tree) || path_equal(d, tree)) continue;
            FileInfo fi;
            r->selected = os_stat(d, false, &fi) && scan_descends(r->chain, d, fi);
        }
        if (r->selected) r->covered_since_ns = backup_covered_since_ns(c.g, dir);
    }
    r->checked = now;
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_dirs.size() > 2000) g_dirs.clear();
    g_dirs[dir] = r;
    return r;
}

// ---- files --------------------------------------------------------------------------

static OverlayState file_state(const DirRules& r, const std::string& path, FileInfo fi)
{
    if (!r.selected || !scan_selects(r.chain, path, fi)) return OVERLAY_NONE;
    int64_t changed = std::max(fi.mtime_ns, fi.ctime_ns);
    if (fi.kind == FK_SYMLINK && !fi.link_to_dir) {
        FileInfo target;  // its content is what may be backed up
        if (os_stat(path, true, &target)) changed = std::max(changed, std::max(target.mtime_ns, target.ctime_ns));
    }
    return changed >= r.covered_since_ns ? OVERLAY_PENDING : OVERLAY_OK;
}

// ---- folders ------------------------------------------------------------------------

struct FolderState {
    OverlayState state = OVERLAY_NONE;
    double computed = -1;  // time, < 0: never
    double cost = 0;
    bool dirty = false;  // a change was reported since
};

static std::mutex g_folder_mu;
static std::condition_variable g_folder_cv;
static std::map<std::string, FolderState, PathLess> g_folders;
static std::multimap<double, std::string> g_queue;  // by the time at which to look at the folder
static std::set<std::string, PathLess> g_queued;
static bool g_worker_started;

// Worst state of the files below `dir`; stops at the first pending one.
static OverlayState walk(const Config& c, const std::string& tree, const std::string& dir)
{
    auto r = rules_for(c, tree, dir);
    if (!r->selected) return OVERLAY_NONE;
    std::vector<std::string> names, subdirs;
    if (!os_list_dir(dir, &names)) return OVERLAY_NONE;
    OverlayState worst = OVERLAY_NONE;
    for (const std::string& n : names) {
        std::string p = path_join(dir, n);
        FileInfo fi;
        if (!os_stat(p, false, &fi)) continue;
        if (fi.kind == FK_DIR) {
            if (scan_descends(r->chain, p, fi)) subdirs.push_back(p);
            continue;
        }
        worst = std::max(worst, file_state(*r, p, fi));
        if (worst == OVERLAY_PENDING) return worst;
    }
    for (const std::string& d : subdirs) {
        worst = std::max(worst, walk(c, tree, d));
        if (worst == OVERLAY_PENDING) return worst;
    }
    return worst;
}

#ifdef _WIN32
static void folder_changed(const std::string& dir)
{
    SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW, os_wide_native(dir).c_str(), nullptr);
}
#else
static void (*g_listener)();
static void folder_changed(const std::string&)
{
    if (g_listener) g_listener();
}
#endif

static void worker_main()
{
    // Low CPU, disk and memory priority: this only decorates icons.
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
#elif defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
    for (;;) {
        std::string dir;
        {
            std::unique_lock<std::mutex> lk(g_folder_mu);
            for (;;) {
                double wait = g_queue.empty() ? 3600 : g_queue.begin()->first - monotonic_seconds();
                if (wait <= 0) break;
                g_folder_cv.wait_for(lk, std::chrono::duration<double>(wait));
            }
            dir = g_queue.begin()->second;
            g_queue.erase(g_queue.begin());
            g_folders[dir].dirty = false;  // changes from now on count again
        }
        FolderState f;
        double start = monotonic_seconds();
        try {
            auto c = current_config();
            const std::string* tree = tree_of(*c, dir);
            if (tree && c->usable) f.state = walk(*c, *tree, dir);
        } catch (...) {
        }
        f.computed = monotonic_seconds();
        f.cost = f.computed - start;
        bool changed;
        {
            std::lock_guard<std::mutex> lk(g_folder_mu);
            if (g_folders.size() > 5000) g_folders.clear();
            FolderState& cur = g_folders[dir];
            changed = cur.state != f.state;
            f.dirty = cur.dirty;
            cur = f;
            g_queued.erase(dir);
        }
        if (changed) folder_changed(dir);
    }
}

static OverlayState folder_state(const std::string& dir)
{
    std::lock_guard<std::mutex> lk(g_folder_mu);
    FolderState f;
    auto it = g_folders.find(dir);
    if (it != g_folders.end()) f = it->second;
    double now = monotonic_seconds();
    double due = f.computed < 0 ? now : f.computed + std::max(FOLDER_AGE_S, f.cost * FOLDER_COST);
#ifdef __APPLE__
    // Nobody asks again without a reason, so a change that comes too early is
    // looked at later.
    bool look = f.computed < 0 || f.dirty || now >= std::max(due, f.computed + FOLDER_UNCHANGED_AGE_S);
#else
    bool look = now >= due;
#endif
    if (look && g_queued.insert(dir).second) {
        if (!g_worker_started) {
#ifdef _WIN32
            // The thread lives as long as the process, so the DLL must too.
            HMODULE self;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                               (const wchar_t*)&worker_main, &self);
#endif
            std::thread(worker_main).detach();
            g_worker_started = true;
        }
        g_queue.emplace(due, dir);
        g_folder_cv.notify_one();
    }
    return f.state;
}

// ---------------------------------------------------------------------------------------

OverlayState overlay_state(const std::string& path)
{
    auto c = current_config();
    if (!c->usable) return OVERLAY_NONE;
    const std::string* tree = tree_of(*c, path);
    if (!tree) return OVERLAY_NONE;
    FileInfo fi;
    if (!os_stat(path, false, &fi)) return OVERLAY_NONE;
    if (path_equal(path, *tree)) return fi.kind == FK_DIR ? folder_state(path) : OVERLAY_NONE;
    auto r = rules_for(*c, *tree, path_dirname(path));
    if (!r->selected) return OVERLAY_NONE;
    if (fi.kind == FK_DIR) return scan_descends(r->chain, path, fi) ? folder_state(path) : OVERLAY_NONE;
    return file_state(*r, path, fi);
}

#ifdef __APPLE__
std::vector<std::string> overlay_trees()
{
    auto c = current_config();
    return c->usable ? c->trees : std::vector<std::string>();
}

void overlay_set_listener(void (*changed)()) { g_listener = changed; }

void overlay_files_changed(const std::string& dir)
{
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_reported_change = monotonic_seconds();
    }
    std::lock_guard<std::mutex> lk(g_folder_mu);
    if (dir.empty()) {
        for (auto& f : g_folders) f.second.dirty = true;
        return;
    }
    for (std::string d = dir;; d = path_dirname(d)) {
        auto it = g_folders.find(d);
        if (it != g_folders.end()) it->second.dirty = true;
        if (is_root_path(d)) break;
    }
}
#endif
