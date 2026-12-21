#include "common/os.h"

#include <dirent.h>
#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/fs.h>
#include <linux/magic.h>
#include <pwd.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <termios.h>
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

bool os_exists(const std::string& path)
{
    struct stat st;
    return lstat(path.c_str(), &st) == 0;
}

bool os_is_dir(const std::string& path)
{
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// Compressed files on btrfs report fewer blocks but no holes, so SEEK_HOLE
// is the reliable test.
bool os_is_sparse(const std::string& path, uint64_t size)
{
    if (size == 0) return false;
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    off_t hole = lseek(fd, 0, SEEK_HOLE);
    close(fd);
    return hole >= 0 && (uint64_t)hole < size;
}

// ---- file I/O ------------------------------------------------------------------

int os_open_read(const std::string& path, bool follow)
{
    return open(path.c_str(), O_RDONLY | O_CLOEXEC | (follow ? 0 : O_NOFOLLOW));
}

int os_open_write(const std::string& path, bool must_be_new, int mode)
{
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | (must_be_new ? O_EXCL : O_TRUNC), mode);
    if (fd >= 0) fchmod(fd, mode);  // regardless of the umask
    return fd;
}

int os_open_temp(const std::string& dir, const std::string& prefix, std::string* path, int mode)
{
    // mkostemp() always creates 0600; open() takes the mode directly, which
    // saves a chmod per file when the caller wants it read-only.
    static std::atomic<uint64_t> counter{0};
    std::string base = dir + "/" + prefix + std::to_string(getpid()) + "-";
    for (int i = 0; i < 1000; i++) {
        std::string p = base + std::to_string(++counter);
        int fd = open(p.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
        if (fd >= 0) {
            *path = p;
            return fd;
        }
        if (errno != EEXIST) return -1;
    }
    return -1;
}

int64_t os_read(int fd, void* buf, size_t n)
{
    for (;;) {
        ssize_t r = read(fd, buf, n);
        if (r < 0 && errno == EINTR) continue;
        return r;
    }
}

bool os_write_all(int fd, const void* data, size_t n)
{
    const char* p = (const char*)data;
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        p += w;
        n -= (size_t)w;
    }
    return true;
}

bool os_fsync(int fd) { return fsync(fd) == 0; }
void os_close(int fd) { close(fd); }

bool os_sync_files(const std::string& root, const std::vector<std::string>& files)
{
    if (files.empty()) return true;
#ifdef __linux__
    // One syncfs() writes out everything dirty on the file system, which is
    // far cheaper than an fsync per file: the journal commits once.
    int dfd = open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        int r = syncfs(dfd);
        close(dfd);
        if (r == 0) return true;
    }
#else
    (void)root;
#endif
    for (const std::string& f : files) {
        int fd = open(f.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return false;
        bool ok = fsync(fd) == 0;
        close(fd);
        if (!ok) return false;
    }
    return true;
}
FILE* os_fopen(const std::string& path, const char* mode) { return fopen(path.c_str(), mode); }
bool os_fsync_file(FILE* f) { return fsync(fileno(f)) == 0; }

// ---- directory entries -----------------------------------------------------------

bool os_list_dir(const std::string& path, std::vector<std::string>* names, std::vector<std::string>*)
{
    names->clear();
    DIR* d = opendir(path.c_str());
    if (!d) return false;
    struct dirent* de;
    while ((de = readdir(d)) != nullptr) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        names->push_back(de->d_name);
    }
    closedir(d);
    return true;
}

bool os_mkdir(const std::string& path, int mode) { return mkdir(path.c_str(), mode) == 0; }
bool os_rmdir(const std::string& path) { return rmdir(path.c_str()) == 0; }
bool os_unlink(const std::string& path) { return unlink(path.c_str()) == 0; }
bool os_rename(const std::string& from, const std::string& to) { return rename(from.c_str(), to.c_str()) == 0; }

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

bool os_hardlink(const std::string& existing, const std::string& path)
{
    return link(existing.c_str(), path.c_str()) == 0;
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

bool os_symlink(const std::string& target, const std::string& path, bool)
{
    return symlink(target.c_str(), path.c_str()) == 0;
}

bool os_readlink(const std::string& path, std::string* target)
{
    char buf[PATH_MAX + 1];
    ssize_t n = readlink(path.c_str(), buf, PATH_MAX);
    if (n < 0) return false;
    target->assign(buf, (size_t)n);
    return true;
}

bool os_realpath(const std::string& path, std::string* out)
{
    char resolved[PATH_MAX];
    if (!realpath(path.c_str(), resolved)) return false;
    *out = resolved;
    return true;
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

bool os_set_readonly(const std::string& path) { return chmod(path.c_str(), 0444) == 0; }
void os_set_hidden(const std::string&) {}

// ---- file systems ----------------------------------------------------------------

int os_lock_file(const std::string& path, bool* busy)
{
    *busy = false;
    int fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) return fd;
    *busy = true;
    close(fd);
    return -1;
}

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
std::string native_path(const std::string& path) { return path; }

// ---- process and environment ---------------------------------------------------------

void os_init_process() { signal(SIGPIPE, SIG_IGN); }

std::vector<std::string> os_args(int argc, char** argv)
{
    return argc > 1 ? std::vector<std::string>(argv + 1, argv + argc) : std::vector<std::string>();
}

std::string os_env(const char* name)
{
    const char* v = getenv(name);
    return v ? v : "";
}

std::string os_home_dir()
{
    const char* h = getenv("HOME");
    if (h && *h) return h;
    struct passwd* pw = getpwuid(getuid());
    if (pw && pw->pw_dir) return pw->pw_dir;
    return "/tmp";
}

std::string os_cwd()
{
    char buf[PATH_MAX];
    return getcwd(buf, sizeof buf) ? buf : "";
}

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

int os_getpid() { return (int)getpid(); }
long os_gettid() { return (long)syscall(SYS_gettid); }
void os_sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }
void os_localtime(time_t t, struct tm* out) { localtime_r(&t, out); }
std::string os_error_str() { return strerror(errno); }

bool os_prompt(const char* prompt, bool echo, std::string* out)
{
    out->clear();
    FILE* tty = fopen("/dev/tty", "r+");
    if (!tty) return false;
    fputs(prompt, tty);
    fflush(tty);
    struct termios old, noecho;
    bool hide = !echo && tcgetattr(fileno(tty), &old) == 0;
    if (hide) {
        noecho = old;
        noecho.c_lflag &= ~(tcflag_t)ECHO;
        tcsetattr(fileno(tty), TCSAFLUSH, &noecho);
    }
    int c;
    while ((c = fgetc(tty)) != EOF && c != '\n') out->push_back((char)c);
    if (hide) tcsetattr(fileno(tty), TCSAFLUSH, &old);
    if (!echo) fputc('\n', tty);
    fclose(tty);
    return c != EOF || !out->empty();
}
