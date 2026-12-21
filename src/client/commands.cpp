#include "client/commands.h"
#include "client/config.h"
#include "client/rules.h"
#include "client/scan.h"
#include "client/session.h"
#include "common/log.h"
#include "common/net.h"
#include "common/tls.h"
#include "common/util.h"
#include "common/wire.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>
#include <openssl/ssl.h>

using json = nlohmann::json;

static void usage()
{
    printf(
        "usage: bup [--verbose] <command> [args]\n"
        "\n"
        "Setting up what to back up (git-style patterns, stored in ./.bup/config.json):\n"
        "  include PATTERN...            back up matching files in the current directory tree\n"
        "                                ('bup include \"*\"' backs up everything)\n"
        "  ignore PATTERN...             leave matching files out ('!PATTERN' re-includes)\n"
        "  ignore --global PATTERN...    leave matching files out of every tree\n"
        "  roots                         list backup trees known to 'backup --all'\n"
        "\n"
        "Backing up:\n"
        "  backup [DIR]                  back up DIR (default: current directory) to all silos\n"
        "  backup --all                  back up every registered tree\n"
        "      --silo NAME               only this silo (repeatable)\n"
        "      --quiet                   do not list unchanged files\n"
        "  status [DIR]                  last backup per silo and files changed since\n"
        "\n"
        "Silos (stored in ~/.bup/config.json):\n"
        "  silo add NAME HOST[:PORT]     add a silo; asks for the account password\n"
        "      --account NAME            account on the silo (default: this machine's name)\n"
        "      --password-stdin          read the password from stdin\n"
        "      --fingerprint SHA256:...  expected certificate fingerprint (else asks to confirm)\n"
        "      --yes                     trust the presented certificate without asking\n"
        "  silo list                     list silos\n"
        "  silo remove NAME              forget a silo\n"
        "  silo test [NAME]              check that silos are reachable and the login works\n"
        "\n"
        "Options:\n"
        "  --verbose                     write a debug log to ~/.bup/debug_bup.log\n"
        "  --version                     print version information\n");
}

// ---- argument helpers -------------------------------------------------------

static bool take_flag(std::vector<std::string>& args, const char* name)
{
    for (size_t i = 0; i < args.size(); i++) {
        if (args[i] == "--") break;
        if (args[i] == name) {
            args.erase(args.begin() + i);
            return true;
        }
    }
    return false;
}

static bool take_opt(std::vector<std::string>& args, const char* name, std::string* value)
{
    std::string prefix = std::string(name) + "=";
    for (size_t i = 0; i < args.size(); i++) {
        if (args[i] == "--") break;
        if (args[i] == name && i + 1 < args.size()) {
            *value = args[i + 1];
            args.erase(args.begin() + i, args.begin() + i + 2);
            return true;
        }
        if (args[i].compare(0, prefix.size(), prefix) == 0) {
            *value = args[i].substr(prefix.size());
            args.erase(args.begin() + i);
            return true;
        }
    }
    return false;
}

static void drop_dashdash(std::vector<std::string>& args)
{
    auto it = std::find(args.begin(), args.end(), "--");
    if (it != args.end()) args.erase(it);
}

static bool load_global(GlobalConfig* g)
{
    std::string err;
    if (!load_global_config(g, &err)) {
        fprintf(stderr, "bup: %s\n", err.c_str());
        return false;
    }
    return true;
}

static std::string cwd()
{
    return normalize_path(".");
}

// ---- backup trees and bup.log -------------------------------------------------

// The tree root for `dir`: the innermost ancestor-or-self whose .bup/config.json
// has include patterns; its .bup/bup.log records backups of the tree.
static std::string tree_root_for(const std::string& dir)
{
    std::string best;
    std::string cur = dir;
    for (;;) {
        if (has_bup_dir(cur)) {
            DirConfig dc;
            std::string err;
            if (load_dir_config(cur, &dc, &err) && !dc.include.empty()) return cur;
            if (best.empty()) best = cur;
        }
        if (cur == "/") break;
        cur = path_dirname(cur);
    }
    return best;
}

