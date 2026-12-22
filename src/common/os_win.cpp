#include "common/os.h"
#include "common/os_win.h"

#include <windows.h>
#include <winioctl.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlobj.h>

#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <thread>

#ifndef FILE_RENAME_FLAG_IGNORE_READONLY_ATTRIBUTE  // Windows 10 SDK before 19041
#define FILE_RENAME_FLAG_IGNORE_READONLY_ATTRIBUTE 0x00000040
#endif

// ---- strings and errors ------------------------------------------------------------

std::wstring os_wide(const std::string& s)
{
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

// Returns false if `s` is not valid UTF-16 (NTFS permits such names).
static bool utf8_strict(const wchar_t* s, std::string* out)
{
    int len = (int)wcslen(s);
    out->clear();
    if (len == 0) return true;
    int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, s, len, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return false;
    out->resize((size_t)n);
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, s, len, &(*out)[0], n, nullptr, nullptr);
    return true;
}

std::string os_utf8(const std::wstring& s)
{
    if (s.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), &out[0], n, nullptr, nullptr);
    return out;
}

static bool has_drive(const std::string& p)
{
    return p.size() >= 2 && p[1] == ':' && ((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z'));
}

std::wstring os_wide_native(const std::string& path)
{
    std::wstring w = os_wide(path);
    for (wchar_t& c : w)
        if (c == L'/') c = L'\\';
    return w;
}

std::wstring os_wide_path(const std::string& path)
{
    std::wstring w = os_wide_native(path);
    if (has_drive(path) && w.size() >= 3 && w[2] == L'\\') return L"\\\\?\\" + w;
    if (w.size() > 2 && w[0] == L'\\' && w[1] == L'\\' && w[2] != L'?' && w[2] != L'.')
        return L"\\\\?\\UNC\\" + w.substr(2);
    return w;
}

// Converts an API path ("\\?\C:\x", "C:\x", "\\srv\share") to bup's form.
static std::string from_native(std::wstring w)
{
    if (w.compare(0, 8, L"\\\\?\\UNC\\") == 0) w = L"\\\\" + w.substr(8);
    else if (w.compare(0, 4, L"\\\\?\\") == 0 || w.compare(0, 4, L"\\??\\") == 0) w = w.substr(4);
    std::string s = os_utf8(w);
    for (char& c : s)
        if (c == '\\') c = '/';
    if (has_drive(s) && s[0] >= 'a') s[0] = (char)(s[0] - 'a' + 'A');
    while (s.size() > 3 && s.back() == '/') s.pop_back();
    return s;
}

std::string os_win_error_str(unsigned long code)
{
    wchar_t* msg = nullptr;
    DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             nullptr, code, 0, (wchar_t*)&msg, 0, nullptr);
    std::wstring w(msg ? msg : L"", n);
    if (msg) LocalFree(msg);
    while (!w.empty() && (w.back() == L'\n' || w.back() == L'\r' || w.back() == L'.' || w.back() == L' ')) w.pop_back();
    return w.empty() ? "Windows error " + std::to_string(code) : os_utf8(w);
}

static thread_local DWORD t_win_error;
static thread_local int t_win_errno;

// Records a Win32 error as errno. Always returns false.
static bool fail(DWORD e)
{
    int v;
    switch (e) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_NAME:
    case ERROR_BAD_NETPATH:
    case ERROR_BAD_NET_NAME: v = ENOENT; break;
    case ERROR_ACCESS_DENIED: v = EACCES; break;
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION: v = EBUSY; break;
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS: v = EEXIST; break;
    case ERROR_DIR_NOT_EMPTY: v = ENOTEMPTY; break;
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL: v = ENOSPC; break;
    case ERROR_PRIVILEGE_NOT_HELD: v = EPERM; break;
    case ERROR_TOO_MANY_LINKS: v = EMLINK; break;
    case ERROR_NOT_SUPPORTED:
    case ERROR_INVALID_FUNCTION: v = ENOSYS; break;
    default: v = EIO;
    }
    t_win_error = e;
    t_win_errno = v;
    errno = v;
    return false;
}

std::string os_error_str()
{
    if (t_win_error && errno == t_win_errno) return os_win_error_str(t_win_error);
    return strerror(errno);
}

