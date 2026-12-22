// bup wire protocol: message types, binary encoding and message structs.
//
// Every message travels inside the TLS stream as a frame:
//     u32 payload_length (big endian) | u8 message_type | payload
// Integers are big endian; strings are u32 length + raw bytes.
//
// Session flow (client -> silo unless noted):
//   HELLO            -> HELLO_OK | ERROR      (protocol version + case sensitivity + login)
//   DIR_LIST*        -> DIR_RESULT            (batched directory listing)
//   HASHES*          -> HASH_RESULT           (SHA-256 of files the silo asked about)
//   UPLOAD_BEGIN, UPLOAD_DATA*, UPLOAD_END     (one file of BUP_SMALL_FILE_MAX or more)
//   UPLOAD_SMALL                               (several small files of one directory)
//                    <- UPLOAD_RESULTS        (silo -> client, batched; see below)
//   BYE              -> BYE_OK
// The client pipelines requests: several DIR_LISTs, HASHES and uploads are
// in flight at once, and answers carry the request or upload id. The silo
// answers DIR_LIST and HASHES right away. It confirms uploads in batches,
// once their content is safely on its disk (group commit), so a client
// keeps many uploads unconfirmed at a time.
//
// Files smaller than BUP_SMALL_FILE_MAX are never asked for by hash: the
// silo answers NEED_UPLOAD, the client sends the content in UPLOAD_SMALL, and
// the silo deduplicates it when storing it. Sending a few KB is cheaper than
// a round trip and a second read of the file.
#pragma once

#include "common/sha256.h"

#include <stdint.h>

#include <string>
#include <vector>

static const uint32_t BUP_MAGIC = 0x42555031;  // "BUP1"
// Bump whenever the wire format changes. Client and silo must match exactly.
static const uint32_t BUP_PROTOCOL_VERSION = 4;
static const uint16_t BUP_DEFAULT_PORT = 47474;
static const uint32_t BUP_MAX_FRAME = 64u << 20;
static const uint32_t BUP_UPLOAD_CHUNK = 256u << 10;
static const uint32_t BUP_SMALL_FILE_MAX = 64u << 10;  // smaller files travel in UPLOAD_SMALL

// Can "Foo" and "foo" be two different files on this client? If so, only a
// silo on a case sensitive filesystem can hold its backups; the silo checks
// that at login. Clients on Windows and macOS can use any silo.
#if defined(_WIN32) || defined(__APPLE__)
static const bool BUP_CLIENT_CASE_SENSITIVE = false;
#else
static const bool BUP_CLIENT_CASE_SENSITIVE = true;
#endif

enum MsgType : uint8_t {
    MSG_HELLO = 1,
    MSG_HELLO_OK = 2,
    MSG_ERROR = 3,
    MSG_DIR_LIST = 10,
    MSG_DIR_RESULT = 11,
    MSG_HASHES = 12,
    MSG_HASH_RESULT = 13,
    MSG_UPLOAD_BEGIN = 20,
    MSG_UPLOAD_DATA = 21,
    MSG_UPLOAD_END = 22,
    MSG_UPLOAD_RESULTS = 23,
    MSG_UPLOAD_SMALL = 24,
    MSG_BYE = 30,  // like SYNC, then ends the session
    MSG_BYE_OK = 31,
    // Completes the backup of one tree: SYNC_OK means that everything sent so
    // far is safely on the silo's disk. The session stays open for more.
    MSG_SYNC = 32,
    MSG_SYNC_OK = 33,
};

enum ErrorCode : uint32_t {
    ERR_PROTOCOL = 1,
    ERR_VERSION = 2,
    ERR_AUTH = 3,
    ERR_CASE_SENSITIVITY = 4,
    ERR_INTERNAL = 5,
    ERR_BAD_REQUEST = 6,
};

enum EntryType : uint8_t { ENT_FILE = 1, ENT_DIR = 2, ENT_SYMLINK = 3 };

// Per-entry verdicts sent by the silo.
enum Action : uint8_t {
    ACT_UNCHANGED = 0,    // silo copy is current; nothing to do
    ACT_NEED_HASH = 1,    // send the SHA-256 (a file of that size exists somewhere)
    ACT_NEED_UPLOAD = 2,  // send the content
    ACT_LINKED = 3,       // deduplicated: content already in the silo, linked in place
    ACT_UPDATED = 4,      // metadata updated / symlink (re)created; no content transfer
    ACT_DIR = 5,          // directory acknowledged
    ACT_REJECTED = 6,     // invalid name or silo-side error; entry skipped
};

const char* action_name(uint8_t a);
const char* msg_type_name(uint8_t t);

// ---- encoder / decoder ------------------------------------------------------

struct Writer {
    std::string buf;
    void u8(uint8_t v);
    void u32(uint32_t v);
    void u64(uint64_t v);
    void i64(int64_t v) { u64((uint64_t)v); }
    void str(const std::string& s);
    void raw(const void* p, size_t n);
    void sha(const Sha256& s) { raw(s.b, 32); }
};

