// Operating system layer: everything bup needs from the OS besides sockets.
//
// Implemented in os_win.cpp for Windows, and in os_posix.cpp plus os_linux.cpp
// or os_mac.cpp for the others. All strings
// are UTF-8. Paths are absolute and use '/' on every platform; on Windows
// they look like "C:/Users/john" or "//server/share/dir", and are translated
// to "\\?\C:\Users\john" for the Win32 API, so long paths work.
//
// Functions returning bool or a file descriptor set errno on failure; see
// os_error_str(). Paths are never followed through a final symlink unless a
// function says so.
#pragma once

#include <stdint.h>
#include <stdio.h>
#include <time.h>

#include <string>
#include <vector>

#ifdef _WIN32
#define BUP_PRINTF(fmt_arg, first_arg)
#else
#define BUP_PRINTF(fmt_arg, first_arg) __attribute__((format(printf, fmt_arg, first_arg)))
#endif

// ---- file metadata -----------------------------------------------------------

enum FileKind : uint8_t {
    FK_FILE,
    FK_DIR,
    FK_SYMLINK,
    FK_MOUNT,  // Windows junction or volume mount point (others: see os_mount_points)
    FK_OTHER,  // device, FIFO, socket, ...
};

struct FileInfo {
    FileKind kind = FK_OTHER;
    bool link_to_dir = false;  // FK_SYMLINK: a Windows directory symlink
    bool cloud_only = false;   // reading would download the content (OneDrive, iCloud Drive etc.); not on Linux
    bool hidden = false;       // has the hidden attribute (Windows only)
    uint64_t size = 0;
    int64_t mtime_ns = 0;
    int64_t btime_ns = 0;  // creation time, 0 if unknown
    int64_t ctime_ns = 0;  // last content or metadata change
    uint32_t nlink = 1;
    int mode = 0;  // permission bits; on Windows only the read-only flag is reflected
};

bool os_stat(const std::string& path, bool follow, FileInfo* out);
bool os_fstat(int fd, FileInfo* out);
bool os_exists(const std::string& path);  // anything, including a dangling symlink
bool os_is_dir(const std::string& path);  // follows symlinks

// True if the file has unallocated holes.
bool os_is_sparse(const std::string& path, uint64_t size);

// ---- file I/O ------------------------------------------------------------------

int os_open_read(const std::string& path, bool follow);
// Creates a file (must_be_new) or truncates it. A mode without group/other
// bits makes the file accessible to the owner (and Windows administrators) only.
int os_open_write(const std::string& path, bool must_be_new, int mode);
// Creates a new file with a unique name in `dir`. On POSIX, `mode` 0444
// creates it read-only for every later open while the returned descriptor
// can still write. Windows ignores `mode`: see OS_TEMP_HONORS_MODE.
int os_open_temp(const std::string& dir, const std::string& prefix, std::string* path, int mode = 0600);
#ifdef _WIN32
static const bool OS_TEMP_HONORS_MODE = false;
#else
static const bool OS_TEMP_HONORS_MODE = true;
#endif
int64_t os_read(int fd, void* buf, size_t n);  // -1 on error
bool os_write_all(int fd, const void* data, size_t n);
bool os_fsync(int fd);
void os_close(int fd);
// Makes the content of `files` durable, all of them on the file system that
// holds `root`, like an fsync of each but cheaper for many files: Linux
// syncs the file system once, macOS flushes the drive's cache once, Windows
// flushes the files in parallel.
// Files must not be open elsewhere for writing.
bool os_sync_files(const std::string& root, const std::vector<std::string>& files);
FILE* os_fopen(const std::string& path, const char* mode);  // binary mode
bool os_fsync_file(FILE* f);

// ---- directory entries -----------------------------------------------------------

// Lists names except "." and ".."; `unusable` receives names that are not
// valid Unicode (Windows only).
bool os_list_dir(const std::string& path, std::vector<std::string>* names,
                 std::vector<std::string>* unusable = nullptr);
bool os_mkdir(const std::string& path, int mode);
bool os_rmdir(const std::string& path);
bool os_unlink(const std::string& path);  // read-only files too
bool os_rename(const std::string& from, const std::string& to);            // replaces `to`
bool os_rename_noreplace(const std::string& from, const std::string& to);  // fails if `to` exists
bool os_hardlink(const std::string& existing, const std::string& path);
// Creates `path` sharing data blocks with `existing`; false if unsupported.
bool os_reflink(const std::string& existing, const std::string& path);
bool os_symlink(const std::string& target, const std::string& path, bool target_is_dir);
bool os_readlink(const std::string& path, std::string* target);
bool os_realpath(const std::string& path, std::string* out);
// btime_ns = 0 leaves the creation time alone (Linux cannot set it at all).
bool os_set_times(const std::string& path, int64_t mtime_ns, int64_t btime_ns);
bool os_set_readonly(const std::string& path);
void os_set_hidden(const std::string& path);  // Windows only

// ---- file systems ----------------------------------------------------------------

// Takes an exclusive lock on `path` (created if needed), released by
// os_close() or process exit. Returns -1 with *busy set if another process
// holds it.
int os_lock_file(const std::string& path, bool* busy);
// Turns on transparent compression for new files below `dir`. Returns the
// file system's name, or nullptr if it does not support that.
const char* os_enable_compression(const std::string& dir);
std::vector<std::string> os_mount_points();
bool os_is_ntfs(const std::string& path);  // Windows only; false elsewhere

// ---- names -----------------------------------------------------------------------

// Folds case where file names are case-insensitive (Windows, macOS; there also
// Unicode normalization). Returns the string unchanged on Linux.
std::string os_fold_case(const std::string& s);
// Orders names the way the file system identifies them (<0, 0, >0).
int os_name_compare(const std::string& a, const std::string& b);
// Spelling of an existing path on disk: true case (Windows,
// macOS), long names (Windows).
std::string os_true_path(const std::string& path);
// For display and for configuration files: "C:/a/b" -> "C:\a\b" on Windows.
std::string native_path(const std::string& path);

// ---- process and environment ---------------------------------------------------------

void os_init_process();  // call first in main()
std::vector<std::string> os_args(int argc, char** argv);  // without argv[0], UTF-8
std::string os_env(const char* name);  // "" if unset
std::string os_home_dir();
std::string os_cwd();
std::string os_self_exe();
std::string os_hostname();
int os_getpid();
long os_gettid();
void os_sleep_ms(int ms);
void os_localtime(time_t t, struct tm* out);
std::string os_error_str();
// Asks on the terminal (not stdin). False if there is none.
bool os_prompt(const char* prompt, bool echo, std::string* out);
