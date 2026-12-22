// The macOS-only parts of the OS layer; see os_posix.cpp for the rest.
#include "common/os.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/clonefile.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>

#include <CoreFoundation/CoreFoundation.h>
#include <SystemConfiguration/SystemConfiguration.h>

// ---- file metadata -----------------------------------------------------------

static int64_t ts_ns(const struct timespec& t) { return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec; }

static void fill_info(const struct stat& st, FileInfo* out)
{
    *out = FileInfo();
    if (S_ISREG(st.st_mode)) out->kind = FK_FILE;
    else if (S_ISDIR(st.st_mode)) out->kind = FK_DIR;
    else if (S_ISLNK(st.st_mode)) out->kind = FK_SYMLINK;
    // iCloud Drive and other file providers: the content is not on this Mac.
    out->cloud_only = out->kind == FK_FILE && (st.st_flags & SF_DATALESS);
    out->size = (uint64_t)st.st_size;
    out->mtime_ns = ts_ns(st.st_mtimespec);
    out->btime_ns = ts_ns(st.st_birthtimespec);
    out->ctime_ns = ts_ns(st.st_ctimespec);
    out->nlink = st.st_nlink;
    out->mode = st.st_mode & 0777;
}

bool os_stat(const std::string& path, bool follow, FileInfo* out)
{
    struct stat st;
    if ((follow ? stat(path.c_str(), &st) : lstat(path.c_str(), &st)) != 0) return false;
    fill_info(st, out);
    return true;
}

bool os_fstat(int fd, FileInfo* out)
{
    struct stat st;
    if (fstat(fd, &st) != 0) return false;
    fill_info(st, out);
    return true;
}

// ---- file I/O ------------------------------------------------------------------

// On macOS, fsync() only hands the data to the drive, which may keep it in a
// volatile cache; F_FULLFSYNC makes the drive write its cache out too.
bool os_fsync(int fd) { return fcntl(fd, F_FULLFSYNC) == 0 || fsync(fd) == 0; }

bool os_sync_files(const std::string&, const std::vector<std::string>& files)
{
    // An fsync() for each file is cheap. The expensive part, flushing the
    // drive's cache, covers all of them at once.
    for (size_t i = 0; i < files.size(); i++) {
        int fd = open(files[i].c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return false;
        bool ok = i + 1 == files.size() ? os_fsync(fd) : fsync(fd) == 0;
        close(fd);
        if (!ok) return false;
    }
    return true;
}

// ---- directory entries -----------------------------------------------------------

bool os_rename_noreplace(const std::string& from, const std::string& to)
{
    if (renamex_np(from.c_str(), to.c_str(), RENAME_EXCL) == 0) return true;
    if (errno != ENOTSUP && errno != EINVAL) return false;
    // Not supported by every file system (network shares). A tiny race,
    // harmless because all writers hold the store lock.
    if (os_exists(to)) {
        errno = EEXIST;
        return false;
    }
    return os_rename(from, to);
}

bool os_reflink(const std::string& existing, const std::string& path)
{
    return clonefile(existing.c_str(), path.c_str(), CLONE_NOFOLLOW) == 0;
}

static struct timespec to_timespec(int64_t ns)
{
    struct timespec ts;
    ts.tv_sec = ns / 1000000000LL;
    ts.tv_nsec = ns % 1000000000LL;
    if (ts.tv_nsec < 0) {
        ts.tv_sec -= 1;
        ts.tv_nsec += 1000000000LL;
    }
    return ts;
}

bool os_set_times(const std::string& path, int64_t mtime_ns, int64_t btime_ns)
{
    struct timespec ts[2] = {to_timespec(mtime_ns), to_timespec(mtime_ns)};
    if (utimensat(AT_FDCWD, path.c_str(), ts, AT_SYMLINK_NOFOLLOW) != 0) return false;
    if (btime_ns == 0) return true;
    // Second, because a modification time before the creation time moves the
    // latter back. File systems without creation times refuse; never mind.
    struct attrlist al;
    memset(&al, 0, sizeof al);
    al.bitmapcount = ATTR_BIT_MAP_COUNT;
    al.commonattr = ATTR_CMN_CRTIME;
    struct timespec bt = to_timespec(btime_ns);
    setattrlist(path.c_str(), &al, &bt, sizeof bt, FSOPT_NOFOLLOW);
    return true;
}

// ---- file systems ----------------------------------------------------------------

// APFS compresses single files after they are written, not whole directories.
const char* os_enable_compression(const std::string&) { return nullptr; }

std::vector<std::string> os_mount_points()
{
    std::vector<std::string> out;
    struct statfs* mounts = nullptr;
    int n = getmntinfo_r_np(&mounts, MNT_NOWAIT);
    for (int i = 0; i < n; i++) out.push_back(mounts[i].f_mntonname);
    free(mounts);
    return out;
}

// ---- names -----------------------------------------------------------------------

// APFS and HFS+ ignore case and also Unicode normalization: "é" is the same
// name whether stored as one character or as "e" plus an accent. Decomposed
// form keeps the order of ASCII prefixes, which os_name_compare() relies on.
std::string os_fold_case(const std::string& s)
{
    std::string out = s;
    bool ascii = true;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        else if ((unsigned char)c >= 0x80) ascii = false;
    }
    if (ascii) return out;
    CFStringRef in = CFStringCreateWithBytes(nullptr, (const UInt8*)s.data(), (CFIndex)s.size(), kCFStringEncodingUTF8, false);
    if (!in) return out;  // not valid UTF-8
    CFMutableStringRef m = CFStringCreateMutableCopy(nullptr, 0, in);
    CFRelease(in);
    CFStringNormalize(m, kCFStringNormalizationFormD);
    CFStringFold(m, kCFCompareCaseInsensitive, nullptr);
    CFStringNormalize(m, kCFStringNormalizationFormD);
    CFRange all = CFRangeMake(0, CFStringGetLength(m));
    CFIndex bytes = 0;
    CFStringGetBytes(m, all, kCFStringEncodingUTF8, 0, false, nullptr, 0, &bytes);
    out.resize((size_t)bytes);
    CFStringGetBytes(m, all, kCFStringEncodingUTF8, 0, false, (UInt8*)&out[0], bytes, nullptr);
    CFRelease(m);
    return out;
}

