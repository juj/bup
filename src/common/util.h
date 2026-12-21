// Small helpers shared between the bup client and bup_silo server.
#pragma once

#include <stdint.h>
#include <time.h>

#include <string>
#include <vector>

// ---- paths ----------------------------------------------------------------

// "$HOME/.bup" (falls back to the passwd entry when HOME is unset).
std::string bup_home_dir();
std::string home_dir();

// mkdir -p. Returns true if the directory exists afterwards.
bool make_dirs(const std::string& path, int mode = 0755);

// Lexically normalizes an absolute path ("/a/./b/../c/" -> "/a/c").
// Relative paths are resolved against the current working directory.
std::string normalize_path(const std::string& path);

std::string path_join(const std::string& a, const std::string& b);
std::string path_dirname(const std::string& path);
std::string path_basename(const std::string& path);

// True if `path` equals `root` or lies below it (both normalized absolute).
bool path_is_within(const std::string& path, const std::string& root);

// Splits on '/', dropping empty components.
std::vector<std::string> split_path(const std::string& path);

// Relative path from directory `from_dir` to `to` (both absolute, normalized).
std::string relative_path(const std::string& from_dir, const std::string& to);

// ---- silo file naming -----------------------------------------------------

// "YYYY-MM-DD-HHMMSS" in local time.
std::string version_timestamp(time_t t);

// foo.txt -> foo.$<ts>.txt (or foo.$<ts>-<counter>.txt when counter > 0).
// Names without an extension (or dotfiles such as ".bashrc") get the suffix
// appended: .bashrc -> .bashrc.$<ts>
std::string versioned_file_name(const std::string& name, const std::string& ts, int counter);

// somedir -> somedir.$<ts> (or somedir.$<ts>-<counter>).
std::string versioned_dir_name(const std::string& name, const std::string& ts, int counter);

// Makes a client-supplied path component safe for the silo filesystem:
// characters the filesystem cannot store ('/', NUL) are replaced with '_'.
// Returns "" for components that can never be valid ("", ".", "..").
std::string escape_component(const std::string& name);

// Account / machine names: [A-Za-z0-9_.-], 1..64 chars, not starting with '.'.
bool valid_account_name(const std::string& name);

// ---- encoding -------------------------------------------------------------

std::string hex_encode(const uint8_t* data, size_t len);
std::string hex_encode(const std::string& bytes);
bool hex_decode(const std::string& hex, std::string* out);

// Percent-encodes '%', control characters, space and DEL (for line-based files).
std::string percent_encode(const std::string& s);
std::string percent_decode(const std::string& s);

std::string human_bytes(uint64_t n);
std::string format_local_time(int64_t unix_seconds);  // "YYYY-MM-DD HH:MM:SS"

// ---- time -----------------------------------------------------------------

int64_t now_ns();
int64_t now_seconds();
double monotonic_seconds();

// ---- files ----------------------------------------------------------------

bool read_whole_file(const std::string& path, std::string* out);
// Writes via a temp file + rename so readers never see a partial file.
bool write_file_atomic(const std::string& path, const std::string& data, int mode = 0644);

std::string local_hostname();

// strerror(errno) convenience.
std::string errno_str();

// Reads a password: from stdin (one line) when from_stdin is set, otherwise
// interactively from the terminal with echo disabled.
bool read_password(const char* prompt, bool from_stdin, std::string* out);