static void append_log(const std::string& root, const json& rec)
{
    std::string path = path_join(path_join(root, ".bup"), "bup.log");
    FILE* f = fopen(path.c_str(), "a");
    if (!f) {
        LOGW("cannot append to %s: %s", path.c_str(), errno_str().c_str());
        return;
    }
    fprintf(f, "%s\n", rec.dump().c_str());
    fclose(f);
}

static std::vector<json> read_logs_for(const std::string& dir)
{
    std::vector<json> out;
    std::string cur = dir;
    for (;;) {
        std::string text;
        if (read_whole_file(path_join(path_join(cur, ".bup"), "bup.log"), &text)) {
            size_t i = 0;
            while (i < text.size()) {
                size_t j = text.find('\n', i);
                if (j == std::string::npos) j = text.size();
                std::string line = text.substr(i, j - i);
                i = j + 1;
                try {
                    json rec = json::parse(line);
                    // Only backups that covered `dir`.
                    if (rec.is_object() && path_is_within(dir, rec.value("path", std::string("\x01")))) out.push_back(rec);
                } catch (...) {
                }
            }
        }
        if (cur == "/") break;
        cur = path_dirname(cur);
    }
    std::sort(out.begin(), out.end(),
              [](const json& a, const json& b) { return a.value("started", 0LL) < b.value("started", 0LL); });
    return out;
}

static bool chain_for(const GlobalConfig& g, const std::string& dir, RuleChain* chain)
{
    std::string err;
    if (!rules_build_chain(dir, g.global_ignore, chain, &err)) {
        fprintf(stderr, "bup: %s\n", err.c_str());
        return false;
    }
    if (!chain->has_includes()) {
        fprintf(stderr,
                "bup: %s is not inside a backup tree.\n"
                "     Run 'bup include \"*\"' in the directory you want to back up.\n",
                dir.c_str());
        return false;
    }
    return true;
}

// ---- backup -----------------------------------------------------------------

static int cmd_backup(std::vector<std::string>& args)
{
    bool all = take_flag(args, "--all");
    bool quiet = take_flag(args, "--quiet") || take_flag(args, "-q");
    std::vector<std::string> only;
    std::string v;
    while (take_opt(args, "--silo", &v)) only.push_back(v);
    drop_dashdash(args);
    if (args.size() > 1 || (all && !args.empty())) {
        fprintf(stderr, "usage: bup backup [DIR | --all] [--silo NAME] [--quiet]\n");
        return 2;
    }
    GlobalConfig g;
    if (!load_global(&g)) return 1;

    std::vector<SiloEntry> silos;
    for (const SiloEntry& s : g.silos) {
        bool wanted = only.empty() ? s.enabled : std::find(only.begin(), only.end(), s.name) != only.end();
        if (wanted) silos.push_back(s);
    }
    for (const std::string& n : only) {
        bool found = false;
        for (const SiloEntry& s : g.silos) found |= s.name == n;
        if (!found) {
            fprintf(stderr, "bup: no silo named '%s'\n", n.c_str());
            return 2;
        }
    }
    if (silos.empty()) {
        fprintf(stderr, "bup: no silos configured. Add one with 'bup silo add NAME HOST'.\n");
        return 1;
    }

    std::vector<std::string> targets;
    if (all) {
        std::vector<std::string> roots;
        for (const std::string& r : g.roots)
            if (has_bup_dir(r)) roots.push_back(normalize_path(r));
        std::sort(roots.begin(), roots.end());
        for (const std::string& r : roots) {
            bool nested = false;
            for (const std::string& t : targets) nested |= path_is_within(r, t);
            if (!nested) targets.push_back(r);
        }
        if (targets.empty()) {
            fprintf(stderr, "bup: no backup trees registered. Use 'bup include \"*\"' in a directory first.\n");
            return 1;
        }
    } else {
        targets.push_back(args.empty() ? cwd() : normalize_path(args[0]));
    }

    int rc = 0;
    for (const std::string& target : targets) {
        RuleChain chain;
        if (!chain_for(g, target, &chain)) {
            rc = 1;
            continue;
        }
        ScanResult scan;
        std::string err;
        printf("Scanning %s ...\n", target.c_str());
        fflush(stdout);
        if (!scan_tree(target, chain, &scan, &err)) {
            fprintf(stderr, "bup: %s\n", err.c_str());
            rc = 1;
            continue;
        }
        for (const std::string& n : scan.notes) printf("  skipped: %s\n", n.c_str());
        printf("%llu files (%s) in %zu directories, backing up to %zu silo(s)\n", (unsigned long long)scan.files,
               human_bytes(scan.bytes).c_str(), scan.dirs.size(), silos.size());

        HashCache cache;
        Printer printer;
        printer.quiet = quiet;
        std::vector<BackupStats> stats(silos.size());
        std::vector<std::thread> threads;
        for (size_t i = 0; i < silos.size(); i++)
            threads.emplace_back(backup_to_silo, std::cref(silos[i]), std::cref(scan), &cache, &printer, &stats[i]);
        for (std::thread& t : threads) t.join();

        std::string root = tree_root_for(target);
        for (size_t i = 0; i < silos.size(); i++) {
            const BackupStats& st = stats[i];
            std::string pre = "[" + silos[i].name + "] ";
            if (st.ok) {
                printf("%sbackup complete: %llu files: %llu uploaded (%s), %llu deduplicated, %llu unchanged; "
                       "%llu archived; %llds\n",
                       pre.c_str(), (unsigned long long)st.files, (unsigned long long)st.uploaded,
                       human_bytes(st.bytes_uploaded).c_str(), (unsigned long long)st.linked,
                       (unsigned long long)st.unchanged, (unsigned long long)st.archived,
                       (long long)(st.finished - st.started));
            } else {
                printf("%sBACKUP FAILED: %s\n", pre.c_str(), st.error.c_str());
                rc = 1;
            }
            if (!root.empty()) {
                json rec = {{"started", st.started},   {"started_ns", st.started_ns}, {"finished", st.finished}, {"silo", silos[i].name},
                            {"path", target},          {"ok", st.ok},             {"error", st.error},
                            {"files", st.files},       {"uploaded", st.uploaded}, {"linked", st.linked},
                            {"unchanged", st.unchanged}, {"updated", st.updated}, {"failed", st.failed},
                            {"archived", st.archived}, {"bytes", st.bytes_uploaded}};
                append_log(root, rec);
            }
        }
    }
    return rc;
}

