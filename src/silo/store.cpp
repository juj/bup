#include "silo/store.h"
#include "common/log.h"
#include "common/util.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>

// ---- small helpers ----------------------------------------------------------

static std::string disk_path(SiloStore* s, const std::string& rel)
{
    return rel.empty() ? s->root : s->root + "/" + rel;
}

static std::string rel_join(const std::string& dir, const std::string& name)
{
    return dir.empty() ? name : dir + "/" + name;
}

static void split_rel(const std::string& rel, std::string* parent, std::string* name)
{
    size_t p = rel.find_last_of('/');
    if (p == std::string::npos) {
        *parent = "";
        *name = rel;
    } else {
        *parent = rel.substr(0, p);
        *name = rel.substr(p + 1);
    }
}

static std::string object_path(SiloStore* s, const Sha256& sha)
{
    std::string hex = sha.hex();
    return s->objects_dir + "/" + hex.substr(0, 2) + "/" + hex;
}

static bool is_file(const std::string& path, FileInfo* fi) { return os_stat(path, false, fi) && fi->kind == FK_FILE; }

static bool meta_matches(const NodeMeta& m, const WireEntry& e)
{
    if (m.type != ENT_FILE || m.size != e.size || m.mtime_ns != e.mtime_ns) return false;
    // Creation time is compared only when both sides know it.
    if (m.btime_ns != 0 && e.btime_ns != 0 && m.btime_ns != e.btime_ns) return false;
    return true;
}

// ---- journal --------------------------------------------------------------

static void journal_write(SiloStore* s, const std::string& line)
{
    if (!s->journal) return;
    fputs(line.c_str(), s->journal);
    fputc('\n', s->journal);
    fflush(s->journal);
}

static std::string line_dir(const std::string& rel) { return "D\t" + percent_encode(rel); }

static std::string line_entry(const std::string& rel, const NodeMeta& m)
{
    if (m.type == ENT_SYMLINK)
        return "L\t" + percent_encode(rel) + "\t" + percent_encode(m.target) + "\t" + std::to_string(m.mtime_ns);
    return "F\t" + percent_encode(rel) + "\t" + std::to_string(m.size) + "\t" + std::to_string(m.mtime_ns) + "\t" +
           std::to_string(m.btime_ns) + "\t" + m.sha.hex();
}

// ---- in-memory tree -----------------------------------------------------------

static void tree_remove_subtree(SiloStore* s, const std::string& rel)
{
    auto it = s->dirs.find(rel);
    if (it == s->dirs.end()) return;
    std::vector<std::string> subdirs;
    for (auto& kv : it->second)
        if (kv.second.type == ENT_DIR) subdirs.push_back(rel_join(rel, kv.first));
    s->dirs.erase(it);
    for (const std::string& d : subdirs) tree_remove_subtree(s, d);
}

static void tree_add_dir(SiloStore* s, const std::string& rel)
{
    if (s->dirs.count(rel)) return;
    s->dirs[rel];
    if (rel.empty()) return;
    std::string parent, name;
    split_rel(rel, &parent, &name);
    tree_add_dir(s, parent);
    NodeMeta m;
    m.type = ENT_DIR;
    s->dirs[parent][name] = m;
}

static void tree_set_entry(SiloStore* s, const std::string& rel, const NodeMeta& m)
{
    std::string parent, name;
    split_rel(rel, &parent, &name);
    tree_add_dir(s, parent);
    s->dirs[parent][name] = m;
}

static void tree_remove(SiloStore* s, const std::string& rel)
{
    std::string parent, name;
    split_rel(rel, &parent, &name);
    auto it = s->dirs.find(parent);
    if (it != s->dirs.end()) it->second.erase(name);
    tree_remove_subtree(s, rel);
}

