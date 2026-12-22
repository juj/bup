#include "common/wire.h"

const char* action_name(uint8_t a)
{
    switch (a) {
    case ACT_UNCHANGED: return "unchanged";
    case ACT_NEED_HASH: return "need-hash";
    case ACT_NEED_UPLOAD: return "need-upload";
    case ACT_LINKED: return "linked";
    case ACT_UPDATED: return "updated";
    case ACT_DIR: return "dir";
    case ACT_REJECTED: return "rejected";
    }
    return "?";
}

const char* msg_type_name(uint8_t t)
{
    switch (t) {
    case MSG_HELLO: return "HELLO";
    case MSG_HELLO_OK: return "HELLO_OK";
    case MSG_ERROR: return "ERROR";
    case MSG_DIR_LIST: return "DIR_LIST";
    case MSG_DIR_RESULT: return "DIR_RESULT";
    case MSG_HASHES: return "HASHES";
    case MSG_HASH_RESULT: return "HASH_RESULT";
    case MSG_UPLOAD_BEGIN: return "UPLOAD_BEGIN";
    case MSG_UPLOAD_DATA: return "UPLOAD_DATA";
    case MSG_UPLOAD_END: return "UPLOAD_END";
    case MSG_UPLOAD_RESULTS: return "UPLOAD_RESULTS";
    case MSG_UPLOAD_SMALL: return "UPLOAD_SMALL";
    case MSG_BYE: return "BYE";
    case MSG_BYE_OK: return "BYE_OK";
    case MSG_SYNC: return "SYNC";
    case MSG_SYNC_OK: return "SYNC_OK";
    }
    return "UNKNOWN";
}

// ---- Writer / Reader --------------------------------------------------------

void Writer::u8(uint8_t v) { buf.push_back((char)v); }

void Writer::u32(uint32_t v)
{
    char b[4] = {(char)(v >> 24), (char)(v >> 16), (char)(v >> 8), (char)v};
    buf.append(b, 4);
}

void Writer::u64(uint64_t v)
{
    u32((uint32_t)(v >> 32));
    u32((uint32_t)v);
}

void Writer::str(const std::string& s)
{
    u32((uint32_t)s.size());
    buf.append(s);
}

void Writer::raw(const void* p, size_t n) { buf.append((const char*)p, n); }

uint8_t Reader::u8()
{
    if (!ok || pos + 1 > n) return ok = false, 0;
    return p[pos++];
}

uint32_t Reader::u32()
{
    if (!ok || pos + 4 > n) return ok = false, 0;
    uint32_t v = ((uint32_t)p[pos] << 24) | ((uint32_t)p[pos + 1] << 16) | ((uint32_t)p[pos + 2] << 8) | p[pos + 3];
    pos += 4;
    return v;
}

uint64_t Reader::u64()
{
    uint64_t hi = u32();
    uint64_t lo = u32();
    return (hi << 32) | lo;
}

std::string Reader::str(size_t max_len)
{
    uint32_t len = u32();
    if (!ok || len > max_len || pos + len > n) {
        ok = false;
        return std::string();
    }
    std::string s((const char*)p + pos, len);
    pos += len;
    return s;
}

Sha256 Reader::sha()
{
    Sha256 s;
    memset(s.b, 0, 32);
    if (!ok || pos + 32 > n) {
        ok = false;
        return s;
    }
    memcpy(s.b, p + pos, 32);
    pos += 32;
    return s;
}

// Upper bound for list counts, so a hostile count cannot trigger huge allocations.
static bool sane_count(Reader& r, uint32_t count, size_t min_item_bytes)
{
    if (!r.ok) return false;
    if ((uint64_t)count * min_item_bytes > r.n - r.pos) return r.ok = false;
    return true;
}

// ---- messages -------------------------------------------------------------

std::string encode(const HelloMsg& m)
{
    Writer w;
    w.u32(m.magic);
    w.u32(m.protocol);
    w.u8(m.case_sensitive);
    w.str(m.username);
    w.str(m.password);
    w.str(m.software_version);
    return w.buf;
}

