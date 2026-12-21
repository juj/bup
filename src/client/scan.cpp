#include "client/scan.h"
#include "common/log.h"
#include "common/util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <set>

static int64_t ts_ns(const struct statx_timestamp& t) { return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec; }

static bool do_statx(const std::string& path, bool follow, struct statx* sx)
{
    unsigned mask = STATX_BASIC_STATS | STATX_BTIME;
    return statx(AT_FDCWD, path.c_str(), follow ? 0 : AT_SYMLINK_NOFOLLOW, mask, sx) == 0;
}

static int64_t btime_of(const struct statx& sx) { return (sx.stx_mask & STATX_BTIME) ? ts_ns(sx.stx_btime) : 0; }

// A file with holes (sparse) is skipped as required. Compressed files on
// btrfs report fewer blocks but no holes, so SEEK_HOLE is the reliable test.
static bool is_sparse(const std::string& path, uint64_t size)
{
    if (size == 0) return false;
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    off_t hole = lseek(fd, 0, SEEK_HOLE);
    close(fd);
    return hole >= 0 && (uint64_t)hole < size;
}

static std::string unescape_mountinfo(const std::string& s)
{
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\\' && i + 3 < s.size() && isdigit((unsigned char)s[i + 1])) {
            out += (char)strtol(s.substr(i + 1, 3).c_str(), nullptr, 8);
            i += 3;
        } else {
            out += s[i];
        }
    }
    return out;
}

std::vector<std::string> list_mount_points()
{
    std::vector<std::string> out;
    std::string text;
    if (!read_whole_file("/proc/self/mountinfo", &text)) return out;
    size_t i = 0;
    while (i < text.size()) {
        size_t j = text.find('\n', i);
        if (j == std::string::npos) j = text.size();
        std::string line = text.substr(i, j - i);
        i = j + 1;
        // id parent major:minor root mountpoint ...
        size_t p = 0;
        for (int field = 0; field < 4 && p != std::string::npos; field++) p = line.find(' ', p + 1);
        if (p == std::string::npos) continue;
        size_t e = line.find(' ', p + 1);
        out.push_back(unescape_mountinfo(line.substr(p + 1, e - p - 1)));
    }
    return out;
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

    DIR* d = opendir(dir.c_str());
    if (!d) {
        note(cx, "cannot read directory " + dir + ": " + errno_str());
        chain.levels.resize(levels_before);
        return;
    }
    std::vector<std::string> names;
    struct dirent* de;
    while ((de = readdir(d)) != nullptr) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        names.push_back(de->d_name);
    }
    closedir(d);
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
        struct statx sx;
        if (!do_statx(path, false, &sx)) continue;  // vanished
        LocalEntry le;
        le.w.name = name;
        le.local_path = path;
        le.w.mtime_ns = ts_ns(sx.stx_mtime);
        le.w.btime_ns = btime_of(sx);
        le.ctime_ns = ts_ns(sx.stx_ctime);

        if (S_ISDIR(sx.stx_mode)) {
            if (rules_is_ignored(chain, path, true)) continue;
            if (cx->mounts.count(path)) {
                note(cx, "not following mount point " + path);
                continue;
            }
            le.w.type = ENT_DIR;
            entries.push_back(le);
            subdirs.push_back({path, le.w.mtime_ns});
        } else if (S_ISREG(sx.stx_mode)) {
            if (rules_is_ignored(chain, path, false) || !rules_is_included(chain, path)) continue;
            if (is_sparse(path, sx.stx_size)) {
                note(cx, "skipping sparse file " + path);
                continue;
            }
            le.w.type = ENT_FILE;
            le.w.size = sx.stx_size;
            entries.push_back(le);
            cx->out->files++;
            cx->out->bytes += sx.stx_size;
        } else if (S_ISLNK(sx.stx_mode)) {
            if (rules_is_ignored(chain, path, false) || !rules_is_included(chain, path)) continue;
            char buf[PATH_MAX + 1];
            ssize_t n = readlink(path.c_str(), buf, PATH_MAX);
            if (n < 0) continue;
            std::string target(buf, (size_t)n);
            char resolved[PATH_MAX];
            bool ok = realpath(path.c_str(), resolved) != nullptr;
            if (!ok || path_is_within(resolved, cx->top)) {
                // Inside the tree (or dangling): preserve as a symlink. Absolute
                // targets inside the tree are rewritten relative so they keep
                // working inside the silo copy.
                if (ok && target[0] == '/') target = relative_path(dir, resolved);
                le.w.type = ENT_SYMLINK;
                le.w.target = target;
                entries.push_back(le);
                continue;
            }
            struct statx tx;
            if (!do_statx(path, true, &tx)) continue;
            if (S_ISREG(tx.stx_mode)) {
                // Points outside the backed-up tree: deep copy the content.
                le.w.type = ENT_FILE;
                le.w.size = tx.stx_size;
                le.w.mtime_ns = ts_ns(tx.stx_mtime);
                le.w.btime_ns = btime_of(tx);
                le.ctime_ns = ts_ns(tx.stx_ctime);
                le.follow = true;
                entries.push_back(le);
                cx->out->files++;
                cx->out->bytes += tx.stx_size;
            } else {
                note(cx, "not following symlink " + path + " -> " + target);
            }
        } else {
            note(cx, "skipping special file " + path);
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
    struct statx sx;
    if (!do_statx(top, false, &sx) || !S_ISDIR(sx.stx_mode)) {
        *err = top + " is not a directory";
        return false;
    }
    ScanCtx cx;
    cx.top = top;
    cx.out = out;
    cx.cancel = cancel;
    for (const std::string& m : list_mount_points())
        if (m != top) cx.mounts.insert(m);
    out->top = top;
    RuleChain chain = chain_in;
    scan_dir(&cx, top, chain, ts_ns(sx.stx_mtime));
    if (cancel && *cancel) {
        *err = "backup cancelled";
        return false;
    }
    return true;
}