static bool replay_line(SiloStore* s, const std::string& line)
{
    std::vector<std::string> f;
    size_t i = 0;
    while (i <= line.size()) {
        size_t j = line.find('\t', i);
        if (j == std::string::npos) j = line.size();
        f.push_back(line.substr(i, j - i));
        i = j + 1;
    }
    if (f.size() < 2 || f[0].size() != 1) return false;
    std::string rel = percent_decode(f[1]);
    switch (f[0][0]) {
    case 'D':
        tree_add_dir(s, rel);
        return true;
    case 'X':
        tree_remove(s, rel);
        return true;
    case 'F': {
        if (f.size() != 6) return false;
        NodeMeta m;
        m.type = ENT_FILE;
        m.size = strtoull(f[2].c_str(), nullptr, 10);
        m.mtime_ns = strtoll(f[3].c_str(), nullptr, 10);
        m.btime_ns = strtoll(f[4].c_str(), nullptr, 10);
        if (!Sha256::from_hex(f[5], &m.sha)) return false;
        tree_set_entry(s, rel, m);
        return true;
    }
    case 'L': {
        if (f.size() != 4) return false;
        NodeMeta m;
        m.type = ENT_SYMLINK;
        m.target = percent_decode(f[2]);
        m.mtime_ns = strtoll(f[3].c_str(), nullptr, 10);
        tree_set_entry(s, rel, m);
        return true;
    }
    }
    return false;
}

static bool write_compacted_journal(SiloStore* s, std::string* err)
{
    std::vector<std::string> keys;
    keys.reserve(s->dirs.size());
    for (auto& kv : s->dirs) keys.push_back(kv.first);
    std::sort(keys.begin(), keys.end());
    std::string tmp = s->journal_path + ".new";
    FILE* f = os_fopen(tmp, "w");
    if (!f) {
        *err = "cannot write " + tmp + ": " + errno_str();
        return false;
    }
    for (const std::string& d : keys) {
        if (!d.empty()) fprintf(f, "%s\n", line_dir(d).c_str());
        for (auto& kv : s->dirs[d])
            if (kv.second.type != ENT_DIR) fprintf(f, "%s\n", line_entry(rel_join(d, kv.first), kv.second).c_str());
    }
    fflush(f);
    os_fsync_file(f);
    bool ok = !ferror(f);
    fclose(f);
    if (!ok || !os_rename(tmp, s->journal_path)) {
        *err = "cannot replace journal: " + errno_str();
        return false;
    }
    return true;
}

// ---- object store -----------------------------------------------------------

static void objects_add(SiloStore* s, const Sha256& sha, uint64_t size)
{
    if (s->objects.emplace(sha, size).second) s->size_counts[size]++;
}

static void objects_forget(SiloStore* s, const Sha256& sha)
{
    auto it = s->objects.find(sha);
    if (it == s->objects.end()) return;
    auto sc = s->size_counts.find(it->second);
    if (sc != s->size_counts.end() && --sc->second == 0) s->size_counts.erase(sc);
    s->objects.erase(it);
}

// Returns true if the object exists on disk with the expected size.
static bool object_available(SiloStore* s, const Sha256& sha, uint64_t size)
{
    auto it = s->objects.find(sha);
    if (it == s->objects.end() || it->second != size) return false;
    FileInfo fi;
    if (is_file(object_path(s, sha), &fi) && fi.size == size) return true;
    LOGW("object %s missing from content store; forgetting it", sha.hex().c_str());
    objects_forget(s, sha);
    return false;
}

// Calls fn(path, sha, info) for every object in the content store.
template <class F>
static void for_each_object(const std::string& objects_dir, F fn)
{
    std::vector<std::string> subs, names;
    os_list_dir(objects_dir, &subs);
    for (const std::string& sub : subs) {
        if (sub.size() != 2) continue;
        std::string dir = objects_dir + "/" + sub;
        if (!os_list_dir(dir, &names)) continue;
        for (const std::string& n : names) {
            Sha256 sha;
            FileInfo fi;
            if (Sha256::from_hex(n, &sha) && is_file(dir + "/" + n, &fi)) fn(dir + "/" + n, sha, fi);
        }
    }
}

static void scan_objects(SiloStore* s)
{
    for_each_object(s->objects_dir,
                    [&](const std::string&, const Sha256& sha, const FileInfo& fi) { objects_add(s, sha, fi.size); });
}

static bool copy_content(const std::string& src, const std::string& dst)
{
    int sfd = os_open_read(src, false);
    if (sfd < 0) return false;
    int dfd = os_open_write(dst, true, 0644);
    if (dfd < 0) {
        os_close(sfd);
        return false;
    }
    char buf[1 << 16];
    int64_t n;
    bool ok = true;
    while (ok && (n = os_read(sfd, buf, sizeof buf)) != 0) ok = n > 0 && os_write_all(dfd, buf, (size_t)n);
    os_close(dfd);
    os_close(sfd);
    if (!ok) os_unlink(dst);
    return ok;
}