bool decode(const std::string& s, HelloMsg* m)
{
    Reader r(s);
    m->magic = r.u32();
    m->protocol = r.u32();
    // Fields after the version may change between protocol versions; let the
    // caller report a version mismatch instead of a decode failure.
    if (r.ok && (m->magic != BUP_MAGIC || m->protocol != BUP_PROTOCOL_VERSION)) return true;
    m->case_sensitive = r.u8() != 0;
    m->username = r.str(256);
    m->password = r.str(4096);
    m->software_version = r.str(256);
    return r.ok && r.at_end();
}

std::string encode(const HelloOkMsg& m)
{
    Writer w;
    w.u32(m.protocol);
    w.str(m.silo_name);
    w.str(m.software_version);
    return w.buf;
}

bool decode(const std::string& s, HelloOkMsg* m)
{
    Reader r(s);
    m->protocol = r.u32();
    if (r.ok && m->protocol != BUP_PROTOCOL_VERSION) return true;
    m->silo_name = r.str(256);
    m->software_version = r.str(256);
    return r.ok && r.at_end();
}

std::string encode(const ErrorMsg& m)
{
    Writer w;
    w.u32(m.code);
    w.str(m.message);
    return w.buf;
}

bool decode(const std::string& s, ErrorMsg* m)
{
    Reader r(s);
    m->code = r.u32();
    m->message = r.str(65536);
    return r.ok;
}

std::string encode(const DirListMsg& m)
{
    Writer w;
    w.u32(m.req_id);
    w.str(m.dir);
    w.i64(m.dir_mtime_ns);
    w.u32((uint32_t)m.entries.size());
    for (const WireEntry& e : m.entries) {
        w.u8(e.type);
        w.str(e.name);
        w.u64(e.size);
        w.i64(e.mtime_ns);
        w.i64(e.btime_ns);
        w.str(e.target);
    }
    return w.buf;
}

bool decode(const std::string& s, DirListMsg* m)
{
    Reader r(s);
    m->req_id = r.u32();
    m->dir = r.str(65536);
    m->dir_mtime_ns = r.i64();
    uint32_t count = r.u32();
    if (!sane_count(r, count, 33)) return false;
    m->entries.resize(count);
    for (WireEntry& e : m->entries) {
        e.type = r.u8();
        e.name = r.str(4096);
        e.size = r.u64();
        e.mtime_ns = r.i64();
        e.btime_ns = r.i64();
        e.target = r.str(65536);
    }
    return r.ok && r.at_end();
}

std::string encode(const DirResultMsg& m)
{
    Writer w;
    w.u32(m.req_id);
    w.u32(m.archived);
    w.u32((uint32_t)m.actions.size());
    for (uint8_t a : m.actions) w.u8(a);
    return w.buf;
}

bool decode(const std::string& s, DirResultMsg* m)
{
    Reader r(s);
    m->req_id = r.u32();
    m->archived = r.u32();
    uint32_t count = r.u32();
    if (!sane_count(r, count, 1)) return false;
    m->actions.resize(count);
    for (uint8_t& a : m->actions) a = r.u8();
    return r.ok && r.at_end();
}

std::string encode(const HashesMsg& m)
{
    Writer w;
    w.u32(m.req_id);
    w.str(m.dir);
    w.u32((uint32_t)m.items.size());
    for (const HashItem& h : m.items) {
        w.str(h.name);
        w.u64(h.size);
        w.i64(h.mtime_ns);
        w.i64(h.btime_ns);
        w.sha(h.sha);
    }
    return w.buf;
}

bool decode(const std::string& s, HashesMsg* m)
{
    Reader r(s);
    m->req_id = r.u32();
    m->dir = r.str(65536);
    uint32_t count = r.u32();
    if (!sane_count(r, count, 60)) return false;
    m->items.resize(count);
    for (HashItem& h : m->items) {
        h.name = r.str(4096);
        h.size = r.u64();
        h.mtime_ns = r.i64();
        h.btime_ns = r.i64();
        h.sha = r.sha();
    }
    return r.ok && r.at_end();
}

std::string encode(const HashResultMsg& m)
{
    Writer w;
    w.u32(m.req_id);
    w.u32((uint32_t)m.actions.size());
    for (uint8_t a : m.actions) w.u8(a);
    return w.buf;
}

