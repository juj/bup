// The Linux-only parts of the OS layer; see os_posix.cpp for the rest.
#include "common/os.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/magic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <unistd.h>

#include <atomic>

// ---- file metadata -----------------------------------------------------------

static int64_t ts_ns(const struct statx_timestamp& t) { return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec; }

static bool do_statx(int dirfd, const char* path, int flags, FileInfo* out)
{
    struct statx sx;
    if (statx(dirfd, path, flags, STATX_BASIC_STATS | STATX_BTIME, &sx) != 0) return false;
    *out = FileInfo();
    if (S_ISREG(sx.stx_mode)) out->kind = FK_FILE;
    else if (S_ISDIR(sx.stx_mode)) out->kind = FK_DIR;
    else if (S_ISLNK(sx.stx_mode)) out->kind = FK_SYMLINK;
    out->size = sx.stx_size;
    out->mtime_ns = ts_ns(sx.stx_mtime);
    out->btime_ns = (sx.stx_mask & STATX_BTIME) ? ts_ns(sx.stx_btime) : 0;
    out->ctime_ns = ts_ns(sx.stx_ctime);
    out->nlink = sx.stx_nlink;
    out->mode = sx.stx_mode & 0777;
    return true;
}

bool os_stat(const std::string& path, bool follow, FileInfo* out)
{
    return do_statx(AT_FDCWD, path.c_str(), follow ? 0 : AT_SYMLINK_NOFOLLOW, out);
}

bool os_fstat(int fd, FileInfo* out) { return do_statx(fd, "", AT_EMPTY_PATH, out); }

// ---- file I/O ------------------------------------------------------------------

bool os_fsync(int fd) { return fsync(fd) == 0; }

bool os_sync_files(const std::string& root, const std::vector<std::string>& files)
{
    if (files.empty()) return true;
    // One syncfs() writes out everything dirty on the file system, which is
    // far cheaper than an fsync per file: the journal commits once.
    int dfd = open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        int r = syncfs(dfd);
        close(dfd);
        if (r == 0) return true;
    }
    for (const std::string& f : files) {
        int fd = open(f.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return false;
        bool ok = fsync(fd) == 0;
        close(fd);
        if (!ok) return false;
    }
    return true;
}

// ---- directory entries -----------------------------------------------------------

bool os_rename_noreplace(const std::string& from, const std::string& to)
{
    // One atomic call where the file system supports it.
    static std::atomic<bool> noreplace_works{true};
    if (noreplace_works) {
        if (renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0) return true;
        if (errno != EINVAL && errno != ENOSYS) return false;
        noreplace_works = false;
    }
    // Fallback: a tiny race, harmless because all writers hold the store lock.
    if (os_exists(to)) {
        errno = EEXIST;
        return false;
    }
    return os_rename(from, to);
}

bool os_reflink(const std::string& existing, const std::string& path)
{
    int sfd = open(existing.c_str(), O_RDONLY | O_CLOEXEC);
    if (sfd < 0) return false;
    int dfd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (dfd < 0) {
        close(sfd);
        return false;
    }
    bool ok = ioctl(dfd, FICLONE, sfd) == 0;
    close(dfd);
    close(sfd);
    if (!ok) unlink(path.c_str());
    return ok;
}

bool os_set_times(const std::string& path, int64_t mtime_ns, int64_t)
{
    struct timespec ts[2];
    ts[0].tv_sec = mtime_ns / 1000000000LL;
    ts[0].tv_nsec = mtime_ns % 1000000000LL;
    if (ts[0].tv_nsec < 0) {
        ts[0].tv_sec -= 1;
        ts[0].tv_nsec += 1000000000LL;
    }
    ts[1] = ts[0];
    return utimensat(AT_FDCWD, path.c_str(), ts, AT_SYMLINK_NOFOLLOW) == 0;
}

// ---- file systems ----------------------------------------------------------------

const char* os_enable_compression(const std::string& dir)
{
    struct statfs sf;
    if (statfs(dir.c_str(), &sf) != 0 || sf.f_type != BTRFS_SUPER_MAGIC) return nullptr;
    int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return nullptr;
    int flags = 0;
    bool on = false;
    if (ioctl(fd, FS_IOC_GETFLAGS, &flags) == 0) {
        on = (flags & FS_COMPR_FL) != 0;
        if (!on) {
            flags |= FS_COMPR_FL;
            on = ioctl(fd, FS_IOC_SETFLAGS, &flags) == 0;
        }
    }
    close(fd);
    return on ? "btrfs" : nullptr;
}

static std::string unescape_mountinfo(const std::string& s)
{
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\\' && i + 3 < s.size() && s[i + 1] >= '0' && s[i + 1] <= '9') {
            out += (char)strtol(s.substr(i + 1, 3).c_str(), nullptr, 8);
            i += 3;
        } else {
            out += s[i];
        }
    }
    return out;
}

// Reads mount points from /proc/self/mountinfo.
std::vector<std::string> os_mount_points()
{
    std::vector<std::string> out;
    std::string text;
    FILE* f = fopen("/proc/self/mountinfo", "re");
    if (!f) return out;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
    fclose(f);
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

// ---- names -----------------------------------------------------------------------

std::string os_fold_case(const std::string& s) { return s; }
int os_name_compare(const std::string& a, const std::string& b) { return a.compare(b); }
std::string os_true_path(const std::string& path) { return path; }

// ---- process and environment ---------------------------------------------------------

std::string os_self_exe()
{
    std::string s;
    return os_readlink("/proc/self/exe", &s) ? s : "";
}

std::string os_hostname()
{
    char buf[256] = {0};
    return gethostname(buf, sizeof buf - 1) == 0 ? buf : "";
}

long os_gettid() { return (long)syscall(SYS_gettid); }
