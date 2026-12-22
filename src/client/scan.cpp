#include "client/scan.h"
#include "common/log.h"
#include "common/util.h"

#include <algorithm>
#include <set>

static bool hidden_excluded(const RuleChain& chain, const std::string& path, const FileInfo& fi)
{
    return fi.hidden && rules_excludes_hidden(chain, path);
}

bool scan_descends(const RuleChain& chain, const std::string& path, const FileInfo& fi)
{
    return fi.kind == FK_DIR && !hidden_excluded(chain, path, fi) && !rules_is_ignored(chain, path, true);
}

bool scan_selects(const RuleChain& chain, const std::string& path, const FileInfo& fi)
{
    if (fi.kind != FK_FILE && fi.kind != FK_SYMLINK) return false;
    if (hidden_excluded(chain, path, fi)) return false;
    if (rules_is_ignored(chain, path, false) || !rules_is_included(chain, path)) return false;
    return fi.kind == FK_SYMLINK || (!fi.cloud_only && !os_is_sparse(path, fi.size));
}

struct ScanCtx {
    std::string top;
    std::set<std::string> mounts;
    ScanResult* out;
    const std::atomic<bool>* cancel = nullptr;
};

static void note(ScanCtx* cx, const std::string& msg)
{
    cx->out->skipped++;
    cx->out->notes.push_back(msg);
    LOGD("scan: %s", msg.c_str());
}

static void scan_dir(ScanCtx* cx, const std::string& dir, RuleChain& chain, int64_t dir_mtime)
{
    if (cx->cancel && *cx->cancel) return;
    size_t levels_before = chain.levels.size();
    std::string err;
    if (dir != cx->top && !rules_push_dir(&chain, dir, &err)) note(cx, err + " (rules of this directory ignored)");

    std::vector<std::string> names, unusable;
    if (!os_list_dir(dir, &names, &unusable)) {
        note(cx, "cannot read directory " + native_path(dir) + ": " + errno_str());
        chain.levels.resize(levels_before);
        return;
    }
    for (const std::string& n : unusable)
        note(cx, "skipping " + native_path(path_join(dir, n)) + ": its name is not valid Unicode");
    std::sort(names.begin(), names.end());

    size_t job_index = cx->out->dirs.size();
    cx->out->dirs.emplace_back();
    cx->out->dirs[job_index].dir = dir;
    cx->out->dirs[job_index].mtime_ns = dir_mtime;
    std::vector<std::pair<std::string, int64_t>> subdirs;
    std::vector<LocalEntry> entries;

    for (const std::string& name : names) {
        if (name == ".bup") continue;
        std::string path = path_join(dir, name);
        FileInfo fi;
        if (!os_stat(path, false, &fi)) continue;  // vanished
        if (hidden_excluded(chain, path, fi)) continue;
        LocalEntry le;
        le.w.name = name;
        le.local_path = path;
        le.w.mtime_ns = fi.mtime_ns;
        le.w.btime_ns = fi.btime_ns;
        le.ctime_ns = fi.ctime_ns;

        if (fi.kind == FK_DIR || fi.kind == FK_MOUNT) {
            if (rules_is_ignored(chain, path, true)) continue;
            if (fi.kind == FK_MOUNT || cx->mounts.count(path)) {
                note(cx, "not following mount point " + native_path(path));
                continue;
            }
            le.w.type = ENT_DIR;
            entries.push_back(le);
            subdirs.push_back({path, le.w.mtime_ns});
        } else if (fi.kind == FK_FILE) {
            if (rules_is_ignored(chain, path, false) || !rules_is_included(chain, path)) continue;
            if (fi.cloud_only) {
                note(cx, "skipping cloud-only file " + native_path(path));
                continue;
            }
            if (os_is_sparse(path, fi.size)) {
                note(cx, "skipping sparse file " + native_path(path));
                continue;
            }
            le.w.type = ENT_FILE;
            le.w.size = fi.size;
            entries.push_back(le);
            cx->out->files++;
            cx->out->bytes += fi.size;
        } else if (fi.kind == FK_SYMLINK) {
            if (rules_is_ignored(chain, path, false) || !rules_is_included(chain, path)) continue;
            std::string target, resolved;
            if (!os_readlink(path, &target)) continue;
            bool ok = os_realpath(path, &resolved);
            if (!ok || path_is_within(resolved, cx->top)) {
                // Inside the tree (or dangling): preserve as a symlink. Absolute
                // targets inside the tree are rewritten relative so they keep
                // working inside the silo copy.
                if (ok && is_absolute_path(target)) target = relative_path(dir, resolved);
                le.w.type = ENT_SYMLINK;
                le.w.target = target;
                le.w.size = fi.link_to_dir ? 1 : 0;
                entries.push_back(le);
                continue;
            }
            FileInfo ti;
            if (!os_stat(path, true, &ti)) continue;
            if (ti.kind == FK_FILE && !ti.cloud_only) {
                // Points outside the backed-up tree: deep copy the content.
                le.w.type = ENT_FILE;
                le.w.size = ti.size;
                le.w.mtime_ns = ti.mtime_ns;
                le.w.btime_ns = ti.btime_ns;
                le.ctime_ns = ti.ctime_ns;
                le.follow = true;
                entries.push_back(le);
                cx->out->files++;
                cx->out->bytes += ti.size;
            } else {
                note(cx, "not following symlink " + native_path(path) + " -> " + native_path(target));
            }
        } else {
            note(cx, "skipping special file " + native_path(path));
        }
    }
    cx->out->dirs[job_index].entries = std::move(entries);
    for (auto& sd : subdirs) scan_dir(cx, sd.first, chain, sd.second);
    chain.levels.resize(levels_before);
}

bool scan_tree(const std::string& top_in, const RuleChain& chain_in, ScanResult* out, std::string* err,
               const std::atomic<bool>* cancel)
{
    std::string top = normalize_path(top_in);
    FileInfo fi;
    if (!os_stat(top, false, &fi) || fi.kind != FK_DIR) {
        *err = native_path(top) + " is not a directory";
        return false;
    }
    ScanCtx cx;
    cx.top = top;
    cx.out = out;
    cx.cancel = cancel;
    // Mount points are real paths, but `top` may lead through a symlink
    // (on macOS, /tmp is one).
    std::string real_top;
    if (!os_realpath(top, &real_top)) real_top = top;
    for (const std::string& m : os_mount_points()) {
        if (m == real_top || !path_is_within(m, real_top)) continue;
        cx.mounts.insert(path_join(top, path_below(m, real_top)));
    }
    out->top = top;
    RuleChain chain = chain_in;
    scan_dir(&cx, top, chain, fi.mtime_ns);
    if (cancel && *cancel) {
        *err = "backup cancelled";
        return false;
    }
    return true;
}