bool decode(const std::string& s, HashResultMsg* m)
{
    Reader r(s);
    m->req_id = r.u32();
    uint32_t count = r.u32();
    if (!sane_count(r, count, 1)) return false;
    m->actions.resize(count);
    for (uint8_t& a : m->actions) a = r.u8();
    return r.ok && r.at_end();
}

std::string encode(const UploadBeginMsg& m)
{
    Writer w;
    w.u32(m.upload_id);
    w.str(m.dir);
    w.str(m.name);
    w.u64(m.size);
    w.i64(m.mtime_ns);
    w.i64(m.btime_ns);
    return w.buf;
}

bool decode(const std::string& s, UploadBeginMsg* m)
{
    Reader r(s);
    m->upload_id = r.u32();
    m->dir = r.str(65536);
    m->name = r.str(4096);
    m->size = r.u64();
    m->mtime_ns = r.i64();
    m->btime_ns = r.i64();
    return r.ok && r.at_end();
}

std::string encode(const UploadEndMsg& m)
{
    Writer w;
    w.u32(m.upload_id);
    w.u64(m.size);
    w.sha(m.sha);
    w.i64(m.mtime_ns);
    w.u8(m.aborted);
    return w.buf;
}

bool decode(const std::string& s, UploadEndMsg* m)
{
    Reader r(s);
    m->upload_id = r.u32();
    m->size = r.u64();
    m->sha = r.sha();
    m->mtime_ns = r.i64();
    m->aborted = r.u8();
    return r.ok && r.at_end();
}

std::string encode(const UploadResultsMsg& m)
{
    Writer w;
    w.u32((uint32_t)m.results.size());
    for (const UploadResult& u : m.results) {
        w.u32(u.upload_id);
        w.u8(u.ok);
        w.u8(u.action);
        w.str(u.message);
    }
    return w.buf;
}

bool decode(const std::string& s, UploadResultsMsg* m)
{
    Reader r(s);
    uint32_t n = r.u32();
    m->results.clear();
    // Each result takes at least 10 bytes: reject absurd counts up front.
    if (!r.ok || n > s.size() / 10) return false;
    m->results.resize(n);
    for (UploadResult& u : m->results) {
        u.upload_id = r.u32();
        u.ok = r.u8();
        u.action = r.u8();
        u.message = r.str(65536);
        if (!r.ok) return false;
    }
    return r.ok && r.at_end();
}

std::string encode(const UploadSmallMsg& m)
{
    Writer w;
    size_t total = m.dir.size() + 8;
    for (const SmallFile& f : m.files) total += f.name.size() + f.data.size() + 32;
    w.buf.reserve(total);
    w.str(m.dir);
    w.u32((uint32_t)m.files.size());
    for (const SmallFile& f : m.files) {
        w.u32(f.upload_id);
        w.str(f.name);
        w.i64(f.mtime_ns);
        w.i64(f.btime_ns);
        w.str(f.data);
    }
    return w.buf;
}

bool decode(const std::string& s, UploadSmallMsg* m)
{
    Reader r(s);
    m->dir = r.str(65536);
    uint32_t n = r.u32();
    m->files.clear();
    // Each file takes at least 28 bytes: reject absurd counts up front.
    if (!r.ok || n > s.size() / 28) return false;
    m->files.resize(n);
    for (SmallFile& f : m->files) {
        f.upload_id = r.u32();
        f.name = r.str(65536);
        f.mtime_ns = r.i64();
        f.btime_ns = r.i64();
        f.data = r.str(BUP_SMALL_FILE_MAX - 1);
        if (!r.ok) return false;
    }
    return r.ok && r.at_end();
}

std::string encode_upload_data(uint32_t upload_id, const void* data, size_t len)
{
    Writer w;
    w.buf.reserve(4 + len);
    w.u32(upload_id);
    w.raw(data, len);
    return w.buf;
}

bool decode_upload_data(const std::string& s, uint32_t* upload_id, size_t* data_off, size_t* data_len)
{
    Reader r(s);
    *upload_id = r.u32();
    if (!r.ok) return false;
    *data_off = 4;
    *data_len = s.size() - 4;
    return true;
}