// Copies `src` to a new file `dst` (which must not exist), using the cheapest
// mechanism the filesystem supports. Returns "reflink", "hardlink", "copy" or "".
static const char* materialize(const std::string& src, const std::string& dst, const NodeMeta& m)
{
    // 1. Reflink: shares data blocks but keeps separate metadata (btrfs, xfs).
    if (os_reflink(src, dst)) {
        os_set_readonly(dst);
        os_set_times(dst, m.mtime_ns, m.btime_ns);
        return "reflink";
    }
    // 2. Hardlink to the content store object.
    if (os_hardlink(src, dst)) {
        FileInfo fi;
        // All links share one inode; set the timestamp only for the first
        // user-visible copy so existing copies keep theirs.
        if (os_stat(dst, false, &fi) && fi.nlink <= 2) os_set_times(dst, m.mtime_ns, m.btime_ns);
        return "hardlink";
    }
    // 3. Full copy.
    if (!copy_content(src, dst)) return "";
    os_set_readonly(dst);
    os_set_times(dst, m.mtime_ns, m.btime_ns);
    return "copy";
}

static std::string partial_name(SiloStore* s, const std::string& dir)
{
    return dir + "/.bup-partial-" + std::to_string(os_getpid()) + "-" + std::to_string(++s->tmp_counter);
}

// ---- archiving (versioning) -----------------------------------------------------

// Renames the on-disk entry `dir/name` to a versioned name that is free.
// File versions are named after the version's modification time; directory
// versions after the moment they were found deleted.
static bool rename_to_version(const std::string& dir, const std::string& name, bool is_dir, int64_t when_sec,
                              std::string* new_name)
{
    std::string ts = version_timestamp((time_t)when_sec);
    for (int counter = 0; counter < 100000; counter++) {
        std::string cand = is_dir ? versioned_dir_name(name, ts, counter) : versioned_file_name(name, ts, counter);
        cand = fit_component(cand);
        std::string to = dir + "/" + cand;
        if (os_exists(to)) continue;
        if (!os_rename_noreplace(dir + "/" + name, to)) {
            LOGE("rename %s/%s -> %s failed: %s", dir.c_str(), name.c_str(), cand.c_str(), errno_str().c_str());
            return false;
        }
        if (new_name) *new_name = cand;
        return true;
    }
    return false;
}

// Moves a tracked current entry out of the current tree into history.
static void archive_entry(SiloStore* s, const std::string& reldir, const std::string& name)
{
    auto dit = s->dirs.find(reldir);
    if (dit == s->dirs.end()) return;
    auto eit = dit->second.find(name);
    if (eit == dit->second.end()) return;
    NodeMeta m = eit->second;
    std::string rel = rel_join(reldir, name);
    std::string dir = disk_path(s, reldir);
    FileInfo fi;
    if (os_stat(dir + "/" + name, false, &fi)) {
        bool is_dir = fi.kind == FK_DIR;
        int64_t when = is_dir || m.mtime_ns == 0 ? now_seconds() : m.mtime_ns / 1000000000LL;
        std::string newname;
        if (rename_to_version(dir, name, is_dir, when, &newname))
            LOGI("archived %s -> %s", rel.c_str(), newname.c_str());
    }
    tree_remove(s, rel);
    journal_write(s, "X\t" + percent_encode(rel));
    s->stats.entries_archived++;
}

// Something exists on disk at dir/name that the index does not know about
// (e.g. an older version file whose name the client now uses). Never
// overwrite: move it aside.
static void move_aside_untracked(SiloStore* s, const std::string& dir, const std::string& name)
{
    FileInfo fi;
    if (!os_stat(dir + "/" + name, false, &fi)) return;
    bool is_dir = fi.kind == FK_DIR;
    std::string newname;
    if (rename_to_version(dir, name, is_dir, is_dir ? now_seconds() : fi.mtime_ns / 1000000000LL, &newname))
        LOGW("moved untracked %s/%s aside to %s", dir.c_str(), name.c_str(), newname.c_str());
}

// Makes the target slot reldir/name free for a new entry: archives the
// tracked entry there (if any) or moves an untracked one aside.
static void clear_slot(SiloStore* s, const std::string& reldir, const std::string& name)
{
    auto dit = s->dirs.find(reldir);
    if (dit != s->dirs.end() && dit->second.count(name)) archive_entry(s, reldir, name);
    else move_aside_untracked(s, disk_path(s, reldir), name);
}

