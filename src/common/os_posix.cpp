// The parts of the OS layer that Linux and macOS share. The rest is in
// os_linux.cpp and os_mac.cpp.
#include "common/os.h"

#include <dirent.h>
#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#include <atomic>

// ---- file metadata -----------------------------------------------------------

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

void os_close(int fd) { close(fd); }
FILE* os_fopen(const std::string& path, const char* mode) { return fopen(path.c_str(), mode); }
bool os_fsync_file(FILE* f) { return os_fsync(fileno(f)); }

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

bool os_hardlink(const std::string& existing, const std::string& path)
{
    return link(existing.c_str(), path.c_str()) == 0;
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

bool os_set_readonly(const std::string& path) { return chmod(path.c_str(), 0444) == 0; }
void os_set_hidden(const std::string&) {}

// ---- file systems ----------------------------------------------------------------

bool os_is_ntfs(const std::string&) { return false; }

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

// ---- names -----------------------------------------------------------------------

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

int os_getpid() { return (int)getpid(); }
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