// Reading past the end (or a malformed length) sets ok = false and yields
// zero values; callers check ok once after decoding a message.
struct Reader {
    const uint8_t* p;
    size_t n;
    size_t pos = 0;
    bool ok = true;
    Reader(const std::string& s) : p((const uint8_t*)s.data()), n(s.size()) {}
    uint8_t u8();
    uint32_t u32();
    uint64_t u64();
    int64_t i64() { return (int64_t)u64(); }
    std::string str(size_t max_len = BUP_MAX_FRAME);
    Sha256 sha();
    bool at_end() const { return pos == n; }
};

// ---- messages -------------------------------------------------------------

struct HelloMsg {
    uint32_t magic = BUP_MAGIC;
    uint32_t protocol = BUP_PROTOCOL_VERSION;
    bool case_sensitive = BUP_CLIENT_CASE_SENSITIVE;
    std::string username;
    std::string password;
    std::string software_version;
};

struct HelloOkMsg {
    uint32_t protocol = BUP_PROTOCOL_VERSION;
    std::string silo_name;
    std::string software_version;
};

struct ErrorMsg {
    uint32_t code = 0;
    std::string message;
};

struct WireEntry {
    uint8_t type = ENT_FILE;
    std::string name;
    uint64_t size = 0;     // symlinks: 1 for a Windows directory symlink, else 0
    int64_t mtime_ns = 0;
    int64_t btime_ns = 0;  // creation time, 0 if unknown
    std::string target;    // symlink target
};

struct DirListMsg {
    uint32_t req_id = 0;
    std::string dir;  // absolute client path, e.g. "/home/john/projects" or "/C/Users/john" (see wire_path())
    int64_t dir_mtime_ns = 0;
    std::vector<WireEntry> entries;
};

struct DirResultMsg {
    uint32_t req_id = 0;
    std::vector<uint8_t> actions;  // one per entry, same order as the DIR_LIST
    uint32_t archived = 0;         // silo entries moved to history (deleted on client)
};

struct HashItem {
    std::string name;
    uint64_t size = 0;
    int64_t mtime_ns = 0;
    int64_t btime_ns = 0;
    Sha256 sha;
};

struct HashesMsg {
    uint32_t req_id = 0;
    std::string dir;
    std::vector<HashItem> items;
};

struct HashResultMsg {
    uint32_t req_id = 0;
    std::vector<uint8_t> actions;  // per item
};

struct UploadBeginMsg {
    uint32_t upload_id = 0;
    std::string dir;
    std::string name;
    uint64_t size = 0;
    int64_t mtime_ns = 0;
    int64_t btime_ns = 0;
};

struct UploadEndMsg {
    uint32_t upload_id = 0;
    uint64_t size = 0;  // bytes actually sent
    Sha256 sha;
    int64_t mtime_ns = 0;  // file mtime as observed when reading started
    uint8_t aborted = 0;   // client could not read the file; discard
};

struct UploadResult {
    uint32_t upload_id = 0;
    uint8_t ok = 0;
    // ACT_NEED_UPLOAD: content stored; ACT_LINKED: identical content was
    // already on the silo; ACT_UPDATED: same content as the current version,
    // only its timestamps changed.
    uint8_t action = ACT_UNCHANGED;
    std::string message;  // why it failed
};

// Confirms uploads once they are stored durably, in any order.
struct UploadResultsMsg {
    std::vector<UploadResult> results;
};

struct SmallFile {
    uint32_t upload_id = 0;
    std::string name;
    int64_t mtime_ns = 0;  // as observed when the client read the file
    int64_t btime_ns = 0;
    std::string data;  // the whole content, shorter than BUP_SMALL_FILE_MAX
};

struct UploadSmallMsg {
    std::string dir;
    std::vector<SmallFile> files;
};

std::string encode(const HelloMsg& m);
std::string encode(const HelloOkMsg& m);
std::string encode(const ErrorMsg& m);
std::string encode(const DirListMsg& m);
std::string encode(const DirResultMsg& m);
std::string encode(const HashesMsg& m);
std::string encode(const HashResultMsg& m);
std::string encode(const UploadBeginMsg& m);
std::string encode(const UploadEndMsg& m);
std::string encode(const UploadResultsMsg& m);
std::string encode(const UploadSmallMsg& m);
std::string encode_upload_data(uint32_t upload_id, const void* data, size_t len);

bool decode(const std::string& s, HelloMsg* m);
bool decode(const std::string& s, HelloOkMsg* m);
bool decode(const std::string& s, ErrorMsg* m);
bool decode(const std::string& s, DirListMsg* m);
bool decode(const std::string& s, DirResultMsg* m);
bool decode(const std::string& s, HashesMsg* m);
bool decode(const std::string& s, HashResultMsg* m);
bool decode(const std::string& s, UploadBeginMsg* m);
bool decode(const std::string& s, UploadEndMsg* m);
bool decode(const std::string& s, UploadResultsMsg* m);
bool decode(const std::string& s, UploadSmallMsg* m);
// UPLOAD_DATA: returns the payload as a view into `s` (offset/length).
bool decode_upload_data(const std::string& s, uint32_t* upload_id, size_t* data_off, size_t* data_len);