// ---- status -----------------------------------------------------------------

static int cmd_status(std::vector<std::string>& args)
{
    drop_dashdash(args);
    if (args.size() > 1) {
        fprintf(stderr, "usage: bup status [DIR]\n");
        return 2;
    }
    std::string dir = args.empty() ? cwd() : normalize_path(args[0]);
    GlobalConfig g;
    if (!load_global(&g)) return 1;
    RuleChain chain;
    if (!chain_for(g, dir, &chain)) return 1;
    std::string root = tree_root_for(dir);
    printf("Backup tree: %s\n", root.c_str());
    if (dir != root) printf("Directory:   %s\n", dir.c_str());

    std::vector<json> logs = read_logs_for(dir);
    std::vector<std::string> names;
    for (const SiloEntry& s : g.silos)
        if (s.enabled) names.push_back(s.name);
    if (names.empty()) printf("No silos configured ('bup silo add').\n");

    int64_t oldest_success = -1;  // -1: some silo has never succeeded
    bool any_never = names.empty();
    for (const std::string& n : names) {
        const json* last_ok = nullptr;
        const json* last = nullptr;
        for (const json& r : logs) {
            if (r.value("silo", std::string()) != n) continue;
            last = &r;
            if (r.value("ok", false)) last_ok = &r;
        }
        if (!last_ok) {
            printf("  Silo '%s': never backed up successfully\n", n.c_str());
            any_never = true;
        } else {
            int64_t t = last_ok->value("started_ns", last_ok->value("started", 0LL) * 1000000000LL);
            printf("  Silo '%s': last successful backup %s (%llu files: %llu uploaded, %llu deduplicated, %llu "
                   "unchanged)\n",
                   n.c_str(), format_local_time((*last_ok)["finished"].get<int64_t>()).c_str(),
                   (unsigned long long)last_ok->value("files", 0ULL), (unsigned long long)last_ok->value("uploaded", 0ULL),
                   (unsigned long long)last_ok->value("linked", 0ULL),
                   (unsigned long long)last_ok->value("unchanged", 0ULL));
            if (oldest_success < 0 || t < oldest_success) oldest_success = t;
        }
        if (last && last != last_ok)
            printf("           last attempt %s FAILED: %s\n", format_local_time(last->value("finished", 0LL)).c_str(),
                   last->value("error", std::string()).c_str());
    }

    ScanResult scan;
    std::string err;
    if (!scan_tree(dir, chain, &scan, &err)) {
        fprintf(stderr, "bup: %s\n", err.c_str());
        return 1;
    }
    std::vector<std::string> pending;
    for (const DirJob& dj : scan.dirs)
        for (const LocalEntry& e : dj.entries) {
            if (e.w.type == ENT_DIR) continue;
            int64_t changed = std::max(e.w.mtime_ns, e.ctime_ns);
            if (any_never || changed >= oldest_success) pending.push_back(e.local_path);
        }
    printf("%llu files (%s) selected for backup.\n", (unsigned long long)scan.files, human_bytes(scan.bytes).c_str());
    if (pending.empty()) {
        printf("Up to date: no files changed since the last successful backup.\n");
    } else {
        printf("%zu file(s) %s:\n", pending.size(),
               any_never ? "not yet backed up to every silo" : "changed since the last successful backup");
        for (size_t i = 0; i < pending.size() && i < 20; i++) printf("  %s\n", pending[i].c_str());
        if (pending.size() > 20) printf("  ... and %zu more\n", pending.size() - 20);
    }
    return pending.empty() && !any_never ? 0 : 3;
}