static bool ensure_dir(SiloStore* s, const std::string& rel)
{
    if (s->dirs.count(rel)) {
        if (os_is_dir(disk_path(s, rel))) return true;
        // Directory vanished from disk (removed by an admin): forget it.
        tree_remove(s, rel);
        journal_write(s, "X\t" + percent_encode(rel));
    }
    if (rel.empty()) {
        s->dirs[""];
        return make_dirs(s->root);
    }
    std::string parent, name;
    split_rel(rel, &parent, &name);
    if (!ensure_dir(s, parent)) return false;
    auto& siblings = s->dirs[parent];
    auto it = siblings.find(name);
    if (it != siblings.end() && it->second.type != ENT_DIR) archive_entry(s, parent, name);
    std::string path = disk_path(s, rel);
    FileInfo fi;
    if (os_stat(path, false, &fi) && fi.kind != FK_DIR) move_aside_untracked(s, disk_path(s, parent), name);
    if (!os_mkdir(path, 0755) && errno != EEXIST) {
        LOGE("mkdir %s failed: %s", path.c_str(), errno_str().c_str());
        return false;
    }
    tree_add_dir(s, rel);
    journal_write(s, line_dir(rel));
    return true;
}

// Puts content object `sha` at reldir/name as the current version.
static bool place_file(SiloStore* s, const std::string& reldir, const std::string& name, const NodeMeta& m,
                       const char** how)
{
    std::string dir = disk_path(s, reldir);
    std::string tmp = partial_name(s, dir);
    const char* h = materialize(object_path(s, m.sha), tmp, m);
    if (!*h) {
        LOGE("cannot materialize %s/%s: %s", dir.c_str(), name.c_str(), errno_str().c_str());
        return false;
    }
    clear_slot(s, reldir, name);
    // Never replaces: if the old version could not be moved away, keep it.
    if (!os_rename_noreplace(tmp, dir + "/" + name)) {
        LOGE("rename into place failed for %s/%s: %s", dir.c_str(), name.c_str(), errno_str().c_str());
        os_unlink(tmp);
        return false;
    }
    tree_set_entry(s, rel_join(reldir, name), m);
    journal_write(s, line_entry(rel_join(reldir, name), m));
    if (how) *how = h;
    return true;
}

// Same content as the current file: refresh its metadata instead of
// creating a version.
static void update_meta(SiloStore* s, const std::string& reldir, const std::string& name, const NodeMeta& m)
{
    std::string path = disk_path(s, reldir) + "/" + name;
    FileInfo fi;
    if (os_stat(path, false, &fi) && fi.nlink <= 2) os_set_times(path, m.mtime_ns, m.btime_ns);
    tree_set_entry(s, rel_join(reldir, name), m);
    journal_write(s, line_entry(rel_join(reldir, name), m));
}

// ---- public API -------------------------------------------------------------

// Stores a symlink as `path`. Windows allows creating symlinks only in
// Developer Mode or as administrator; otherwise the link is kept as a small
// text file holding the target, like git does.
static bool create_symlink(const std::string& path, const WireEntry& e)
{
    if (os_symlink(e.target, path, e.size != 0)) return true;
#ifdef _WIN32
    if (errno != EPERM && errno != ENOSYS) return false;
    int fd = os_open_write(path, true, 0644);
    if (fd < 0) return false;
    bool ok = os_write_all(fd, e.target.data(), e.target.size());
    os_close(fd);
    if (ok) os_set_readonly(path);
    else os_unlink(path);
    return ok;
#else
    return false;
#endif
}

// Does `path` hold what create_symlink() made?
static bool symlink_present(const std::string& path)
{
    FileInfo fi;
    if (!os_stat(path, false, &fi)) return false;
#ifdef _WIN32
    if (fi.kind == FK_FILE) return true;
#endif
    return fi.kind == FK_SYMLINK;
}

static void clean_tmp_dir(SiloStore* s)
{
    std::vector<std::string> names;
    os_list_dir(s->tmp_dir, &names);
    for (const std::string& n : names) os_unlink(s->tmp_dir + "/" + n);
}