struct Handle {
    HANDLE h;
    explicit Handle(HANDLE x) : h(x) {}
    ~Handle() { if (ok()) CloseHandle(h); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    bool ok() const { return h != INVALID_HANDLE_VALUE && h != nullptr; }
};

static const DWORD SHARE_ALL = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

// Opens a file, directory or link itself (not its target).
static HANDLE open_entry(const std::string& path, DWORD access, bool follow = false)
{
    return CreateFileW(os_wide_path(path).c_str(), access, SHARE_ALL, nullptr, OPEN_EXISTING,
                       FILE_FLAG_BACKUP_SEMANTICS | (follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT), nullptr);
}

// ---- file metadata -----------------------------------------------------------

static const int64_t EPOCH_DIFF = 116444736000000000LL;  // 1601 -> 1970 in 100 ns units

static int64_t filetime_ns(int64_t t) { return t == 0 ? 0 : (t - EPOCH_DIFF) * 100; }
static int64_t filetime_ns(const FILETIME& f)
{
    return filetime_ns((int64_t)(((uint64_t)f.dwHighDateTime << 32) | f.dwLowDateTime));
}

static FILETIME ns_filetime(int64_t ns)
{
    int64_t q = ns / 100;
    if (ns % 100 < 0) q--;
    uint64_t t = (uint64_t)(q + EPOCH_DIFF);
    FILETIME f;
    f.dwLowDateTime = (DWORD)t;
    f.dwHighDateTime = (DWORD)(t >> 32);
    return f;
}

static void classify(DWORD attrs, DWORD tag, FileInfo* out)
{
    bool dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    out->mode = dir ? 0755 : (attrs & FILE_ATTRIBUTE_READONLY) ? 0444 : 0644;
    out->cloud_only = !dir && (attrs & (FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN |
                                        FILE_ATTRIBUTE_OFFLINE)) != 0;
    out->hidden = (attrs & FILE_ATTRIBUTE_HIDDEN) != 0;
    out->kind = dir ? FK_DIR : FK_FILE;
    if (attrs & FILE_ATTRIBUTE_DEVICE) out->kind = FK_OTHER;
    if (!(attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return;
    if (tag == IO_REPARSE_TAG_SYMLINK) {
        out->kind = FK_SYMLINK;
        out->link_to_dir = dir;
    } else if (tag == IO_REPARSE_TAG_MOUNT_POINT) {
        out->kind = FK_MOUNT;
    } else if (tag == IO_REPARSE_TAG_WOF || tag == IO_REPARSE_TAG_DEDUP || tag == IO_REPARSE_TAG_HSM ||
               tag == IO_REPARSE_TAG_HSM2 || tag == 0x80000021 /* ONEDRIVE */ ||
               (tag & 0xFFFF0FFF) == IO_REPARSE_TAG_CLOUD) {
        // Ordinary files and folders whose storage is managed by a filter.
    } else {
        out->kind = FK_OTHER;  // Unix socket, app execution alias, ...
    }
}

static bool info_from_handle(HANDLE h, FileInfo* out)
{
    BY_HANDLE_FILE_INFORMATION bi;
    if (!GetFileInformationByHandle(h, &bi)) return fail(GetLastError());
    *out = FileInfo();
    FILE_ATTRIBUTE_TAG_INFO ti = {0, 0};
    if (bi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        GetFileInformationByHandleEx(h, FileAttributeTagInfo, &ti, sizeof ti);
    classify(bi.dwFileAttributes, ti.ReparseTag, out);
    out->size = ((uint64_t)bi.nFileSizeHigh << 32) | bi.nFileSizeLow;
    out->mtime_ns = filetime_ns(bi.ftLastWriteTime);
    out->btime_ns = filetime_ns(bi.ftCreationTime);
    out->nlink = bi.nNumberOfLinks;
    FILE_BASIC_INFO basic;
    out->ctime_ns = GetFileInformationByHandleEx(h, FileBasicInfo, &basic, sizeof basic)
                        ? filetime_ns(basic.ChangeTime.QuadPart)
                        : out->mtime_ns;
    return true;
}

bool os_stat(const std::string& path, bool follow, FileInfo* out)
{
    Handle h(open_entry(path, FILE_READ_ATTRIBUTES, follow));
    if (h.ok()) return info_from_handle(h.h, out);
    DWORD e = GetLastError();
    if (follow || (e != ERROR_ACCESS_DENIED && e != ERROR_SHARING_VIOLATION)) return fail(e);
    // Files such as pagefile.sys refuse even this; the directory still lists them.
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW(os_wide_path(path).c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return fail(e);
    FindClose(f);
    *out = FileInfo();
    classify(fd.dwFileAttributes, fd.dwReserved0, out);
    out->size = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
    out->mtime_ns = out->ctime_ns = filetime_ns(fd.ftLastWriteTime);
    out->btime_ns = filetime_ns(fd.ftCreationTime);
    return true;
}

bool os_fstat(int fd, FileInfo* out) { return info_from_handle((HANDLE)_get_osfhandle(fd), out); }

bool os_exists(const std::string& path)
{
    FileInfo fi;
    return os_stat(path, false, &fi);
}

bool os_is_dir(const std::string& path)
{
    FileInfo fi;
    return os_stat(path, true, &fi) && fi.kind == FK_DIR;
}

bool os_is_sparse(const std::string& path, uint64_t size)
{
    if (size == 0) return false;
    DWORD attrs = GetFileAttributesW(os_wide_path(path).c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_SPARSE_FILE)) return false;
    Handle h(CreateFileW(os_wide_path(path).c_str(), FILE_READ_DATA, SHARE_ALL, nullptr, OPEN_EXISTING, 0, nullptr));
    if (!h.ok()) return false;
    // The sparse flag alone does not mean there are holes: look at the first
    // allocated range, which covers the whole file when there are none.
    FILE_ALLOCATED_RANGE_BUFFER q, r[1];
    q.FileOffset.QuadPart = 0;
    q.Length.QuadPart = (LONGLONG)size;
    DWORD got = 0;
    if (!DeviceIoControl(h.h, FSCTL_QUERY_ALLOCATED_RANGES, &q, sizeof q, r, sizeof r, &got, nullptr) &&
        GetLastError() != ERROR_MORE_DATA)
        return false;
    if (got < sizeof r[0]) return true;
    return r[0].FileOffset.QuadPart > 0 || (uint64_t)r[0].Length.QuadPart < size;
}

// ---- file I/O ------------------------------------------------------------------

static int to_fd(HANDLE h, int flags)
{
    if (h == INVALID_HANDLE_VALUE) {
        fail(GetLastError());
        return -1;
    }
    int fd = _open_osfhandle((intptr_t)h, flags | _O_BINARY | _O_NOINHERIT);
    if (fd < 0) CloseHandle(h);
    return fd;
}

int os_open_read(const std::string& path, bool follow)
{
    // FILE_FLAG_OPEN_REPARSE_POINT would bypass the filters that provide the
    // content of deduplicated and cloud files, so check for links up front.
    FileInfo fi;
    if (!follow && os_stat(path, false, &fi) && fi.kind != FK_FILE) {
        errno = fi.kind == FK_DIR ? EISDIR : ELOOP;
        return -1;
    }
    return to_fd(CreateFileW(os_wide_path(path).c_str(), GENERIC_READ, SHARE_ALL, nullptr, OPEN_EXISTING,
                             FILE_FLAG_SEQUENTIAL_SCAN, nullptr),
                 _O_RDONLY);
}

// Security descriptor granting access to the current user, SYSTEM and
// administrators only (not inheriting from the folder). Free with LocalFree.
static PSECURITY_DESCRIPTOR private_descriptor()
{
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return nullptr;
    Handle guard(tok);
    alignas(TOKEN_USER) char buf[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    DWORD len;
    if (!GetTokenInformation(tok, TokenUser, buf, sizeof buf, &len)) return nullptr;
    wchar_t* sid = nullptr;
    if (!ConvertSidToStringSidW(((TOKEN_USER*)buf)->User.Sid, &sid)) return nullptr;
    std::wstring sddl = std::wstring(L"D:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;") + sid + L")";
    LocalFree(sid);
    PSECURITY_DESCRIPTOR sd = nullptr;
    ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr);
    return sd;
}

int os_open_write(const std::string& path, bool must_be_new, int mode)
{
    SECURITY_ATTRIBUTES sa = {sizeof sa, nullptr, FALSE};
    if ((mode & 077) == 0) {
        sa.lpSecurityDescriptor = private_descriptor();
        if (!sa.lpSecurityDescriptor) {
            fail(GetLastError());
            return -1;  // never fall back to a file others can read
        }
    }
    HANDLE h = CreateFileW(os_wide_path(path).c_str(), GENERIC_WRITE, SHARE_ALL, &sa,
                           must_be_new ? CREATE_NEW : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    int fd = to_fd(h, 0);
    if (sa.lpSecurityDescriptor) LocalFree(sa.lpSecurityDescriptor);
    return fd;
}

int os_open_temp(const std::string& dir, const std::string& prefix, std::string* path, int)
{
    static volatile LONG counter;
    for (int i = 0; i < 10000; i++) {
        std::string p = dir + "/" + prefix + std::to_string(os_getpid()) + "-" +
                        std::to_string((unsigned long)InterlockedIncrement(&counter));
        int fd = os_open_write(p, true, 0644);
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
    DWORD got = 0;
    if (!ReadFile((HANDLE)_get_osfhandle(fd), buf, (DWORD)(n > (1u << 30) ? (1u << 30) : n), &got, nullptr)) {
        DWORD e = GetLastError();
        if (e == ERROR_HANDLE_EOF || e == ERROR_BROKEN_PIPE) return 0;
        fail(e);
        return -1;
    }
    return got;
}

bool os_write_all(int fd, const void* data, size_t n)
{
    const char* p = (const char*)data;
    while (n > 0) {
        DWORD w = 0;
        if (!WriteFile((HANDLE)_get_osfhandle(fd), p, (DWORD)(n > (1u << 30) ? (1u << 30) : n), &w, nullptr) || w == 0)
            return fail(GetLastError());
        p += w;
        n -= w;
    }
    return true;
}

bool os_fsync(int fd) { return _commit(fd) == 0; }

bool os_sync_files(const std::string&, const std::vector<std::string>& files)
{
    // Windows cannot flush a whole volume without administrator rights.
    // Flushing several files at once lets NTFS and the disk combine the
    // writes, which is much faster than one after another.
    std::atomic<size_t> next{0};
    std::atomic<bool> ok{true};
    std::atomic<DWORD> first_error{ERROR_SUCCESS};
    auto work = [&] {
        for (size_t i; (i = next++) < files.size();) {
            HANDLE h = CreateFileW(os_wide_path(files[i]).c_str(), GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
            bool done = h != INVALID_HANDLE_VALUE && FlushFileBuffers(h);
            DWORD e = done ? ERROR_SUCCESS : GetLastError();
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
            if (!done) {
                DWORD expected = ERROR_SUCCESS;
                first_error.compare_exchange_strong(expected, e);
                ok = false;
            }
        }
    };
    size_t n = files.size() < 8 ? files.size() : 8;
    std::vector<std::thread> threads;
    for (size_t t = 1; t < n; t++) threads.emplace_back(work);
    work();
    for (std::thread& t : threads) t.join();
    return ok ? true : fail(first_error);
}
void os_close(int fd) { _close(fd); }

FILE* os_fopen(const std::string& path, const char* mode)
{
    std::wstring m = os_wide(mode);
    if (m.find(L'b') == std::wstring::npos) m += L'b';
    m += L'N';  // not inherited by child processes
    return _wfopen(os_wide_path(path).c_str(), m.c_str());
}

bool os_fsync_file(FILE* f) { return _commit(_fileno(f)) == 0; }

// ---- directory entries -----------------------------------------------------------

bool os_list_dir(const std::string& path, std::vector<std::string>* names, std::vector<std::string>* unusable)
{
    names->clear();
    std::wstring pat = os_wide_path(path);
    pat += pat.empty() || pat.back() != L'\\' ? L"\\*" : L"*";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND) return true;  // an empty drive root has no "."
        return fail(e);
    }
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        std::string n;
        if (utf8_strict(fd.cFileName, &n)) names->push_back(n);
        else if (unusable) unusable->push_back(os_utf8(fd.cFileName));
    } while (FindNextFileW(h, &fd));
    DWORD e = GetLastError();
    FindClose(h);
    // A partial listing would look like deletions, so report it as a failure.
    return e == ERROR_NO_MORE_FILES ? true : fail(e);
}

bool os_mkdir(const std::string& path, int)
{
    return CreateDirectoryW(os_wide_path(path).c_str(), nullptr) ? true : fail(GetLastError());
}

bool os_rmdir(const std::string& path)
{
    return RemoveDirectoryW(os_wide_path(path).c_str()) ? true : fail(GetLastError());
}

// Virus scanners and the search indexer briefly open files that were just
// written, which makes renames and deletes fail. Retries for about a second.
template <class F>
static bool with_retry(F op)
{
    DWORD e = ERROR_SUCCESS;
    for (int i = 0; i < 12; i++) {
        e = op();
        if (e == ERROR_SUCCESS) return true;
        if (e != ERROR_SHARING_VIOLATION && e != ERROR_ACCESS_DENIED && e != ERROR_LOCK_VIOLATION &&
            e != ERROR_USER_MAPPED_FILE)
            break;
        Sleep(i < 4 ? 5 << i : 120);
    }
    return fail(e);
}

static bool unsupported(DWORD e)
{
    return e == ERROR_INVALID_PARAMETER || e == ERROR_NOT_SUPPORTED || e == ERROR_INVALID_FUNCTION ||
           e == ERROR_INVALID_LEVEL;
}

static DWORD unlink_once(const std::string& path)
{
    {
        Handle h(open_entry(path, DELETE | FILE_READ_ATTRIBUTES));
        if (!h.ok()) return GetLastError();
        FILE_DISPOSITION_INFO_EX di;
        di.Flags = FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS |
                   FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE;
        if (SetFileInformationByHandle(h.h, FileDispositionInfoEx, &di, sizeof di)) return ERROR_SUCCESS;
        if (!unsupported(GetLastError())) return GetLastError();
    }
    // FAT or a network share.
    std::wstring w = os_wide_path(path);
    DWORD attrs = GetFileAttributesW(w.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY))
        SetFileAttributesW(w.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
    return DeleteFileW(w.c_str()) ? ERROR_SUCCESS : GetLastError();
}

bool os_unlink(const std::string& path)
{
    FileInfo fi;
    if (!os_stat(path, false, &fi)) return false;
    if (fi.kind == FK_DIR) {
        errno = EISDIR;
        return false;
    }
    return with_retry([&] { return unlink_once(path); });
}

static DWORD rename_once(const std::string& from, const std::string& to, bool replace)
{
    std::wstring wto = os_wide_path(to);
    {
        Handle h(open_entry(from, DELETE | SYNCHRONIZE | FILE_READ_ATTRIBUTES));
        if (!h.ok()) return GetLastError();
        size_t bytes = sizeof(FILE_RENAME_INFO) + wto.size() * sizeof(wchar_t);
        std::vector<uint64_t> buf(bytes / 8 + 1);
        FILE_RENAME_INFO* ri = (FILE_RENAME_INFO*)buf.data();
        ri->Flags = FILE_RENAME_FLAG_POSIX_SEMANTICS |
                    (replace ? FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_IGNORE_READONLY_ATTRIBUTE : 0);
        ri->FileNameLength = (DWORD)(wto.size() * sizeof(wchar_t));
        memcpy(ri->FileName, wto.c_str(), (wto.size() + 1) * sizeof(wchar_t));
        if (SetFileInformationByHandle(h.h, FileRenameInfoEx, ri, (DWORD)bytes)) return ERROR_SUCCESS;
        if (!unsupported(GetLastError())) return GetLastError();
    }
    return MoveFileExW(os_wide_path(from).c_str(), wto.c_str(), replace ? MOVEFILE_REPLACE_EXISTING : 0)
               ? ERROR_SUCCESS
               : GetLastError();
}

bool os_rename(const std::string& from, const std::string& to)
{
    return with_retry([&] { return rename_once(from, to, true); });
}

bool os_rename_noreplace(const std::string& from, const std::string& to)
{
    return with_retry([&] { return rename_once(from, to, false); });
}

bool os_hardlink(const std::string& existing, const std::string& path)
{
    return CreateHardLinkW(os_wide_path(path).c_str(), os_wide_path(existing).c_str(), nullptr) ? true
                                                                                                : fail(GetLastError());
}

bool os_reflink(const std::string&, const std::string&) { return fail(ERROR_NOT_SUPPORTED); }  // NTFS has none

bool os_symlink(const std::string& target, const std::string& path, bool target_is_dir)
{
    DWORD flags = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;  // allowed in Developer Mode
    if (target_is_dir) flags |= SYMBOLIC_LINK_FLAG_DIRECTORY;
    std::wstring w = os_wide_path(path), t = os_wide_native(target);
    if (CreateSymbolicLinkW(w.c_str(), t.c_str(), flags)) return true;
    DWORD e = GetLastError();
    // Windows before 10 1703 does not know the "unprivileged" flag.
    if (e == ERROR_INVALID_PARAMETER &&
        CreateSymbolicLinkW(w.c_str(), t.c_str(), target_is_dir ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0))
        return true;
    return fail(e);
}

// From the Windows Driver Kit (ntifs.h), symlink variant.
struct SymlinkReparseData {
    ULONG tag;
    USHORT data_length, reserved;
    USHORT subst_offset, subst_length, print_offset, print_length;
    ULONG flags;
    WCHAR path[1];
};

bool os_readlink(const std::string& path, std::string* target)
{
    Handle h(open_entry(path, FILE_READ_ATTRIBUTES));
    if (!h.ok()) return fail(GetLastError());
    std::vector<uint64_t> buf(MAXIMUM_REPARSE_DATA_BUFFER_SIZE / 8);
    DWORD got = 0;
    if (!DeviceIoControl(h.h, FSCTL_GET_REPARSE_POINT, nullptr, 0, buf.data(), MAXIMUM_REPARSE_DATA_BUFFER_SIZE, &got,
                         nullptr))
        return fail(GetLastError());
    const SymlinkReparseData* d = (const SymlinkReparseData*)buf.data();
    if (d->tag != IO_REPARSE_TAG_SYMLINK) {
        errno = EINVAL;
        return false;
    }
    USHORT off = d->print_length ? d->print_offset : d->subst_offset;
    USHORT len = d->print_length ? d->print_length : d->subst_length;
    *target = from_native(std::wstring(d->path + off / 2, len / 2));
    return true;
}

bool os_realpath(const std::string& path, std::string* out)
{
    Handle h(open_entry(path, FILE_READ_ATTRIBUTES, true));
    if (!h.ok()) return fail(GetLastError());
    std::wstring w(512, L'\0');
    DWORD n = GetFinalPathNameByHandleW(h.h, &w[0], (DWORD)w.size(), FILE_NAME_NORMALIZED);
    if (n >= w.size()) {
        w.resize(n + 1);
        n = GetFinalPathNameByHandleW(h.h, &w[0], (DWORD)w.size(), FILE_NAME_NORMALIZED);
    }
    if (n == 0 || n >= w.size()) return fail(GetLastError());
    w.resize(n);
    *out = from_native(w);
    return true;
}

bool os_set_times(const std::string& path, int64_t mtime_ns, int64_t btime_ns)
{
    Handle h(open_entry(path, FILE_WRITE_ATTRIBUTES));
    if (!h.ok()) return fail(GetLastError());
    FILETIME m = ns_filetime(mtime_ns), b = ns_filetime(btime_ns);
    return SetFileTime(h.h, btime_ns ? &b : nullptr, nullptr, &m) ? true : fail(GetLastError());
}

static bool add_attribute(const std::string& path, DWORD attr)
{
    std::wstring w = os_wide_path(path);
    DWORD attrs = GetFileAttributesW(w.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return fail(GetLastError());
    if ((attrs & attr) == attr) return true;
    return SetFileAttributesW(w.c_str(), (attrs & ~FILE_ATTRIBUTE_NORMAL) | attr) ? true : fail(GetLastError());
}

bool os_set_readonly(const std::string& path) { return add_attribute(path, FILE_ATTRIBUTE_READONLY); }
void os_set_hidden(const std::string& path) { add_attribute(path, FILE_ATTRIBUTE_HIDDEN); }

// ---- file systems ----------------------------------------------------------------

int os_lock_file(const std::string& path, bool* busy)
{
    *busy = false;
    int fd = to_fd(CreateFileW(os_wide_path(path).c_str(), GENERIC_READ | GENERIC_WRITE, SHARE_ALL, nullptr, OPEN_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr),
                   0);
    if (fd < 0) return -1;
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    if (LockFileEx((HANDLE)_get_osfhandle(fd), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov))
        return fd;
    DWORD e = GetLastError();
    *busy = e == ERROR_LOCK_VIOLATION || e == ERROR_IO_PENDING;
    fail(e);
    _close(fd);
    return -1;
}

const char* os_enable_compression(const std::string& dir)
{
    Handle h(open_entry(dir, GENERIC_READ | GENERIC_WRITE, true));
    if (!h.ok()) return nullptr;
    DWORD flags = 0;
    if (!GetVolumeInformationByHandleW(h.h, nullptr, 0, nullptr, nullptr, &flags, nullptr, 0) ||
        !(flags & FILE_FILE_COMPRESSION))
        return nullptr;
    BY_HANDLE_FILE_INFORMATION bi;
    if (GetFileInformationByHandle(h.h, &bi) && (bi.dwFileAttributes & FILE_ATTRIBUTE_COMPRESSED)) return "NTFS";
    USHORT fmt = COMPRESSION_FORMAT_DEFAULT;
    DWORD got;
    return DeviceIoControl(h.h, FSCTL_SET_COMPRESSION, &fmt, sizeof fmt, nullptr, 0, &got, nullptr) ? "NTFS" : nullptr;
}

bool os_is_ntfs(const std::string& path)
{
    Handle h(open_entry(path, FILE_READ_ATTRIBUTES, true));
    if (!h.ok()) return fail(GetLastError());
    wchar_t name[MAX_PATH + 1];
    if (!GetVolumeInformationByHandleW(h.h, nullptr, 0, nullptr, nullptr, nullptr, name, ARRAYSIZE(name)))
        return fail(GetLastError());
    return _wcsicmp(name, L"NTFS") == 0;
}

std::vector<std::string> os_mount_points() { return {}; }  // reported as FK_MOUNT instead

// ---- names -----------------------------------------------------------------------

std::string os_fold_case(const std::string& s)
{
    std::string out = s;
    bool ascii = true;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        else if ((unsigned char)c >= 0x80) ascii = false;
    }
    if (ascii) return out;
    std::wstring w = os_wide(s);
    LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, w.data(), (int)w.size(), &w[0], (int)w.size(), nullptr,
                  nullptr, 0);
    return os_utf8(w);
}

int os_name_compare(const std::string& a, const std::string& b)
{
    size_t n = a.size() < b.size() ? a.size() : b.size();
    for (size_t i = 0; i < n; i++) {
        unsigned char x = (unsigned char)a[i], y = (unsigned char)b[i];
        if ((x | y) >= 0x80) return os_fold_case(a).compare(os_fold_case(b));
        if (x >= 'A' && x <= 'Z') x = (unsigned char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (unsigned char)(y - 'A' + 'a');
        if (x != y) {
            // Later non-ASCII characters cannot change the order found here.
            return x < y ? -1 : 1;
        }
    }
    return a.size() == b.size() ? 0 : a.size() < b.size() ? -1 : 1;
}

std::string os_true_path(const std::string& path)
{
    std::string out;
    size_t i;
    if (has_drive(path)) {
        out = path.substr(0, 2) + "/";
        if (out[0] >= 'a') out[0] = (char)(out[0] - 'a' + 'A');
        i = 3;
    } else if (path.compare(0, 2, "//") == 0) {
        size_t p = path.find('/', 2);
        p = p == std::string::npos ? p : path.find('/', p + 1);
        if (p == std::string::npos) return path;
        out = path.substr(0, p) + "/";
        i = p + 1;
    } else {
        return path;
    }
    while (i < path.size()) {
        size_t j = path.find('/', i);
        if (j == std::string::npos) j = path.size();
        std::string name = path.substr(i, j - i);
        WIN32_FIND_DATAW fd;
        if (name.find_first_of("*?") == std::string::npos) {
            HANDLE h = FindFirstFileW(os_wide_path(out + name).c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE) {
                FindClose(h);
                name = os_utf8(fd.cFileName);
            }
        }
        out += name;
        i = j + 1;
        if (i < path.size()) out += "/";
    }
    return out;
}

std::string native_path(const std::string& path)
{
    std::string s = path;
    for (char& c : s)
        if (c == '/') c = '\\';
    return s;
}

// ---- process and environment ---------------------------------------------------------

static UINT g_old_cp;

void os_init_process()
{
    // bup's output is UTF-8.
    g_old_cp = GetConsoleOutputCP();
    if (g_old_cp && g_old_cp != CP_UTF8 && SetConsoleOutputCP(CP_UTF8))
        atexit([] { SetConsoleOutputCP(g_old_cp); });
}

std::vector<std::string> os_args(int, char**)
{
    std::vector<std::string> out;
    int n = 0;
    wchar_t** w = CommandLineToArgvW(GetCommandLineW(), &n);
    for (int i = 1; w && i < n; i++) out.push_back(os_utf8(w[i]));
    if (w) LocalFree(w);
    return out;
}

std::string os_env(const char* name)
{
    std::wstring n = os_wide(name), v(256, L'\0');
    DWORD len = GetEnvironmentVariableW(n.c_str(), &v[0], (DWORD)v.size());
    if (len >= v.size()) {
        v.resize(len);
        len = GetEnvironmentVariableW(n.c_str(), &v[0], (DWORD)v.size());
    }
    v.resize(len);
    return os_utf8(v);
}

// Always the Windows profile, even if a shell sets HOME: bup, bup_ui and the
// Explorer extension must agree on where the configuration is.
std::string os_home_dir()
{
    std::string p = os_env("USERPROFILE");
    if (!p.empty()) return from_native(os_wide(p));
    wchar_t* w = nullptr;
    if (SHGetKnownFolderPath(FOLDERID_Profile, 0, nullptr, &w) == S_OK) p = from_native(w);
    CoTaskMemFree(w);
    return p.empty() ? "C:/" : p;
}

std::string os_cwd()
{
    DWORD n = GetCurrentDirectoryW(0, nullptr);
    std::wstring w(n, L'\0');
    n = GetCurrentDirectoryW(n, &w[0]);
    w.resize(n);
    return from_native(w);
}

std::string os_self_exe()
{
    std::wstring w(32768, L'\0');
    w.resize(GetModuleFileNameW(nullptr, &w[0], (DWORD)w.size()));
    return from_native(w);
}

std::string os_hostname()
{
    wchar_t buf[256];
    DWORD n = 256;
    return GetComputerNameExW(ComputerNameDnsHostname, buf, &n) ? os_utf8(buf) : "";
}

int os_getpid() { return (int)GetCurrentProcessId(); }
long os_gettid() { return (long)GetCurrentThreadId(); }
void os_sleep_ms(int ms) { Sleep((DWORD)ms); }
void os_localtime(time_t t, struct tm* out)
{
    if (localtime_s(out, &t) != 0) {  // before 1970
        time_t zero = 0;
        localtime_s(out, &zero);
    }
}

bool os_prompt(const char* prompt, bool echo, std::string* out)
{
    out->clear();
    Handle in(CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                          OPEN_EXISTING, 0, nullptr));
    Handle con(CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, 0, nullptr));
    DWORD mode, n;
    if (!in.ok() || !con.ok() || !GetConsoleMode(in.h, &mode)) return false;
    std::wstring w = os_wide(prompt);
    WriteConsoleW(con.h, w.data(), (DWORD)w.size(), &n, nullptr);
    DWORD want = ENABLE_PROCESSED_INPUT | ENABLE_LINE_INPUT | (echo ? ENABLE_ECHO_INPUT : 0);
    SetConsoleMode(in.h, want);
    wchar_t buf[1024];
    std::wstring line;
    bool ok = false;
    while (ReadConsoleW(in.h, buf, 1024, &n, nullptr) && n > 0) {
        ok = true;
        line.append(buf, n);
        if (line.back() == L'\n') break;
    }
    SetConsoleMode(in.h, mode);
    if (!echo) WriteConsoleW(con.h, L"\r\n", 2, &n, nullptr);
    while (!line.empty() && (line.back() == L'\n' || line.back() == L'\r')) line.pop_back();
    *out = os_utf8(line);
    SecureZeroMemory(buf, sizeof buf);
    return ok;
}