// ---- include / ignore ---------------------------------------------------------

static void add_unique(std::vector<std::string>& v, const std::string& s)
{
    if (std::find(v.begin(), v.end(), s) == v.end()) v.push_back(s);
}

static void remove_value(std::vector<std::string>& v, const std::string& s)
{
    v.erase(std::remove(v.begin(), v.end(), s), v.end());
}

static int cmd_include_ignore(bool include, std::vector<std::string>& args)
{
    bool global = !include && take_flag(args, "--global");
    std::string dir = cwd();
    std::string d;
    if (take_opt(args, "--dir", &d)) dir = normalize_path(d);
    drop_dashdash(args);
    if (args.empty()) {
        fprintf(stderr, "usage: bup %s PATTERN...\n", include ? "include" : "ignore [--global]");
        return 2;
    }
    GlobalConfig g;
    if (!load_global(&g)) return 1;
    std::string err;
    if (global) {
        for (const std::string& p : args) add_unique(g.global_ignore, p);
        if (!save_global_config(g, &err)) {
            fprintf(stderr, "bup: %s\n", err.c_str());
            return 1;
        }
        for (const std::string& p : args) printf("ignoring '%s' in all backup trees (%s)\n", p.c_str(), g.path.c_str());
        return 0;
    }
    DirConfig dc;
    if (!load_dir_config(dir, &dc, &err)) {
        fprintf(stderr, "bup: %s\n", err.c_str());
        return 1;
    }
    for (const std::string& p : args) {
        if (include) {
            add_unique(dc.include, p);
            remove_value(dc.ignore, p);
        } else {
            add_unique(dc.ignore, p);
            remove_value(dc.include, p);
        }
    }
    if (!save_dir_config(dc, &err)) {
        fprintf(stderr, "bup: %s\n", err.c_str());
        return 1;
    }
    for (const std::string& p : args)
        printf("%s '%s' (%s)\n", include ? "including" : "ignoring", p.c_str(), dc.path.c_str());

    if (include && std::find(g.roots.begin(), g.roots.end(), dir) == g.roots.end()) {
        // Reload: when dir is $HOME, the save above rewrote ~/.bup/config.json.
        if (!load_global(&g)) return 1;
        g.roots.push_back(dir);
        if (!save_global_config(g, &err)) {
            fprintf(stderr, "bup: %s\n", err.c_str());
            return 1;
        }
        printf("registered backup tree %s\n", dir.c_str());
    }
    if (!include) {
        RuleChain chain;
        rules_build_chain(dir, g.global_ignore, &chain, &err);
        if (!chain.has_includes())
            printf("note: %s is not inside a backup tree yet; use 'bup include' to select files\n", dir.c_str());
    }
    return 0;
}