static bool lock_root(const std::string& meta_dir, int* fd_out, std::string* err)
{
    std::string lock = meta_dir + "/lock";
    bool busy;
    *fd_out = os_lock_file(lock, &busy);
    if (*fd_out >= 0) return true;
    if (busy) *err = "silo root is in use by another bups process (" + native_path(lock) + ")";
    else *err = "cannot open " + native_path(lock) + ": " + errno_str();
    return false;
}

bool store_open(SiloStore* s, const std::string& root_in, std::string* err)
{
    s->root = normalize_path(root_in);
    s->meta_dir = s->root + "/.bups";
    s->objects_dir = s->meta_dir + "/objects";
    s->tmp_dir = s->meta_dir + "/tmp";
    s->journal_path = s->meta_dir + "/index.journal";
    if (!make_dirs(s->root, 0755) || !make_dirs(s->objects_dir, 0700) || !make_dirs(s->tmp_dir, 0700)) {
        *err = "cannot create silo directories under " + native_path(s->root) + ": " + errno_str();
        return false;
    }
    if (!lock_root(s->meta_dir, &s->lock_fd, err)) return false;
#ifdef _WIN32
    s->case_sensitive = false;  // see NameLess, whatever the root's own setting
#else
    // Linux can have case insensitive filesystems too (exFAT, SMB shares).
    s->case_sensitive = !os_exists(s->root + "/.BUPS");
#endif
    LOGI("file names below the root are case %s", s->case_sensitive ? "sensitive" : "insensitive");
    s->compression = os_enable_compression(s->root);
    // New files inherit the setting from the directory they are created in.
    if (s->compression) os_enable_compression(s->tmp_dir);
    LOGI("transparent compression: %s", s->compression ? s->compression : "not available");
    clean_tmp_dir(s);

    s->dirs.clear();
    s->dirs[""];
    std::string text;
    size_t lines = 0, bad = 0;
    if (read_whole_file(s->journal_path, &text)) {
        size_t i = 0;
        while (i < text.size()) {
            size_t j = text.find('\n', i);
            if (j == std::string::npos) break;  // ignore a torn last line
            std::string line = text.substr(i, j - i);
            i = j + 1;
            if (line.empty()) continue;
            lines++;
            if (!replay_line(s, line)) bad++;
        }
    } else if (os_exists(s->journal_path)) {
        *err = "cannot read " + native_path(s->journal_path);  // do not replace it with an empty one
        return false;
    }
    if (bad) LOGW("journal: %zu malformed lines ignored", bad);
    if (!write_compacted_journal(s, err)) return false;
    s->journal = os_fopen(s->journal_path, "a");
    if (!s->journal) {
        *err = "cannot open journal: " + errno_str();
        return false;
    }
    scan_objects(s);
    LOGI("store opened: root=%s, %zu journal lines, %zu dirs, %zu objects", s->root.c_str(), lines, s->dirs.size(),
         s->objects.size());
    return true;
}

void store_sync(SiloStore* s)
{
    std::lock_guard<std::mutex> lk(s->mu);
    if (s->journal) {
        fflush(s->journal);
        os_fsync_file(s->journal);
    }
}

void store_close(SiloStore* s)
{
    store_sync(s);
    std::lock_guard<std::mutex> lk(s->mu);
    if (s->journal) fclose(s->journal);
    s->journal = nullptr;
    if (s->lock_fd >= 0) os_close(s->lock_fd);
    s->lock_fd = -1;
}

bool store_map_dir(const std::string& account, const std::string& client_dir, std::string* rel)
{
    if (!valid_account_name(account)) return false;
    if (client_dir.empty() || client_dir[0] != '/') return false;
    std::string out = account;
    size_t i = 1;
    while (i <= client_dir.size()) {
        size_t j = client_dir.find('/', i);
        if (j == std::string::npos) j = client_dir.size();
        std::string comp = client_dir.substr(i, j - i);
        i = j + 1;
        if (comp.empty()) continue;
        std::string esc = escape_component(comp);
        if (esc.empty()) return false;  // ".", ".."
        out += "/" + esc;
    }
    *rel = out;
    return true;
}

