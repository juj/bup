#include "common/util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <chrono>

std::string home_dir() { return os_home_dir(); }

std::string bup_home_dir() { return path_join(home_dir(), ".bup"); }

bool make_dirs(const std::string& path, int mode)
{
    if (path.empty()) return false;
    if (os_exists(path)) return os_is_dir(path);
    std::string parent = path_dirname(path);
    if (parent != path && !parent.empty()) make_dirs(parent, mode);
    if (os_mkdir(path, mode)) return true;
    return errno == EEXIST && os_is_dir(path);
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

#ifdef _WIN32
static bool is_drive(const std::string& p)
{
    return p.size() >= 2 && p[1] == ':' && ((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z'));
}
#endif

// Length of the root prefix of an absolute path: "/" -> 1, "C:/x" -> 3,
// "//server/share/x" -> 14. 0 for relative paths.
static size_t root_length(const std::string& p)
{
#ifdef _WIN32
    if (is_drive(p)) return p.size() >= 3 && p[2] == '/' ? 3 : 0;
    if (p.size() > 2 && p[0] == '/' && p[1] == '/' && p[2] != '/') {
        size_t s = p.find('/', 2);
        if (s == std::string::npos) return p.size();
        size_t e = p.find('/', s + 1);
        return e == std::string::npos ? p.size() : e;
    }
#endif
    return !p.empty() && p[0] == '/' ? 1 : 0;
}

bool is_absolute_path(const std::string& path) { return root_length(path) > 0; }

bool is_root_path(const std::string& path) { return !path.empty() && root_length(path) == path.size(); }

std::string normalize_path(const std::string& in)
{
    std::string path = in;
#ifdef _WIN32
    std::replace(path.begin(), path.end(), '\\', '/');
    if (path.compare(0, 8, "//?/UNC/") == 0) path = "//" + path.substr(8);
    else if (path.compare(0, 4, "//?/") == 0) path = path.substr(4);
    std::string cwd = os_cwd();
    if (is_drive(path)) {
        if (path[0] >= 'a') path[0] = (char)(path[0] - 'a' + 'A');
        if (path.size() == 2 || path[2] != '/') {
            // "C:foo" is relative to the current directory if that is on C:.
            bool same = is_drive(cwd) && cwd[0] == path[0];
            path = path_join(same && path.size() > 2 ? cwd : path.substr(0, 2) + "/", path.substr(2));
        }
    } else if (root_length(path) <= 1) {
        size_t rl = root_length(cwd);
        if (!path.empty() && path[0] == '/') path = cwd.substr(0, rl) + "/" + path;
        else path = cwd + "/" + path;
    }
#else
    if (path.empty() || path[0] != '/') {
        std::string cwd = os_cwd();
        if (cwd.empty()) return in;
        path = cwd + "/" + path;
    }
#endif
    size_t rl = root_length(path);
    std::vector<std::string> parts;
    for (const std::string& c : split_path(path.substr(rl))) {
        if (c == ".") continue;
        if (c == "..") {
            if (!parts.empty()) parts.pop_back();
            continue;
        }
        parts.push_back(c);
    }
    std::string out = path.substr(0, rl);
    for (const std::string& c : parts) out = path_join(out, c);
    return out;
}

std::string user_path(const std::string& path) { return os_true_path(normalize_path(path)); }

std::string path_join(const std::string& a, const std::string& b)
{
    if (a.empty()) return b;
    if (b.empty()) return a;
    if (a.back() == '/') return a + b;
    return a + "/" + b;
}

std::string path_dirname(const std::string& path)
{
    size_t rl = root_length(path);
    if (rl == path.size()) return path;  // the parent of a root is itself
    size_t p = path.find_last_of('/');
    if (p == std::string::npos) return "";
    return path.substr(0, std::max(p, rl));
}

std::string path_basename(const std::string& path)
{
    size_t p = path.find_last_of('/');
    return p == std::string::npos ? path : path.substr(p + 1);
}

bool path_equal(const std::string& a, const std::string& b) { return a == b || os_fold_case(a) == os_fold_case(b); }

bool path_is_within(const std::string& path, const std::string& root)
{
    if (root == "/") return is_absolute_path(path);
    if (root.empty() || path.size() < root.size()) return false;
    if (path.size() > root.size() && root.back() != '/' && path[root.size()] != '/') return false;
    return path.compare(0, root.size(), root) == 0 || path_equal(path.substr(0, root.size()), root);
}

std::string path_below(const std::string& path, const std::string& root)
{
    if (root == "/") return !path.empty() && path[0] == '/' ? path.substr(1) : path;
    if (path.size() <= root.size()) return "";
    return path.substr(root.back() == '/' ? root.size() : root.size() + 1);
}

std::vector<std::string> path_chain(const std::string& dir)
{
    std::vector<std::string> out;
    size_t rl = root_length(dir);
    std::string cur = dir.substr(0, rl);
    out.push_back(cur);
    for (const std::string& comp : split_path(dir.substr(rl))) {
        cur = path_join(cur, comp);
        out.push_back(cur);
    }
    return out;
}

std::string wire_path(const std::string& path)
{
#ifdef _WIN32
    if (is_drive(path)) {
        std::string out = "/" + path.substr(0, 1) + path.substr(2);
        if (out.back() == '/') out.pop_back();
        return out;
    }
    if (path.compare(0, 2, "//") == 0) return "/UNC" + path.substr(1);
#endif
    return path;
}

std::string relative_path(const std::string& from_dir, const std::string& to)
{
    std::vector<std::string> a = split_path(from_dir), b = split_path(to);
    size_t common = 0;
    while (common < a.size() && common < b.size() && path_equal(a[common], b[common])) common++;
    std::string out;
    for (size_t i = common; i < a.size(); i++) out += out.empty() ? ".." : "/..";
    for (size_t i = common; i < b.size(); i++) out += (out.empty() ? "" : "/") + b[i];
    return out.empty() ? "." : out;
}

std::string version_timestamp(time_t t)
{
    struct tm tm;
    os_localtime(t, &tm);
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

static const size_t MAX_COMPONENT = 255;

// Length in the units the file system counts: bytes, or UTF-16 on Windows
// and macOS (APFS, HFS+).
#if defined(_WIN32) || defined(__APPLE__)
#define BUP_UTF16_NAMES
#endif
static size_t component_length(const std::string& name)
{
#ifdef BUP_UTF16_NAMES
    size_t n = 0;
    for (unsigned char c : name) n += (c & 0xC0) == 0x80 ? 0 : c >= 0xF0 ? 2 : 1;
    return n;
#else
    return name.size();
#endif
}

std::string fit_component(const std::string& name)
{
    if (component_length(name) <= MAX_COMPONENT) return name;
    std::string out = name;
#ifdef BUP_UTF16_NAMES
    while (component_length(out) > MAX_COMPONENT) {
        size_t n = 1;
        while (n < out.size() && ((unsigned char)out[n] & 0xC0) == 0x80) n++;
        out.erase(0, n);
    }
#else
    out = out.substr(out.size() - MAX_COMPONENT);
#endif
    return out;
}

#ifdef _WIN32
// NUL, CON, COM1, ... also with an extension ("nul.txt").
static bool is_device_name(const std::string& name)
{
    std::string stem = os_fold_case(name.substr(0, name.find('.')));
    while (!stem.empty() && stem.back() == ' ') stem.pop_back();
    if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul" || stem == "conin$" || stem == "conout$")
        return true;
    return stem.size() == 4 && (stem.compare(0, 3, "com") == 0 || stem.compare(0, 3, "lpt") == 0) && stem[3] >= '0' &&
           stem[3] <= '9';
}
#endif

std::string escape_component(const std::string& name)
{
    if (name.empty() || name == "." || name == "..") return "";
    std::string out = name;
    for (char& c : out)
        if (c == '/' || c == '\0') c = '_';
#ifdef _WIN32
    for (char& c : out)
        if ((unsigned char)c < 0x20 || strchr("<>:\"\\|?*", c)) c = '_';
    if (out.back() == '.' || out.back() == ' ') out.back() = '_';
    if (is_device_name(out)) out = "_" + out;
#endif
    if (component_length(out) > MAX_COMPONENT) return "";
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
    // The account names a directory in the silo root.
    return escape_component(name) == name;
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
    os_localtime(t, &tm);
    char buf[32];
    strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S", &tm);
    return buf;
}

int64_t now_ns()
{
    using namespace std::chrono;
    return (int64_t)duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
}

int64_t now_seconds() { return (int64_t)time(nullptr); }

double monotonic_seconds()
{
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

bool read_whole_file(const std::string& path, std::string* out)
{
    int fd = os_open_read(path, true);
#ifdef _WIN32
    // Opening can fail for a moment while another process replaces the file.
    for (int i = 0; i < 10 && fd < 0 && (errno == EACCES || errno == EBUSY); i++) {
        os_sleep_ms(10);
        fd = os_open_read(path, true);
    }
#endif
    if (fd < 0) return false;
    out->clear();
    char buf[65536];
    int64_t n;
    while ((n = os_read(fd, buf, sizeof buf)) > 0) out->append(buf, (size_t)n);
    os_close(fd);
    return n == 0;
}

bool write_file_atomic(const std::string& path, const std::string& data, int mode)
{
    std::string tmp = path + ".tmp." + std::to_string(os_getpid());
    os_unlink(tmp);  // left over from a crash
    int fd = os_open_write(tmp, true, mode);
    if (fd < 0) return false;
    bool ok = os_write_all(fd, data.data(), data.size());
    if (ok) os_fsync(fd);
    os_close(fd);
    if (ok) ok = os_rename(tmp, path);
    if (!ok) {
        int e = errno;
        os_unlink(tmp);
        errno = e;
    }
    return ok;
}

std::string local_hostname()
{
    std::string s = os_hostname();
    if (s.empty()) return "localhost";
    size_t dot = s.find('.');
    if (dot != std::string::npos && dot > 0) s = s.substr(0, dot);
    return s;
}

std::string errno_str() { return os_error_str(); }

bool read_password(const char* prompt, bool from_stdin, std::string* out)
{
    out->clear();
    if (from_stdin) {
        int c;
        while ((c = getchar()) != EOF && c != '\n') out->push_back((char)c);
        if (!out->empty() && out->back() == '\r') out->pop_back();
        return !(c == EOF && out->empty());
    }
    return os_prompt(prompt, false, out);
}