static int cmd_roots()
{
    GlobalConfig g;
    if (!load_global(&g)) return 1;
    for (const std::string& r : g.roots) printf("%s%s\n", r.c_str(), has_bup_dir(r) ? "" : "  (missing)");
    return 0;
}

// ---- silo management ----------------------------------------------------------

static bool parse_host_port(const std::string& s, std::string* host, uint16_t* port)
{
    *port = BUP_DEFAULT_PORT;
    std::string rest;
    if (!s.empty() && s[0] == '[') {
        size_t e = s.find(']');
        if (e == std::string::npos) return false;
        *host = s.substr(1, e - 1);
        rest = s.substr(e + 1);
    } else {
        size_t c = s.find(':');
        if (c != std::string::npos && s.find(':', c + 1) != std::string::npos) {
            *host = s;  // bare IPv6 address
            return true;
        }
        *host = c == std::string::npos ? s : s.substr(0, c);
        rest = c == std::string::npos ? "" : s.substr(c);
    }
    if (!rest.empty()) {
        if (rest[0] != ':') return false;
        int p = atoi(rest.c_str() + 1);
        if (p <= 0 || p > 65535) return false;
        *port = (uint16_t)p;
    }
    return !host->empty();
}

static bool ask_yes(const char* question)
{
    FILE* tty = fopen("/dev/tty", "r+");
    if (!tty) return false;
    fprintf(tty, "%s [y/N] ", question);
    fflush(tty);
    char buf[16] = {0};
    bool yes = fgets(buf, sizeof buf, tty) && (buf[0] == 'y' || buf[0] == 'Y');
    fclose(tty);
    return yes;
}

static int silo_add(std::vector<std::string>& args)
{
    std::string account, fingerprint;
    bool from_stdin = take_flag(args, "--password-stdin");
    bool yes = take_flag(args, "--yes");
    take_opt(args, "--account", &account);
    take_opt(args, "--fingerprint", &fingerprint);
    drop_dashdash(args);
    std::string host;
    uint16_t port;
    if (args.size() != 2 || !parse_host_port(args[1], &host, &port)) {
        fprintf(stderr, "usage: bup silo add NAME HOST[:PORT] [--account NAME] [--password-stdin] "
                        "[--fingerprint SHA256:...] [--yes]\n");
        return 2;
    }
    GlobalConfig g;
    if (!load_global(&g)) return 1;
    SiloEntry e;
    e.name = args[0];
    e.host = host;
    e.port = port;
    e.account = account.empty() ? g.machine_name : account;
    if (!valid_account_name(e.account)) {
        fprintf(stderr, "bup: '%s' is not a valid account name; pass --account NAME\n", e.account.c_str());
        return 2;
    }

    std::string err, fp;
    if (!silo_probe_fingerprint(host, port, &fp, &err)) {
        fprintf(stderr, "bup: cannot reach silo: %s\n", err.c_str());
        return 1;
    }
    if (!fingerprint.empty()) {
        if (fingerprint != fp) {
            fprintf(stderr, "bup: certificate fingerprint mismatch!\n  expected %s\n  got      %s\n",
                    fingerprint.c_str(), fp.c_str());
            return 1;
        }
    } else {
        printf("Silo %s:%u presents certificate %s\n", host.c_str(), port, fp.c_str());
        printf("Compare it with the output of 'bup_silo fingerprint' on the silo.\n");
        if (!yes && !ask_yes("Trust this silo?")) {
            fprintf(stderr, "bup: not trusted, silo not added\n");
            return 1;
        }
    }
    e.fingerprint = fp;

    std::string prompt = "Password for account '" + e.account + "' on " + host + ": ";
    if (!read_password(prompt.c_str(), from_stdin, &e.password) || e.password.empty()) {
        fprintf(stderr, "bup: no password given\n");
        return 1;
    }
    SSL_CTX* ctx = tls_client_ctx(&err);
    Conn c;
    std::string silo_name;
    bool ok = ctx && silo_connect(e, ctx, &c, &silo_name, &err);
    if (ok) silo_disconnect(&c);
    if (ctx) SSL_CTX_free(ctx);
    if (!ok) {
        fprintf(stderr, "bup: %s\n", err.c_str());
        return 1;
    }
    bool replaced = false;
    for (SiloEntry& s : g.silos)
        if (s.name == e.name) {
            s = e;
            replaced = true;
        }
    if (!replaced) g.silos.push_back(e);
    if (!save_global_config(g, &err)) {
        fprintf(stderr, "bup: %s\n", err.c_str());
        return 1;
    }
    printf("silo '%s' %s: logged in to '%s' as '%s'\n", e.name.c_str(), replaced ? "updated" : "added",
           silo_name.c_str(), e.account.c_str());
    return 0;
}