void store_dir_list(SiloStore* s, const std::string& reldir, const DirListMsg& m, DirResultMsg* out)
{
    std::lock_guard<std::mutex> lk(s->mu);
    out->req_id = m.req_id;
    out->archived = 0;
    out->actions.assign(m.entries.size(), ACT_REJECTED);
    if (!ensure_dir(s, reldir)) return;

    std::map<std::string, size_t, NameLess> listed;
    std::vector<std::string> names(m.entries.size());
    for (size_t i = 0; i < m.entries.size(); i++) {
        names[i] = escape_component(m.entries[i].name);
        if (names[i].empty() || listed.count(names[i]) || names[i].compare(0, 13, ".bup-partial-") == 0) {
            names[i].clear();
            continue;
        }
        listed[names[i]] = i;
    }

    // Deletion by omission: whatever the silo has that the client no longer lists.
    std::vector<std::string> gone;
    for (auto& kv : s->dirs[reldir])
        if (!listed.count(kv.first)) gone.push_back(kv.first);
    for (const std::string& name : gone) {
        archive_entry(s, reldir, name);
        out->archived++;
    }

    std::string dir = disk_path(s, reldir);
    for (size_t i = 0; i < m.entries.size(); i++) {
        const WireEntry& e = m.entries[i];
        const std::string& name = names[i];
        if (name.empty()) continue;
        std::string rel = rel_join(reldir, name);
        auto& children = s->dirs[reldir];
        auto it = children.find(name);
        const NodeMeta* cur = it == children.end() ? nullptr : &it->second;

        if (e.type == ENT_DIR) {
            if (ensure_dir(s, rel)) out->actions[i] = ACT_DIR;
        } else if (e.type == ENT_SYMLINK) {
            if (cur && cur->type == ENT_SYMLINK && cur->target == e.target && symlink_present(dir + "/" + name)) {
                out->actions[i] = ACT_UNCHANGED;
                continue;
            }
            std::string tmp = partial_name(s, dir);
            if (!create_symlink(tmp, e)) {
                LOGE("symlink %s failed: %s", rel.c_str(), errno_str().c_str());
                continue;
            }
            os_set_times(tmp, e.mtime_ns, e.btime_ns);
            clear_slot(s, reldir, name);
            if (!os_rename_noreplace(tmp, dir + "/" + name)) {
                os_unlink(tmp);
                continue;
            }
            NodeMeta nm;
            nm.type = ENT_SYMLINK;
            nm.target = e.target;
            nm.mtime_ns = e.mtime_ns;
            tree_set_entry(s, rel, nm);
            journal_write(s, line_entry(rel, nm));
            out->actions[i] = ACT_UPDATED;
        } else if (e.type == ENT_FILE) {
            if (cur && meta_matches(*cur, e)) {
                FileInfo fi;
                if (is_file(dir + "/" + name, &fi)) {
                    out->actions[i] = ACT_UNCHANGED;
                    continue;
                }
                // Tracked but gone from disk: forget it and fetch again.
                tree_remove(s, rel);
                journal_write(s, "X\t" + percent_encode(rel));
            }
            out->actions[i] = s->size_counts.count(e.size) ? ACT_NEED_HASH : ACT_NEED_UPLOAD;
        }
    }
}

void store_hashes(SiloStore* s, const std::string& reldir, const HashesMsg& m, HashResultMsg* out)
{
    std::lock_guard<std::mutex> lk(s->mu);
    out->req_id = m.req_id;
    out->actions.assign(m.items.size(), ACT_REJECTED);
    if (!ensure_dir(s, reldir)) return;
    for (size_t i = 0; i < m.items.size(); i++) {
        const HashItem& h = m.items[i];
        std::string name = escape_component(h.name);
        if (name.empty()) continue;
        NodeMeta nm;
        nm.type = ENT_FILE;
        nm.size = h.size;
        nm.mtime_ns = h.mtime_ns;
        nm.btime_ns = h.btime_ns;
        nm.sha = h.sha;

        auto& children = s->dirs[reldir];
        auto it = children.find(name);
        if (it != children.end() && it->second.type == ENT_FILE && it->second.sha == h.sha &&
            it->second.size == h.size && os_exists(disk_path(s, reldir) + "/" + name)) {
            update_meta(s, reldir, name, nm);  // e.g. touched, content unchanged
            out->actions[i] = ACT_UPDATED;
        } else if (object_available(s, h.sha, h.size)) {
            const char* how = "";
            if (place_file(s, reldir, name, nm, &how)) {
                out->actions[i] = ACT_LINKED;
                s->stats.files_linked++;
                LOGD("dedup %s/%s via %s", reldir.c_str(), name.c_str(), how);
            }
        } else {
            out->actions[i] = ACT_NEED_UPLOAD;
        }
    }
}

