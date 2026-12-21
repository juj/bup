#include "common/util.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

std::string home_dir()
{
    const char* h = getenv("HOME");
    if (h && *h) return h;
    struct passwd* pw = getpwuid(getuid());
    if (pw && pw->pw_dir) return pw->pw_dir;
    return "/tmp";
}

std::string bup_home_dir() { return home_dir() + "/.bup"; }

bool make_dirs(const std::string& path, int mode)
{
    if (path.empty()) return false;
    struct stat st;
    if (stat(path.c_str(), &st) == 0) return S_ISDIR(st.st_mode);
    std::string parent = path_dirname(path);
    if (parent != path && !parent.empty()) make_dirs(parent, mode);
    if (mkdir(path.c_str(), mode) == 0) return true;
    return errno == EEXIST && stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

std::vector<std::string> split_path(const std::string& path)
{
    std::vector<std::string> out;
    size_t i = 0;
    while (i < path.size()) {
        size_t j = path.find('/', i);
        if (j == std::string::npos) j = path.size();
        if (j > i) out.push_back(path.substr(i, j - i));
        i = j + 1;
    }
    return out;
}

std::string normalize_path(const std::string& in)
{
    std::string path = in;
    if (path.empty() || path[0] != '/') {
        char buf[PATH_MAX];
        if (!getcwd(buf, sizeof buf)) return in;
        path = std::string(buf) + "/" + path;
    }
    std::vector<std::string> parts;
    for (const std::string& c : split_path(path)) {
        if (c == ".") continue;
        if (c == "..") {
            if (!parts.empty()) parts.pop_back();
            continue;
        }
        parts.push_back(c);
    }
    std::string out;
    for (const std::string& c : parts) out += "/" + c;
    return out.empty() ? "/" : out;
}

std::string path_join(const std::string& a, const std::string& b)
{
    if (a.empty()) return b;
    if (b.empty()) return a;
    if (a.back() == '/') return a + b;
    return a + "/" + b;
}

std::string path_dirname(const std::string& path)
{
    size_t p = path.find_last_of('/');
    if (p == std::string::npos) return "";
    if (p == 0) return "/";
    return path.substr(0, p);
}

std::string path_basename(const std::string& path)
{
    size_t p = path.find_last_of('/');
    return p == std::string::npos ? path : path.substr(p + 1);
}

bool path_is_within(const std::string& path, const std::string& root)
{
    if (root == "/") return !path.empty() && path[0] == '/';
    if (path.size() < root.size()) return false;
    if (path.compare(0, root.size(), root) != 0) return false;
    return path.size() == root.size() || path[root.size()] == '/';
}

std::string relative_path(const std::string& from_dir, const std::string& to)
{
    std::vector<std::string> a = split_path(from_dir), b = split_path(to);
    size_t common = 0;
    while (common < a.size() && common < b.size() && a[common] == b[common]) common++;
    std::string out;
    for (size_t i = common; i < a.size(); i++) out += out.empty() ? ".." : "/..";
    for (size_t i = common; i < b.size(); i++) out += (out.empty() ? "" : "/") + b[i];
    return out.empty() ? "." : out;
}

std::string version_timestamp(time_t t)
{
    struct tm tm;
    localtime_r(&t, &tm);
    char buf[32];
    strftime(buf, sizeof buf, "%Y-%m-%d-%H%M%S", &tm);
    return buf;
}

static std::string version_tag(const std::string& ts, int counter)
{
    std::string tag = ".$" + ts;
    if (counter > 0) tag += "-" + std::to_string(counter);
    return tag;
}

std::string versioned_file_name(const std::string& name, const std::string& ts, int counter)
{
    size_t dot = name.find_last_of('.');
    // No extension, a dotfile (".bashrc"), or a trailing dot: append the tag.
    if (dot == std::string::npos || dot == 0 || dot + 1 == name.size())
        return name + version_tag(ts, counter);
    return name.substr(0, dot) + version_tag(ts, counter) + name.substr(dot);
}

std::string versioned_dir_name(const std::string& name, const std::string& ts, int counter)
{
    return name + version_tag(ts, counter);
}

std::string escape_component(const std::string& name)
{
    if (name.empty() || name == "." || name == "..") return "";
    std::string out = name;
    for (char& c : out)
        if (c == '/' || c == '\0') c = '_';
    if (out.size() > 255) return "";
    return out;
}

bool valid_account_name(const std::string& name)
{
    if (name.empty() || name.size() > 64 || name[0] == '.') return false;
    for (char c : name) {
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
                  c == '-' || c == '.';
        if (!ok) return false;
    }
    return true;
}

std::string hex_encode(const uint8_t* data, size_t len)
{
    static const char* digits = "0123456789abcdef";
    std::string out(len * 2, '0');
    for (size_t i = 0; i < len; i++) {
        out[2 * i] = digits[data[i] >> 4];
        out[2 * i + 1] = digits[data[i] & 15];
    }
    return out;
}

std::string hex_encode(const std::string& bytes)
{
    return hex_encode((const uint8_t*)bytes.data(), bytes.size());
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool hex_decode(const std::string& hex, std::string* out)
{
    if (hex.size() % 2) return false;
    out->resize(hex.size() / 2);
    for (size_t i = 0; i < out->size(); i++) {
        int hi = hexval(hex[2 * i]), lo = hexval(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        (*out)[i] = (char)(hi * 16 + lo);
    }
    return true;
}

std::string percent_encode(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c <= 0x20 || c == '%' || c == 0x7f) {
            char buf[4];
            snprintf(buf, sizeof buf, "%%%02X", c);
            out += buf;
        } else {
            out += (char)c;
        }
    }
    return out;
}

std::string percent_decode(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int hi = hexval(s[i + 1]), lo = hexval(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out += (char)(hi * 16 + lo);
                i += 2;
                continue;
            }
        }
        out += s[i];
    }
    return out;
}