static int cmd_silo(std::vector<std::string>& args)
{
    if (args.empty()) {
        usage();
        return 2;
    }
    std::string sub = args[0];
    args.erase(args.begin());
    if (sub == "add") return silo_add(args);
    GlobalConfig g;
    if (!load_global(&g)) return 1;
    std::string err;
    if (sub == "list") {
        if (g.silos.empty()) printf("no silos configured\n");
        for (const SiloEntry& s : g.silos)
            printf("%-12s %s:%u  account %s%s\n             %s\n", s.name.c_str(), s.host.c_str(), s.port,
                   s.account.c_str(), s.enabled ? "" : "  (disabled)", s.fingerprint.c_str());
        return 0;
    }
    if (sub == "remove" && args.size() == 1) {
        size_t before = g.silos.size();
        g.silos.erase(std::remove_if(g.silos.begin(), g.silos.end(),
                                     [&](const SiloEntry& s) { return s.name == args[0]; }),
                      g.silos.end());
        if (g.silos.size() == before) {
            fprintf(stderr, "bup: no silo named '%s'\n", args[0].c_str());
            return 1;
        }
        if (!save_global_config(g, &err)) {
            fprintf(stderr, "bup: %s\n", err.c_str());
            return 1;
        }
        printf("silo '%s' removed (backups on it are untouched)\n", args[0].c_str());
        return 0;
    }
    if (sub == "test") {
        int rc = 0;
        SSL_CTX* ctx = tls_client_ctx(&err);
        for (const SiloEntry& s : g.silos) {
            if (!args.empty() && s.name != args[0]) continue;
            Conn c;
            std::string name;
            if (ctx && silo_connect(s, ctx, &c, &name, &err)) {
                printf("%-12s ok (silo '%s', account '%s')\n", s.name.c_str(), name.c_str(), s.account.c_str());
                silo_disconnect(&c);
            } else {
                printf("%-12s FAILED: %s\n", s.name.c_str(), err.c_str());
                rc = 1;
            }
        }
        if (ctx) SSL_CTX_free(ctx);
        return rc;
    }
    usage();
    return 2;
}

// ---- main -------------------------------------------------------------------

int bup_main(int argc, char** argv)
{
    std::vector<std::string> args(argv + 1, argv + argc);
    // Global options are recognized before the command name.
    bool verbose = false;
    while (!args.empty() && args[0].size() > 1 && args[0][0] == '-') {
        if (args[0] == "--verbose" || args[0] == "-v") verbose = true;
        else if (args[0] == "--help" || args[0] == "-h") {
            usage();
            return 0;
        } else if (args[0] == "--version") {
            printf("bup %s (protocol %u)\n", BUP_VERSION_STRING, BUP_PROTOCOL_VERSION);
            return 0;
        } else {
            break;
        }
        args.erase(args.begin());
    }
    verbose |= take_flag(args, "--verbose");
    if (args.empty()) {
        usage();
        return 2;
    }
    log_init("bup", verbose);
    signal(SIGPIPE, SIG_IGN);
    std::string cmd = args[0];
    args.erase(args.begin());
    LOGI("command: %s", cmd.c_str());
    int rc;
    if (cmd == "backup") rc = cmd_backup(args);
    else if (cmd == "status") rc = cmd_status(args);
    else if (cmd == "include") rc = cmd_include_ignore(true, args);
    else if (cmd == "ignore") rc = cmd_include_ignore(false, args);
    else if (cmd == "roots") rc = cmd_roots();
    else if (cmd == "silo") rc = cmd_silo(args);
    else {
        fprintf(stderr, "bup: unknown command '%s'\n\n", cmd.c_str());
        usage();
        rc = 2;
    }
    log_close();
    return rc;
}
