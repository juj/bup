// Unit tests for bup. Plain C++ with a tiny assertion framework, no external
// dependencies. Run: ./bup_unit_tests  (or `ctest`).
#include "client/rules.h"
#include "common/sha256.h"
#include "common/util.h"
#include "common/wire.h"
#include "silo/silo_config.h"
#include "silo/store.h"
#include "ui/schedule.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        g_checks++;                                                                                                    \
        if (!(cond)) {                                                                                                 \
            g_failures++;                                                                                              \
            fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                         \
        }                                                                                                              \
    } while (0)

#define CHECK_EQ(a, b)                                                                                                 \
    do {                                                                                                               \
        g_checks++;                                                                                                    \
        auto _a = (a);                                                                                                 \
        auto _b = (b);                                                                                                 \
        if (!(_a == _b)) {                                                                                             \
            g_failures++;                                                                                              \
            fprintf(stderr, "  FAIL %s:%d: %s == %s\n", __FILE__, __LINE__, #a, #b);                                  \
        }                                                                                                              \
    } while (0)

#define CHECK_STR(a, b)                                                                                                \
    do {                                                                                                               \
        g_checks++;                                                                                                    \
        std::string _a = (a), _b = (b);                                                                                \
        if (_a != _b) {                                                                                                \
            g_failures++;                                                                                              \
            fprintf(stderr, "  FAIL %s:%d: %s\n    got:      \"%s\"\n    expected: \"%s\"\n", __FILE__, __LINE__,  \
                    #a, _a.c_str(), _b.c_str());                                                                       \
        }                                                                                                              \
    } while (0)

struct TestCase {
    const char* name;
    std::function<void()> fn;
};
static std::vector<TestCase>& registry()
{
    static std::vector<TestCase> r;
    return r;
}
struct Registrar {
    Registrar(const char* n, std::function<void()> f) { registry().push_back({n, f}); }
};
#define TEST(name)                                                                                                     \
    static void test_##name();                                                                                         \
    static Registrar reg_##name(#name, test_##name);                                                                   \
    static void test_##name()

// ---- temp dir helper ----------------------------------------------------------

static void remove_tree(const std::string& dir)
{
    std::vector<std::string> names;
    os_list_dir(dir, &names);
    for (const std::string& n : names) {
        FileInfo fi;
        std::string p = dir + "/" + n;
        if (os_stat(p, false, &fi) && fi.kind == FK_DIR) remove_tree(p);
        else os_unlink(p);
    }
    if (!os_rmdir(dir)) fprintf(stderr, "cleanup of %s failed\n", dir.c_str());
}

struct TempDir {
    std::string path;
    TempDir()
    {
        static int counter = 0;
        std::string base;
        for (const char* v : {"TMPDIR", "TEMP"})
            if (base.empty()) base = os_env(v);
        path = normalize_path(base.empty() ? "/tmp" : base) + "/bup_unit_" + std::to_string(os_getpid()) + "_" +
               std::to_string(counter++);
        if (!os_mkdir(path, 0700)) {
            fprintf(stderr, "cannot create %s: %s\n", path.c_str(), errno_str().c_str());
            exit(2);
        }
    }
    ~TempDir() { remove_tree(path); }
};

static bool exists(const std::string& p) { return os_exists(p); }

static std::string slurp(const std::string& p)
{
    std::string s;
    read_whole_file(p, &s);
    return s;
}

// ---- util -------------------------------------------------------------------

TEST(versioned_names)
{
    CHECK_STR(versioned_file_name("foo.txt", "2026-12-21-120000", 0), "foo.$2026-12-21-120000.txt");
    CHECK_STR(versioned_file_name("foo.txt", "2026-12-21-120000", 2), "foo.$2026-12-21-120000-2.txt");
    CHECK_STR(versioned_file_name("archive.tar.gz", "T", 0), "archive.tar.$T.gz");
    CHECK_STR(versioned_file_name("Makefile", "T", 0), "Makefile.$T");
    CHECK_STR(versioned_file_name(".bashrc", "T", 0), ".bashrc.$T");
    CHECK_STR(versioned_file_name("weird.", "T", 0), "weird..$T");
    CHECK_STR(versioned_dir_name("somedir", "T", 0), "somedir.$T");
    CHECK_STR(versioned_dir_name("somedir", "T", 1), "somedir.$T-1");
    CHECK_EQ(version_timestamp(0).size(), (size_t)17);
}

TEST(paths)
{
#ifdef _WIN32
    std::string drive = os_cwd().substr(0, 2);  // "/a" means the current drive
#else
    std::string drive;
#endif
    CHECK_STR(normalize_path("/a/./b/../c/"), drive + "/a/c");
    CHECK_STR(normalize_path("/../.."), drive + "/");
    CHECK(path_is_within("/a/b", "/a"));
    CHECK(path_is_within("/a", "/a"));
    CHECK(!path_is_within("/ab", "/a"));
    CHECK(path_is_within("/x", "/"));
    CHECK_STR(relative_path("/a/b", "/a/c/d"), "../c/d");
    CHECK_STR(relative_path("/a", "/a/x"), "x");
    CHECK_STR(path_dirname("/a"), "/");
    CHECK_STR(path_basename("/a/b.txt"), "b.txt");
    CHECK_STR(path_below("/a/b/c", "/a"), "b/c");
    CHECK_STR(path_below("/a/b", "/"), "a/b");
    CHECK(path_chain("/a/b") == (std::vector<std::string>{"/", "/a", "/a/b"}));
    CHECK_STR(wire_path("/home/john"), "/home/john");
}

#ifdef _WIN32
TEST(windows_paths)
{
    CHECK_STR(normalize_path("c:\\Users\\.\\x\\..\\john\\"), "C:/Users/john");
    CHECK_STR(normalize_path("C:\\"), "C:/");
    CHECK_STR(normalize_path("C:/.."), "C:/");
    CHECK_STR(normalize_path("Z:"), "Z:/");
    CHECK_STR(normalize_path("\\\\?\\C:\\a"), "C:/a");
    CHECK_STR(normalize_path("\\\\srv\\share\\..\\x"), "//srv/share/x");
    CHECK_STR(native_path("C:/a/b"), "C:\\a\\b");
    CHECK_STR(path_dirname("C:/a"), "C:/");
    CHECK_STR(path_dirname("C:/"), "C:/");
    CHECK_STR(path_dirname("//srv/share/x"), "//srv/share");
    CHECK_STR(path_dirname("//srv/share"), "//srv/share");
    CHECK_STR(path_join("C:/", "a"), "C:/a");
    CHECK(is_root_path("C:/") && is_root_path("//srv/share") && !is_root_path("C:/a"));
    CHECK(path_is_within("C:/a/b", "C:/") && path_is_within("c:/USERS/x", "C:/Users") && path_is_within("C:/a", "/"));
    CHECK(!path_is_within("C:/ab", "C:/a") && !path_is_within("D:/a", "C:/"));
    CHECK(path_equal("C:/\xC3\x84.txt", "c:/\xC3\xA4.TXT"));
    CHECK_STR(path_below("C:/a/b", "C:/"), "a/b");
    CHECK_STR(wire_path("C:/Users/john"), "/C/Users/john");
    CHECK_STR(wire_path("C:/"), "/C");
    CHECK_STR(wire_path("//srv/share/x"), "/UNC/srv/share/x");
    CHECK(path_chain("C:/a/b") == (std::vector<std::string>{"C:/", "C:/a", "C:/a/b"}));
}

TEST(windows_name_escaping)
{
    CHECK_STR(escape_component("a:b\\c<d>?*|\"\t"), "a_b_c_d______");
    CHECK_STR(escape_component("name."), "name_");
    CHECK_STR(escape_component("name "), "name_");
    CHECK_STR(escape_component("..."), ".._");
    CHECK_STR(escape_component("NUL"), "_NUL");
    CHECK_STR(escape_component("com1.txt"), "_com1.txt");
    CHECK_STR(escape_component("console.txt"), "console.txt");
    CHECK(!valid_account_name("nul") && !valid_account_name("john."));
    std::string euro200;
    for (int i = 0; i < 200; i++) euro200 += "\xE2\x82\xAC";
    CHECK_STR(escape_component(euro200), euro200);  // 200 UTF-16 units, 600 bytes
    CHECK_STR(escape_component(euro200 + euro200), "");
    CHECK_STR(fit_component(euro200 + std::string(100, 'x')),
              euro200.substr(0, 155 * 3) + std::string(100, 'x'));
}

TEST(windows_rules_ignore_case)
{
    RuleChain chain;
    RuleLevel g;
    g.base = "/";
    g.ignore = {"*.PDB", "c:/tmp/x"};
    chain.levels.push_back(g);
    RuleLevel root;
    root.base = "C:/Work";
    root.include = {"*"};
    root.ignore = {"Build/"};
    chain.levels.push_back(root);
    CHECK(rules_is_included(chain, "C:/Work/a/b.txt"));
    CHECK(rules_is_ignored(chain, "C:/Work/a.pdb", false));
    CHECK(rules_is_ignored(chain, "C:/work/build", true));
    CHECK(rules_is_ignored(chain, "C:/Tmp/X", false));
    CHECK(!rules_is_included(chain, "D:/Work/a.txt"));
}

TEST(store_ignores_case_on_windows)
{
    TempDir t;
    SiloStore s;
    std::string err;
    CHECK(store_open(&s, t.path, &err));
    DirListMsg m;
    m.dir = "/C/Data";
    WireEntry e;
    e.name = "Foo.txt";
    e.size = 0;
    e.mtime_ns = 5;
    m.entries.push_back(e);
    e.name = "FOO.TXT";  // possible in a case-sensitive (WSL) folder
    m.entries.push_back(e);
    DirResultMsg r;
    store_dir_list(&s, "PC/C/Data", m, &r);
    CHECK(r.actions[0] == ACT_NEED_UPLOAD && r.actions[1] == ACT_REJECTED);
    int fd;
    std::string tmp = store_new_tmp(&s, &fd);
    os_close(fd);
    uint8_t a;
    CHECK(store_commit_upload(&s, "PC/C/Data", "Foo.txt", tmp, 0, sha256_bytes("", 0), 5, 0, &a, &err));
    // The same folder and file spelled differently are the same entry.
    m.entries.resize(1);
    m.entries[0].name = "foo.TXT";
    store_dir_list(&s, "PC/c/DATA", m, &r);
    CHECK(r.actions[0] == ACT_UNCHANGED);
    CHECK_EQ(r.archived, 0u);
    store_close(&s);
}
#endif

#ifdef __APPLE__
#define E_ACUTE "\xC3\xA9"         // one character
#define E_ACUTE_UPPER "\xC3\x89"
#define E_COMBINING "e\xCC\x81"  // "e" and an accent

TEST(mac_names)
{
    CHECK(path_equal("/Users/Caf" E_ACUTE, "/users/CAF" E_ACUTE_UPPER));
    CHECK(path_equal("/caf" E_ACUTE, "/caf" E_COMBINING));
    CHECK(!path_equal("/cafe", "/caf" E_ACUTE));
    CHECK(path_equal("/stra\xC3\x9F" "e", "/STRASSE"));  // as APFS does
    CHECK_EQ(os_name_compare("abc", "ABC"), 0);
    // An order must be the same however the names are written.
    CHECK(os_name_compare(E_ACUTE, "f") < 0 && os_name_compare(E_COMBINING, "f") < 0);
    CHECK(os_name_compare("e", E_ACUTE) < 0 && os_name_compare("e", E_COMBINING) < 0);
    CHECK(os_name_compare("bad\xFF", "bad") > 0);  // not UTF-8
    // Limited to 255 UTF-16 units, not bytes.
    std::string euro200;
    for (int i = 0; i < 200; i++) euro200 += "\xE2\x82\xAC";
    CHECK_STR(escape_component(euro200), euro200);
    CHECK_STR(escape_component(euro200 + euro200), "");
    CHECK_STR(fit_component(euro200 + std::string(100, 'x')), euro200.substr(0, 155 * 3) + std::string(100, 'x'));
    TempDir t;
    std::string dir = t.path + "/" + fit_component(euro200 + std::string(100, 'x'));
    CHECK(os_mkdir(dir, 0755));
    CHECK_STR(path_basename(user_path(dir)), path_basename(dir));
}

TEST(mac_true_path_keeps_symlinks)
{
    TempDir t;
    CHECK(make_dirs(t.path + "/Real/Sub") && os_symlink("Real", t.path + "/Link", true));
    CHECK_STR(user_path(t.path + "/real/SUB"), os_true_path(t.path) + "/Real/Sub");
    CHECK_STR(user_path(t.path + "/LINK/sub"), os_true_path(t.path) + "/Link/Sub");
    CHECK_STR(user_path(t.path + "/real/Missing/X"), os_true_path(t.path) + "/Real/Missing/X");
}

TEST(mac_file_times)
{
    TempDir t;
    std::string f = t.path + "/f";
    CHECK(write_file_atomic(f, "x", 0444));
    FileInfo fi;
    // Also a creation time after the modification time (a copied file).
    for (int64_t btime : {1100000000123456789LL, 1500000000987654321LL}) {
        CHECK(os_set_times(f, 1300000000000000007LL, btime));
        CHECK(os_stat(f, false, &fi));
        CHECK_EQ(fi.mtime_ns, 1300000000000000007LL);
        CHECK_EQ(fi.btime_ns, btime);
    }
}

TEST(store_ignores_case_on_mac)
{
    TempDir t;
    SiloStore s;
    std::string err;
    CHECK(store_open(&s, t.path, &err));
    CHECK(!s.case_sensitive);
    DirListMsg m;
    m.dir = "/Data";
    WireEntry e;
    e.name = "Caf" E_ACUTE;
    e.mtime_ns = 5;
    m.entries.push_back(e);
    e.name = "CAF" E_COMBINING;
    m.entries.push_back(e);
    DirResultMsg r;
    store_dir_list(&s, "MAC/Data", m, &r);
    CHECK(r.actions[0] == ACT_NEED_UPLOAD && r.actions[1] == ACT_REJECTED);
    int fd;
    std::string tmp = store_new_tmp(&s, &fd);
    os_close(fd);
    uint8_t a;
    CHECK(store_commit_upload(&s, "MAC/Data", m.entries[0].name, tmp, 0, sha256_bytes("", 0), 5, 0, &a, &err));
    m.entries.erase(m.entries.begin());
    store_dir_list(&s, "MAC/DATA", m, &r);
    CHECK(r.actions[0] == ACT_UNCHANGED);
    CHECK_EQ(r.archived, 0u);
    store_close(&s);
}
#endif

TEST(escaping)
{
    CHECK_STR(escape_component("a/b"), "a_b");
    CHECK_STR(escape_component(std::string("a\0b", 3)), "a_b");
    CHECK_STR(escape_component(".."), "");
    CHECK_STR(escape_component("."), "");
    CHECK_STR(escape_component("normal name.txt"), "normal name.txt");
    CHECK(valid_account_name("JOHN"));
    CHECK(valid_account_name("my-pc.lan"));
    CHECK(!valid_account_name(".bups"));
    CHECK(!valid_account_name("a/b"));
    CHECK(!valid_account_name(""));
    std::string s = "a b%c\td\n";
    CHECK_STR(percent_decode(percent_encode(s)), s);
    CHECK(percent_encode(s).find('\t') == std::string::npos);
    std::string raw;
    CHECK(hex_decode(hex_encode("\x01\xff"), &raw));
    CHECK_STR(raw, "\x01\xff");
}

TEST(sha256)
{
    CHECK_STR(sha256_bytes("abc", 3).hex(), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK_STR(sha256_bytes("", 0).hex(), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    Sha256Hasher h;
    h.update("a", 1);
    h.update("bc", 2);
    CHECK(h.finish() == sha256_bytes("abc", 3));
}

// ---- wire -------------------------------------------------------------------

TEST(wire_roundtrip)
{
    DirListMsg m;
    m.req_id = 7;
    m.dir = "/home/john/projects";
    m.dir_mtime_ns = -5;
    WireEntry e;
    e.type = ENT_SYMLINK;
    e.name = "link";
    e.size = 1ull << 40;
    e.mtime_ns = 1234567890123456789LL;
    e.btime_ns = 42;
    e.target = "../x";
    m.entries.push_back(e);
    e.type = ENT_FILE;
    e.name = std::string("bin\0ary", 7);
    e.target.clear();
    m.entries.push_back(e);
    DirListMsg d;
    CHECK(decode(encode(m), &d));
    CHECK_EQ(d.req_id, 7u);
    CHECK_STR(d.dir, m.dir);
    CHECK_EQ(d.dir_mtime_ns, -5);
    CHECK_EQ(d.entries.size(), (size_t)2);
    CHECK_EQ(d.entries[0].size, 1ull << 40);
    CHECK_EQ(d.entries[0].mtime_ns, 1234567890123456789LL);
    CHECK_STR(d.entries[0].target, "../x");
    CHECK_STR(d.entries[1].name, std::string("bin\0ary", 7));

    HashesMsg hm;
    hm.req_id = 3;
    hm.dir = "/x";
    HashItem hi;
    hi.name = "f";
    hi.size = 3;
    hi.sha = sha256_bytes("abc", 3);
    hm.items.push_back(hi);
    HashesMsg hd;
    CHECK(decode(encode(hm), &hd));
    CHECK(hd.items.size() == 1 && hd.items[0].sha == hi.sha);

    UploadEndMsg um;
    um.upload_id = 9;
    um.size = 100;
    um.sha = hi.sha;
    um.aborted = 1;
    UploadEndMsg ud;
    CHECK(decode(encode(um), &ud));
    CHECK(ud.upload_id == 9 && ud.size == 100 && ud.aborted == 1 && ud.sha == hi.sha);

    std::string data = encode_upload_data(5, "hello", 5);
    uint32_t id;
    size_t off, len;
    CHECK(decode_upload_data(data, &id, &off, &len));
    CHECK(id == 5 && data.substr(off, len) == "hello");
}

TEST(wire_small_uploads_and_results)
{
    UploadSmallMsg m;
    m.dir = "/home/john/x";
    SmallFile f;
    f.upload_id = 3;
    f.name = "a.txt";
    f.mtime_ns = -7;
    f.btime_ns = 11;
    f.data = std::string("x\0y", 3);
    m.files.push_back(f);
    f.upload_id = 4;
    f.name = "empty";
    f.data.clear();
    m.files.push_back(f);
    UploadSmallMsg d;
    CHECK(decode(encode(m), &d));
    CHECK_STR(d.dir, m.dir);
    CHECK_EQ(d.files.size(), (size_t)2);
    CHECK(d.files[0].upload_id == 3 && d.files[0].name == "a.txt" && d.files[0].mtime_ns == -7 &&
          d.files[0].btime_ns == 11 && d.files[0].data == std::string("x\0y", 3));
    CHECK(d.files[1].upload_id == 4 && d.files[1].data.empty());
    // A "small" file may not be BUP_SMALL_FILE_MAX bytes or longer.
    m.files[1].data.assign(BUP_SMALL_FILE_MAX, 'z');
    CHECK(!decode(encode(m), &d));
    // Truncated messages and absurd counts are rejected.
    m.files.pop_back();
    std::string enc = encode(m);
    CHECK(!decode(enc.substr(0, enc.size() - 1), &d));
    Writer w;
    w.str("/x");
    w.u32(0x7fffffff);
    CHECK(!decode(w.buf, &d));

    UploadResultsMsg rm;
    UploadResult r;
    r.upload_id = 1;
    r.ok = 1;
    r.action = ACT_LINKED;
    rm.results.push_back(r);
    r.upload_id = 2;
    r.ok = 0;
    r.message = "disk full";
    rm.results.push_back(r);
    UploadResultsMsg rd;
    CHECK(decode(encode(rm), &rd));
    CHECK_EQ(rd.results.size(), (size_t)2);
    CHECK(rd.results[0].upload_id == 1 && rd.results[0].ok == 1 && rd.results[0].action == ACT_LINKED);
    CHECK(rd.results[1].upload_id == 2 && rd.results[1].ok == 0 && rd.results[1].message == "disk full");
    Writer w2;
    w2.u32(1000000);
    CHECK(!decode(w2.buf, &rd));
}

TEST(wire_rejects_garbage)
{
    DirListMsg d;
    CHECK(!decode(std::string("\x00\x00", 2), &d));
    // Absurd entry count must not allocate or crash.
    Writer w;
    w.u32(1);
    w.str("/x");
    w.i64(0);
    w.u32(0xffffffffu);
    CHECK(!decode(w.buf, &d));
    // Trailing bytes are an error.
    DirListMsg m;
    m.dir = "/x";
    CHECK(!decode(encode(m) + "x", &d));
}

TEST(wire_version_mismatch_detected)
{
    HelloMsg h;
    h.protocol = BUP_PROTOCOL_VERSION + 1;
    std::string enc = encode(h);
    HelloMsg d;
    CHECK(decode(enc, &d));
    CHECK(d.protocol == BUP_PROTOCOL_VERSION + 1);
}

TEST(wire_hello_case_sensitivity)
{
    for (bool sensitive : {false, true}) {
        HelloMsg h, d;
        h.case_sensitive = sensitive;
        d.case_sensitive = !sensitive;
        CHECK(decode(encode(h), &d));
        CHECK(d.case_sensitive == sensitive);
    }
}

TEST(unreadable_files_are_not_missing_files)
{
    TempDir t;
    DirConfig dc;
    std::string err;
    CHECK(load_dir_config(t.path, &dc, &err));  // missing: empty config
    CHECK(make_dirs(t.path + "/.bup/config.json"));  // a directory cannot be read as a file
    CHECK(!load_dir_config(t.path, &dc, &err));
    CHECK(err.find("cannot read") == 0);
    CHECK(make_dirs(t.path + "/silo/.bups/index.journal"));
    SiloStore s;
    CHECK(!store_open(&s, t.path + "/silo", &err));
    store_close(&s);
}

TEST(back_up_hidden_setting)
{
    TempDir t;
    DirConfig dc;
    std::string err;
    CHECK(load_dir_config(t.path, &dc, &err));
    CHECK(!dc.back_up_hidden);
    dc.back_up_hidden = false;
    CHECK(save_dir_config(dc, &err));
    DirConfig back;
    CHECK(load_dir_config(t.path, &back, &err));
    CHECK(back.back_up_hidden && !*back.back_up_hidden);
    CHECK(write_file_atomic(t.path + "/.bup/config.json", "{\"back_up_hidden\": \"no\"}", 0644));
    CHECK(!load_dir_config(t.path, &back, &err));

    RuleChain chain;
    RuleLevel l;
    l.base = "/p";
    chain.levels.push_back(l);
    CHECK(!rules_excludes_hidden(chain, "/p/a"));
    chain.levels[0].back_up_hidden = false;
    l.base = "/p/unset";
    chain.levels.push_back(l);
    l.base = "/p/keep";
    l.back_up_hidden = true;
    chain.levels.push_back(l);
    CHECK(rules_excludes_hidden(chain, "/p/a"));
    CHECK(rules_excludes_hidden(chain, "/p/unset/a"));
    CHECK(rules_excludes_hidden(chain, "/p/keep"));  // its parent decides about the directory itself
    CHECK(!rules_excludes_hidden(chain, "/p/keep/a"));
    CHECK(!rules_excludes_hidden(chain, "/other/a"));
}

TEST(store_detects_case_sensitivity)
{
    TempDir t;
    SiloStore s;
    std::string err;
    CHECK(store_open(&s, t.path, &err));
    int fd = os_open_write(t.path + "/Probe", true, 0644);
    os_close(fd);
    CHECK(s.case_sensitive == !os_exists(t.path + "/pROBE"));
    store_close(&s);
}

// ---- rules ------------------------------------------------------------------

TEST(glob)
{
    CHECK(glob_match("*.pdb", "x.pdb"));
    CHECK(!glob_match("*.pdb", "x.pdbx"));
    CHECK(glob_match("*", ".hidden"));
    CHECK(!glob_match("*", "a/b"));
    CHECK(glob_match("**", "a/b"));
    CHECK(glob_match("docs/**/*.md", "docs/a/b/c.md"));
    CHECK(glob_match("docs/**/*.md", "docs/c.md"));
    CHECK(glob_match("file?.txt", "file1.txt"));
    CHECK(glob_match("[a-c]x", "bx"));
    CHECK(!glob_match("[!a-c]x", "bx"));
    CHECK(glob_match("\\*", "*"));
}

TEST(rules_evaluation)
{
    RuleChain chain;
    RuleLevel g;
    g.base = "/";
    g.ignore = {"*.pdb", "node_modules/"};
    chain.levels.push_back(g);
    RuleLevel root;
    root.base = "/p";
    root.include = {"*"};
    root.ignore = {"build/", "*.tmp"};
    chain.levels.push_back(root);
    CHECK(rules_is_included(chain, "/p/a.txt"));
    CHECK(rules_is_included(chain, "/p/sub/deep/.hidden"));
    CHECK(rules_is_ignored(chain, "/p/x.pdb", false));        // global ignore applies
    CHECK(rules_is_ignored(chain, "/p/build", true));          // dir-only pattern
    CHECK(!rules_is_ignored(chain, "/p/build", false));        // ... not a file named build
    CHECK(rules_is_ignored(chain, "/p/sub/node_modules", true));
    CHECK(rules_is_ignored(chain, "/p/.bup", true));
    CHECK(!rules_is_included(chain, "/other/a.txt"));

    // A nested config overrides its parents and the global list.
    RuleLevel child;
    child.base = "/p/keep";
    child.ignore = {"!*.pdb", "*.txt"};
    chain.levels.push_back(child);
    CHECK(!rules_is_ignored(chain, "/p/keep/x.pdb", false));
    CHECK(rules_is_ignored(chain, "/p/keep/a.txt", false));
    CHECK(rules_is_ignored(chain, "/p/other.pdb", false));
    CHECK(!rules_is_ignored(chain, "/p/a.txt", false));
}

TEST(rules_include_directory_and_anchored)
{
    RuleChain chain;
    RuleLevel root;
    root.base = "/p";
    root.include = {"docs", "/top.txt", "src/*.c"};
    chain.levels.push_back(root);
    CHECK(rules_is_included(chain, "/p/docs/a/b.md"));  // whole directory
    CHECK(rules_is_included(chain, "/p/top.txt"));
    CHECK(!rules_is_included(chain, "/p/sub/top.txt"));  // anchored
    CHECK(rules_is_included(chain, "/p/src/main.c"));
    CHECK(!rules_is_included(chain, "/p/src/x/main.c"));
    CHECK(!rules_is_included(chain, "/p/other.txt"));
}

// ---- silo store ---------------------------------------------------------------

static WireEntry file_entry(const std::string& name, uint64_t size, int64_t mtime)
{
    WireEntry e;
    e.type = ENT_FILE;
    e.name = name;
    e.size = size;
    e.mtime_ns = mtime;
    return e;
}

static bool upload(SiloStore* s, const std::string& reldir, const std::string& name, const std::string& content,
                   int64_t mtime, uint8_t* action = nullptr)
{
    int fd;
    std::string tmp = store_new_tmp(s, &fd);
    if (tmp.empty()) return false;
    if (!os_write_all(fd, content.data(), content.size())) return false;
    os_close(fd);
    uint8_t a;
    std::string err;
    bool ok = store_commit_upload(s, reldir, name, tmp, content.size(), sha256_bytes(content.data(), content.size()),
                                  mtime, 0, &a, &err);
    if (action) *action = a;
    return ok;
}

static int count_entries_with_prefix(const std::string& dir, const std::string& prefix)
{
    int n = 0;
    std::vector<std::string> names;
    os_list_dir(dir, &names);
    for (const std::string& name : names)
        if (name.compare(0, prefix.size(), prefix) == 0) n++;
    return n;
}

TEST(store_map_dir)
{
    std::string rel;
    CHECK(store_map_dir("JOHN", "/home/john/projects", &rel));
    CHECK_STR(rel, "JOHN/home/john/projects");
    CHECK(store_map_dir("JOHN", "/", &rel));
    CHECK_STR(rel, "JOHN");
    CHECK(!store_map_dir("JOHN", "relative/path", &rel));
    CHECK(!store_map_dir("JOHN", "/a/../../etc", &rel));
    CHECK(!store_map_dir("../x", "/a", &rel));
}

// Content of at least BUP_SMALL_FILE_MAX bytes: the silo asks for the hash of
// such files before deciding whether it needs them.
static std::string big(char c) { return std::string(BUP_SMALL_FILE_MAX + 100, c); }

TEST(store_upload_version_and_dedup)
{
    TempDir t;
    SiloStore* s = new SiloStore();
    std::string err;
    CHECK(store_open(s, t.path + "/silo", &err));
    std::string reldir = "PC/home/u/p";
    std::string dir = t.path + "/silo/" + reldir;
    const std::string hello = big('h'), world = big('w');
    const uint64_t n = hello.size();

    // New file: silo asks for upload.
    DirListMsg m;
    m.dir = "/home/u/p";
    m.entries.push_back(file_entry("foo.txt", n, 1000000000LL));
    DirResultMsg r;
    store_dir_list(s, reldir, m, &r);
    CHECK(r.actions.size() == 1 && r.actions[0] == ACT_NEED_UPLOAD);
    uint8_t a = 0;
    CHECK(upload(s, reldir, "foo.txt", hello, 1000000000LL, &a));
    CHECK(a == ACT_NEED_UPLOAD);
    CHECK(slurp(dir + "/foo.txt") == hello);
    FileInfo fi;
    CHECK(os_stat(dir + "/foo.txt", false, &fi) && (fi.mode & 0222) == 0);  // read-only
    CHECK_EQ(fi.mtime_ns, (int64_t)1000000000LL);

    // Same metadata again: unchanged.
    store_dir_list(s, reldir, m, &r);
    CHECK(r.actions[0] == ACT_UNCHANGED);

    // Modified (same size): silo asks for the hash first.
    m.entries[0].mtime_ns = 2000000000LL;
    store_dir_list(s, reldir, m, &r);
    CHECK(r.actions[0] == ACT_NEED_HASH);
    HashesMsg hm;
    hm.dir = m.dir;
    HashItem hi;
    hi.name = "foo.txt";
    hi.size = n;
    hi.mtime_ns = 2000000000LL;
    hi.sha = sha256_bytes(world.data(), n);
    hm.items.push_back(hi);
    HashResultMsg hr;
    store_hashes(s, reldir, hm, &hr);
    CHECK(hr.actions[0] == ACT_NEED_UPLOAD);
    CHECK(upload(s, reldir, "foo.txt", world, 2000000000LL));
    CHECK(slurp(dir + "/foo.txt") == world);
    // Old version kept under a versioned name, with its own timestamp.
    std::string old = dir + "/" + versioned_file_name("foo.txt", version_timestamp(1), 0);
    CHECK(slurp(old) == hello);
    CHECK(os_stat(old, false, &fi) && fi.mtime_ns == 1000000000LL);

    // Copy of existing content under a new name: deduplicated via hash.
    m.entries.push_back(file_entry("copy.txt", n, 3000000000LL));
    store_dir_list(s, reldir, m, &r);
    CHECK(r.actions[1] == ACT_NEED_HASH);
    hm.items[0].name = "copy.txt";
    hm.items[0].mtime_ns = 3000000000LL;
    hm.items[0].sha = sha256_bytes(hello.data(), n);  // content of the old version
    store_hashes(s, reldir, hm, &hr);
    CHECK(hr.actions[0] == ACT_LINKED);
    CHECK(slurp(dir + "/copy.txt") == hello);
    CHECK_EQ(store_object_count(s), (size_t)2);

    // Touch without content change: metadata update, no new version.
    m.entries[0].mtime_ns = 4000000000LL;
    store_dir_list(s, reldir, m, &r);
    CHECK(r.actions[0] == ACT_NEED_HASH);
    hm.items[0].name = "foo.txt";
    hm.items[0].mtime_ns = 4000000000LL;
    hm.items[0].sha = sha256_bytes(world.data(), n);
    store_hashes(s, reldir, hm, &hr);
    CHECK(hr.actions[0] == ACT_UPDATED);
    CHECK_EQ(count_entries_with_prefix(dir, "foo."), 2);  // foo.txt + one version

    store_close(s);
    delete s;
}

TEST(store_small_files_deduplicated_on_commit)
{
    TempDir t;
    SiloStore s;
    std::string err;
    CHECK(store_open(&s, t.path, &err));
    std::string reldir = "PC/d";
    std::string dir = t.path + "/" + reldir;
    DirListMsg m;
    m.dir = "/d";
    m.entries.push_back(file_entry("a.txt", 5, 1000000000LL));
    DirResultMsg r;
    store_dir_list(&s, reldir, m, &r);
    CHECK(r.actions[0] == ACT_NEED_UPLOAD);
    uint8_t a = 0;
    CHECK(upload(&s, reldir, "a.txt", "hello", 1000000000LL, &a));
    CHECK(a == ACT_NEED_UPLOAD);

    // Same size and known content: still no hash round trip for small files.
    m.entries.push_back(file_entry("b.txt", 5, 2000000000LL));
    store_dir_list(&s, reldir, m, &r);
    CHECK(r.actions[0] == ACT_UNCHANGED);
    CHECK(r.actions[1] == ACT_NEED_UPLOAD);
    CHECK(upload(&s, reldir, "b.txt", "hello", 2000000000LL, &a));
    CHECK(a == ACT_LINKED);  // the content is stored once
    CHECK_EQ(store_object_count(&s), (size_t)1);
    CHECK_STR(slurp(dir + "/b.txt"), "hello");
    // Hardlinked copies share the first copy's times on disk; the index has each file's own.
    NodeMeta nm;
    CHECK(store_lookup(&s, reldir + "/b.txt", &nm) && nm.mtime_ns == 2000000000LL);

    // Touched, same content: timestamps updated, no version created.
    m.entries[0].mtime_ns = 3000000000LL;
    store_dir_list(&s, reldir, m, &r);
    CHECK(r.actions[0] == ACT_NEED_UPLOAD);
    CHECK(upload(&s, reldir, "a.txt", "hello", 3000000000LL, &a));
    CHECK(a == ACT_UPDATED);
    CHECK_EQ(count_entries_with_prefix(dir, "a."), 1);
    store_close(&s);
}

static PendingCommit pending(const std::shared_ptr<CommitSink>& sink, SiloStore* s, uint32_t id, const std::string& reldir,
                             const std::string& name, const std::string& content, int64_t mtime)
{
    PendingCommit pc;
    pc.sink = sink;
    pc.upload_id = id;
    pc.reldir = reldir;
    pc.name = name;
    pc.size = content.size();
    pc.sha = sha256_bytes(content.data(), content.size());
    pc.mtime_ns = mtime;
    if (store_has_object(s, pc.sha, pc.size)) {
        pc.data = content;
    } else {
        int fd;
        pc.tmp_path = store_new_tmp(s, &fd);
        os_write_all(fd, content.data(), content.size());
        os_close(fd);
    }
    return pc;
}

TEST(store_group_commit)
{
    TempDir t;
    SiloStore s;
    std::string err;
    CHECK(store_open(&s, t.path, &err));
    std::string dir = t.path + "/PC/g";
    auto sink = std::make_shared<CommitSink>();
    // More than one batch, with duplicate content inside the same batch.
    const int N = (int)COMMIT_MAX_FILES + 50;
    for (int i = 0; i < N; i++)
        store_queue_commit(&s, pending(sink, &s, (uint32_t)i + 1, "PC/g", "f" + std::to_string(i),
                                       "content " + std::to_string(i % 600), 1000000000LL + i * 100));  // NTFS keeps 100 ns steps
    // Content already stored: queued without a temp file.
    store_queue_commit(&s, pending(sink, &s, 9999, "PC/g", "late", "content 7", 5));
    store_commit_soon(&s);
    CHECK(store_wait_commits(&s, sink.get(), 30000));
    std::map<uint32_t, UploadResult> got;
    for (const UploadResult& r : sink->done) got[r.upload_id] = r;
    CHECK_EQ(got.size(), (size_t)N + 1);
    int stored = 0, linked = 0, failed = 0;
    for (auto& kv : got) {
        if (!kv.second.ok) failed++;
        else if (kv.second.action == ACT_NEED_UPLOAD) stored++;
        else if (kv.second.action == ACT_LINKED) linked++;
    }
    CHECK_EQ(failed, 0);
    CHECK_EQ(stored, 600);
    CHECK_EQ(linked, N + 1 - 600);
    CHECK_EQ(store_object_count(&s), (size_t)600);
    CHECK_STR(slurp(dir + "/f1000"), "content 400");
    CHECK_STR(slurp(dir + "/late"), "content 7");
    FileInfo fi;
    CHECK(os_stat(dir + "/f3", false, &fi) && fi.mtime_ns == 1000000300LL && (fi.mode & 0222) == 0);
    std::vector<std::string> tmp;
    os_list_dir(t.path + "/.bups/tmp", &tmp);
    CHECK_EQ(tmp.size(), (size_t)0);

    // Uploads still queued when the store closes are stored, not lost.
    auto sink2 = std::make_shared<CommitSink>();
    store_queue_commit(&s, pending(sink2, &s, 1, "PC/g", "last", "the end", 7));
    store_close(&s);
    CHECK_STR(slurp(dir + "/last"), "the end");
    CHECK_EQ(sink2->pending, (size_t)0);
}

TEST(store_deletions_are_archived)
{
    TempDir t;
    SiloStore* s = new SiloStore();
    std::string err;
    CHECK(store_open(s, t.path, &err));
    std::string reldir = "PC/d";
    DirListMsg m;
    m.dir = "/d";
    WireEntry sub;
    sub.type = ENT_DIR;
    sub.name = "somedir";
    m.entries.push_back(sub);
    m.entries.push_back(file_entry("a.txt", 1, 5000000000LL));
    DirResultMsg r;
    store_dir_list(s, reldir, m, &r);
    CHECK(r.actions[0] == ACT_DIR);
    CHECK(upload(s, reldir, "a.txt", "a", 5000000000LL));
    DirListMsg sm;
    sm.dir = "/d/somedir";
    sm.entries.push_back(file_entry("inner.txt", 2, 1));
    store_dir_list(s, "PC/d/somedir", sm, &r);
    CHECK(upload(s, "PC/d/somedir", "inner.txt", "in", 1));

    // Client deleted both: the silo keeps them under versioned names.
    DirListMsg empty;
    empty.dir = "/d";
    store_dir_list(s, reldir, empty, &r);
    CHECK_EQ(r.archived, 2u);
    std::string dir = t.path + "/PC/d";
    CHECK(!exists(dir + "/a.txt"));
    CHECK(!exists(dir + "/somedir"));
    CHECK_EQ(count_entries_with_prefix(dir, "a.$"), 1);
    CHECK_EQ(count_entries_with_prefix(dir, "somedir.$"), 1);
    NodeMeta nm;
    CHECK(!store_lookup(s, "PC/d/somedir", &nm));

    // Re-created with the same name: no conflict, history preserved, and
    // the known content is linked instead of stored again.
    DirListMsg again;
    again.dir = "/d";
    again.entries.push_back(file_entry("a.txt", 1, 5000000000LL));
    store_dir_list(s, reldir, again, &r);
    CHECK(r.actions[0] == ACT_NEED_UPLOAD);  // small file: no hash round trip
    uint8_t a = 0;
    CHECK(upload(s, reldir, "a.txt", "a", 5000000000LL, &a));
    CHECK(a == ACT_LINKED);
    CHECK_STR(slurp(dir + "/a.txt"), "a");
    CHECK_EQ(count_entries_with_prefix(dir, "a.$"), 1);
    store_close(s);
    delete s;
}

TEST(store_journal_persists)
{
#ifdef _WIN32
    const char* LINK = "l ink";  // control characters are not possible in names
#else
    const char* LINK = "l\tink";
#endif
    TempDir t;
    std::string err;
    {
        SiloStore s;
        CHECK(store_open(&s, t.path, &err));
        DirListMsg m;
        m.dir = "/x";
        m.entries.push_back(file_entry("f", 3, 7));
        DirResultMsg r;
        store_dir_list(&s, "PC/x", m, &r);
        CHECK(upload(&s, "PC/x", "f", "abc", 7));
        WireEntry l;
        l.type = ENT_SYMLINK;
        l.name = LINK;
        l.target = "f";
        m.entries.push_back(l);
        store_dir_list(&s, "PC/x", m, &r);
        CHECK(r.actions[1] == ACT_UPDATED);
        store_close(&s);
    }
    {
        SiloStore s;
        CHECK(store_open(&s, t.path, &err));
        NodeMeta nm;
        CHECK(store_lookup(&s, "PC/x/f", &nm));
        CHECK(nm.size == 3 && nm.mtime_ns == 7 && nm.sha == sha256_bytes("abc", 3));
        CHECK(store_lookup(&s, std::string("PC/x/") + LINK, &nm));
        CHECK(nm.type == ENT_SYMLINK && nm.target == "f");
        DirListMsg m;
        m.dir = "/x";
        m.entries.push_back(file_entry("f", 3, 7));
        DirResultMsg r;
        store_dir_list(&s, "PC/x", m, &r);
        CHECK(r.actions[0] == ACT_UNCHANGED);
        CHECK_EQ(store_object_count(&s), (size_t)1);
        store_close(&s);
    }
}

TEST(store_root_lock)
{
    TempDir t;
    std::string err;
    SiloStore a, b;
    CHECK(store_open(&a, t.path, &err));
    CHECK(!store_open(&b, t.path, &err));
    CHECK(err.find("in use") != std::string::npos);
    store_close(&a);
}

TEST(store_concurrent_sessions)
{
    TempDir t;
    std::string err;
    SiloStore s;
    CHECK(store_open(&s, t.path, &err));
    std::vector<std::thread> th;
    for (int c = 0; c < 4; c++) {
        th.emplace_back([&s, c] {
            std::string reldir = "PC" + std::to_string(c) + "/data";
            for (int i = 0; i < 50; i++) {
                DirListMsg m;
                m.dir = "/data";
                std::string content = "shared content " + std::to_string(i % 10);
                m.entries.push_back(file_entry("f" + std::to_string(i), content.size(), i));
                DirResultMsg r;
                store_dir_list(&s, reldir, m, &r);
                upload(&s, reldir, "f" + std::to_string(i), content, i);
            }
        });
    }
    for (auto& x : th) x.join();
    CHECK_EQ(store_object_count(&s), (size_t)10);  // fully deduplicated
    NodeMeta nm;
    CHECK(store_lookup(&s, "PC3/data/f49", &nm));
    store_close(&s);
}

TEST(store_gc)
{
    TempDir t;
    std::string err;
    {
        SiloStore s;
        CHECK(store_open(&s, t.path, &err));
        DirListMsg m;
        m.dir = "/x";
        m.entries.push_back(file_entry("f", 3, 7));
        DirResultMsg r;
        store_dir_list(&s, "PC/x", m, &r);
        CHECK(upload(&s, "PC/x", "f", "abc", 7));
        store_close(&s);
    }
    uint64_t removed, bytes;
    CHECK(store_gc(t.path, &removed, &bytes, &err));
    FileInfo fi;
    CHECK(os_stat(t.path + "/PC/x/f", false, &fi));
    // With hardlinks nothing is collectable while the backup exists.
    if (fi.nlink == 2) CHECK_EQ(removed, (uint64_t)0);
    CHECK(os_unlink(t.path + "/PC/x/f"));
    CHECK(store_gc(t.path, &removed, &bytes, &err));
    if (fi.nlink == 2) CHECK_EQ(removed, (uint64_t)1);
}

// ---- silo accounts ------------------------------------------------------------

TEST(silo_passwords)
{
    SiloConfig cfg;
    silo_set_password(&cfg, "JOHN", "secret");
    CHECK(silo_check_password(cfg, "JOHN", "secret"));
    CHECK(!silo_check_password(cfg, "JOHN", "Secret"));
    CHECK(!silo_check_password(cfg, "MARY", "secret"));
}

// ---- bup_ui schedule ------------------------------------------------------------

static ScheduleInput sched_input()
{
    ScheduleInput in;
    in.cfg.enabled = true;
    in.cfg.interval_hours = 24;
    in.cfg.idle_minutes = 30;
    in.cfg.retry_minutes = 60;
    in.now = 1000000000;
    in.have_silos = in.have_trees = true;
    in.idle_seconds = 3600;
    return in;
}

TEST(schedule_preconditions)
{
    ScheduleInput in = sched_input();
    in.cfg.enabled = false;
    CHECK(!schedule_decide(in).run);
    in = sched_input();
    in.have_silos = false;
    CHECK(!schedule_decide(in).run);
    in = sched_input();
    in.have_trees = false;
    CHECK(!schedule_decide(in).run);
}

TEST(schedule_interval)
{
    ScheduleInput in = sched_input();
    CHECK(schedule_decide(in).run);  // never backed up: due now
    in.last_success = in.now - 23 * 3600;
    ScheduleDecision d = schedule_decide(in);
    CHECK(!d.run);
    CHECK_EQ(d.due_at, in.last_success + 24 * 3600);
    in.last_success = in.now - 24 * 3600;
    CHECK(schedule_decide(in).run);
}

TEST(schedule_waits_for_idle_until_overdue)
{
    ScheduleInput in = sched_input();
    in.last_success = in.now - 25 * 3600;
    in.idle_seconds = 5 * 60;  // user is active
    ScheduleDecision d = schedule_decide(in);
    CHECK(!d.run);
    CHECK(d.reason.find("idle") != std::string::npos);
    in.idle_seconds = 30 * 60;
    CHECK(schedule_decide(in).run);
    in.idle_seconds = -1;  // desktop does not tell: do not wait
    CHECK(schedule_decide(in).run);
    in.idle_seconds = 0;
    in.last_success = in.now - 48 * 3600;  // a full interval late: run anyway
    CHECK(schedule_decide(in).run);
    in.last_success = 0;  // never backed up, user active: wait for idle
    CHECK(!schedule_decide(in).run);
}

TEST(schedule_retry_after_failure)
{
    ScheduleInput in = sched_input();
    in.last_success = in.now - 30 * 3600;
    in.last_attempt = in.now - 10 * 60;
    in.last_attempt_failed = true;
    ScheduleDecision d = schedule_decide(in);
    CHECK(!d.run);
    CHECK_EQ(d.due_at, in.last_attempt + 60 * 60);
    in.now = in.last_attempt + 60 * 60;
    CHECK(schedule_decide(in).run);
}

int main(int argc, char** argv)
{
    int run = 0;
    for (const TestCase& t : registry()) {
        if (argc > 1 && strstr(t.name, argv[1]) == nullptr) continue;
        int before = g_failures;
        printf("[ RUN  ] %s\n", t.name);
        t.fn();
        printf("[ %s ] %s\n", g_failures == before ? " OK " : "FAIL", t.name);
        run++;
    }
    printf("\n%d tests, %d checks, %d failures\n", run, g_checks, g_failures);
    return g_failures ? 1 : 0;
}