std::string human_bytes(uint64_t n)
{
    static const char* units[] = {"B", "KB", "MB", "GB", "TB", "PB"};
    double v = (double)n;
    int u = 0;
    while (v >= 1024.0 && u < 5) {
        v /= 1024.0;
        u++;
    }
    char buf[32];
    if (u == 0) snprintf(buf, sizeof buf, "%llu B", (unsigned long long)n);
    else snprintf(buf, sizeof buf, "%.1f %s", v, units[u]);
    return buf;
}

std::string format_local_time(int64_t unix_seconds)
{
    time_t t = (time_t)unix_seconds;
    struct tm tm;
    localtime_r(&t, &tm);
    char buf[32];
    strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S", &tm);
    return buf;
}

int64_t now_ns()
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

int64_t now_seconds() { return (int64_t)time(nullptr); }

double monotonic_seconds()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

bool read_whole_file(const std::string& path, std::string* out)
{
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    out->clear();
    char buf[65536];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            close(fd);
            return false;
        }
        if (n == 0) break;
        out->append(buf, (size_t)n);
    }
    close(fd);
    return true;
}

bool write_file_atomic(const std::string& path, const std::string& data, int mode)
{
    std::string tmp = path + ".tmp." + std::to_string(getpid());
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) return false;
    size_t off = 0;
    while (off < data.size()) {
        ssize_t n = write(fd, data.data() + off, data.size() - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            close(fd);
            unlink(tmp.c_str());
            return false;
        }
        off += (size_t)n;
    }
    fchmod(fd, mode);
    fsync(fd);
    close(fd);
    if (rename(tmp.c_str(), path.c_str()) != 0) {
        unlink(tmp.c_str());
        return false;
    }
    return true;
}

std::string local_hostname()
{
    char buf[256] = {0};
    if (gethostname(buf, sizeof buf - 1) != 0 || !buf[0]) return "localhost";
    std::string s = buf;
    size_t dot = s.find('.');
    if (dot != std::string::npos && dot > 0) s = s.substr(0, dot);
    return s;
}

std::string errno_str() { return strerror(errno); }

#include <termios.h>

bool read_password(const char* prompt, bool from_stdin, std::string* out)
{
    out->clear();
    if (from_stdin) {
        int c;
        while ((c = getchar()) != EOF && c != '\n') out->push_back((char)c);
        if (!out->empty() && out->back() == '\r') out->pop_back();
        return !(c == EOF && out->empty());
    }
    FILE* tty = fopen("/dev/tty", "r+");
    if (!tty) return false;
    fputs(prompt, tty);
    fflush(tty);
    struct termios old, noecho;
    bool have_term = tcgetattr(fileno(tty), &old) == 0;
    if (have_term) {
        noecho = old;
        noecho.c_lflag &= ~(tcflag_t)ECHO;
        tcsetattr(fileno(tty), TCSAFLUSH, &noecho);
    }
    int c;
    while ((c = fgetc(tty)) != EOF && c != '\n') out->push_back((char)c);
    if (have_term) tcsetattr(fileno(tty), TCSAFLUSH, &old);
    fputc('\n', tty);
    fclose(tty);
    return c != EOF || !out->empty();
}