int os_name_compare(const std::string& a, const std::string& b)
{
    size_t n = a.size() < b.size() ? a.size() : b.size();
    for (size_t i = 0; i < n; i++) {
        unsigned char x = (unsigned char)a[i], y = (unsigned char)b[i];
        if ((x | y) >= 0x80) return os_fold_case(a).compare(os_fold_case(b));
        if (x >= 'A' && x <= 'Z') x = (unsigned char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (unsigned char)(y - 'A' + 'a');
        if (x != y) return x < y ? -1 : 1;
    }
    return a.size() == b.size() ? 0 : a.size() < b.size() ? -1 : 1;
}

std::string os_true_path(const std::string& path)
{
    // One component at a time: unlike realpath(), this keeps symlinks.
    std::string out = "/";
    size_t i = 1;
    while (i < path.size()) {
        size_t j = path.find('/', i);
        if (j == std::string::npos) j = path.size();
        std::string name = path.substr(i, j - i);
        std::string prefix = out.back() == '/' ? out : out + "/";
        struct attrlist al;
        memset(&al, 0, sizeof al);
        al.bitmapcount = ATTR_BIT_MAP_COUNT;
        al.commonattr = ATTR_CMN_NAME;
        struct __attribute__((packed, aligned(4))) {
            uint32_t length;
            attrreference_t ref;
            char data[NAME_MAX * 3 + 1];
        } buf;
        if (getattrlist((prefix + name).c_str(), &al, &buf, sizeof buf, FSOPT_NOFOLLOW) == 0) {
            std::string disk = (const char*)&buf.ref + buf.ref.attr_dataoffset;
            // A volume has another name than its mount point, and a hardlink
            // may report the name of another link.
            if (os_name_compare(disk, name) == 0) name = disk;
        }
        out = prefix + name;
        i = j + 1;
    }
    return out;
}

// ---- process and environment ---------------------------------------------------------

std::string os_self_exe()
{
    char buf[PATH_MAX];
    uint32_t size = sizeof buf;
    std::string s;
    return _NSGetExecutablePath(buf, &size) == 0 && os_realpath(buf, &s) ? s : "";
}

// The Bonjour name ("Johns-MacBook"). Unlike gethostname(), it does not
// change with the network the Mac is connected to.
std::string os_hostname()
{
    char buf[256] = {0};
    CFStringRef name = SCDynamicStoreCopyLocalHostName(nullptr);
    if (name) {
        bool ok = CFStringGetCString(name, buf, sizeof buf, kCFStringEncodingUTF8);
        CFRelease(name);
        if (ok && buf[0]) return buf;
    }
    return gethostname(buf, sizeof buf - 1) == 0 ? buf : "";
}

long os_gettid()
{
    uint64_t id = 0;
    pthread_threadid_np(nullptr, &id);
    return (long)id;
}