std::string store_new_tmp(SiloStore* s, int* fd)
{
    std::string path;
    *fd = os_open_temp(s->tmp_dir, "upload-", &path);
    return path;
}

bool store_commit_upload(SiloStore* s, const std::string& reldir, const std::string& name_in, const std::string& tmp_path,
                         uint64_t size, const Sha256& sha, int64_t mtime_ns, int64_t btime_ns, uint8_t* action,
                         std::string* err)
{
    std::lock_guard<std::mutex> lk(s->mu);
    std::string name = escape_component(name_in);
    if (name.empty()) {
        os_unlink(tmp_path);
        *err = "invalid file name";
        return false;
    }
    if (!ensure_dir(s, reldir)) {
        os_unlink(tmp_path);
        *err = "cannot create directory";
        return false;
    }
    // Add content to the object store (or drop the duplicate upload).
    if (object_available(s, sha, size)) {
        os_unlink(tmp_path);
        *action = ACT_LINKED;
    } else {
        std::string obj = object_path(s, sha);
        make_dirs(path_dirname(obj), 0700);
        os_set_readonly(tmp_path);
        if (!os_rename(tmp_path, obj)) {
            *err = "cannot store object: " + errno_str();
            os_unlink(tmp_path);
            return false;
        }
        os_set_times(obj, mtime_ns, btime_ns);
        objects_add(s, sha, size);
        *action = ACT_NEED_UPLOAD;
    }

    NodeMeta nm;
    nm.type = ENT_FILE;
    nm.size = size;
    nm.mtime_ns = mtime_ns;
    nm.btime_ns = btime_ns;
    nm.sha = sha;
    auto& children = s->dirs[reldir];
    auto it = children.find(name);
    if (it != children.end() && it->second.type == ENT_FILE && it->second.sha == sha &&
        os_exists(disk_path(s, reldir) + "/" + name)) {
        update_meta(s, reldir, name, nm);
        return true;
    }
    if (!place_file(s, reldir, name, nm, nullptr)) {
        *err = "cannot place file in silo";
        return false;
    }
    s->stats.files_stored++;
    return true;
}

void store_apply_dir_mtimes(SiloStore* s, std::vector<std::pair<std::string, int64_t>> list)
{
    std::lock_guard<std::mutex> lk(s->mu);
    // Deepest first, so setting a child's time does not disturb its parent.
    std::sort(list.begin(), list.end(), [](const std::pair<std::string, int64_t>& a,
                                           const std::pair<std::string, int64_t>& b) {
        size_t da = std::count(a.first.begin(), a.first.end(), '/');
        size_t db = std::count(b.first.begin(), b.first.end(), '/');
        return da > db;
    });
    for (auto& d : list) {
        if (!s->dirs.count(d.first) || d.second == 0) continue;
        os_set_times(disk_path(s, d.first), d.second, 0);
    }
}

bool store_lookup(SiloStore* s, const std::string& relpath, NodeMeta* out)
{
    std::lock_guard<std::mutex> lk(s->mu);
    if (s->dirs.count(relpath)) {
        out->type = ENT_DIR;
        return true;
    }
    std::string parent, name;
    split_rel(relpath, &parent, &name);
    auto it = s->dirs.find(parent);
    if (it == s->dirs.end()) return false;
    auto e = it->second.find(name);
    if (e == it->second.end()) return false;
    *out = e->second;
    return true;
}

size_t store_object_count(SiloStore* s)
{
    std::lock_guard<std::mutex> lk(s->mu);
    return s->objects.size();
}

bool store_gc(const std::string& root, uint64_t* removed, uint64_t* bytes, std::string* err)
{
    std::string meta_dir = normalize_path(root) + "/.bups";
    std::string objects_dir = meta_dir + "/objects";
    int lock_fd;
    if (!lock_root(meta_dir, &lock_fd, err)) return false;
    *removed = 0;
    *bytes = 0;
    for_each_object(objects_dir, [&](const std::string& path, const Sha256&, const FileInfo& fi) {
        // nlink == 1: only the content store references it. (Reflinked
        // and copied backups never share the inode, so their objects are
        // collected too; the backup files themselves stay intact.)
        if (fi.nlink == 1 && os_unlink(path)) {
            (*removed)++;
            *bytes += fi.size;
        }
    });
    os_close(lock_fd);
    return true;
}
