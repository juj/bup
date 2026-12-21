#include "client/commands.h"
#include "client/backup_run.h"
#include "client/config.h"
#include "client/rules.h"
#include "client/scan.h"
#include "client/session.h"
#include "common/log.h"
#include "common/net.h"
#include "common/tls.h"
#include "common/util.h"
#include "common/wire.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
        "  --verbose                     also list unchanged files during 'backup', and write\n"
        "                                a debug log to ~/.bup/debug_bup.log\n"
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
    return user_path(".");
}

// ---- backup -----------------------------------------------------------------

static int cmd_backup(std::vector<std::string>& args, bool verbose)
{
    bool all = take_flag(args, "--all");
    BackupRunOptions opt;
    opt.show_unchanged = verbose;
    std::string v;
    while (take_opt(args, "--silo", &v)) opt.only_silos.push_back(v);
    drop_dashdash(args);
    if (args.size() > 1 || (all && !args.empty())) {
        fprintf(stderr, "usage: bup [--verbose] backup [DIR | --all] [--silo NAME]\n");
        return 2;
    }
    GlobalConfig g;
    if (!load_global(&g)) return 1;
    std::vector<std::string> targets;
    if (all) targets = registered_trees(g);
    else targets.push_back(args.empty() ? cwd() : user_path(args[0]));

    Printer printer;
    printer.show_unchanged = verbose;
    BackupRunResult res;
    run_backups(g, targets, opt, &printer, &res);
    if (!res.error.empty()) fprintf(stderr, "bup: %s\n", res.error.c_str());
    return res.ok ? 0 : 1;
}

// ---- status -----------------------------------------------------------------

static int cmd_status(std::vector<std::string>& args)
{
    drop_dashdash(args);
    if (args.size() > 1) {
        fprintf(stderr, "usage: bup status [DIR]\n");
        return 2;
    }
    std::string dir = args.empty() ? cwd() : user_path(args[0]);
    GlobalConfig g;
    if (!load_global(&g)) return 1;
    RuleChain chain;
    std::string err;
    if (!chain_for(g, dir, &chain, &err)) {
        fprintf(stderr, "bup: %s\n", err.c_str());
        return 1;
    }
    std::string root = tree_root_for(dir);
    printf("Backup tree: %s\n", native_path(root).c_str());
    if (dir != root) printf("Directory:   %s\n", native_path(dir).c_str());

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
    if (!scan_tree(dir, chain, &scan, &err)) {
        fprintf(stderr, "bup: %s\n", err.c_str());
        return 1;
    }
    std::vector<std::string> pending;
    for (const DirJob& dj : scan.dirs)
        for (const LocalEntry& e : dj.entries) {
            if (e.w.type == ENT_DIR) continue;
            int64_t changed = std::max(e.w.mtime_ns, e.ctime_ns);
            if (any_never || changed >= oldest_success) pending.push_back(native_path(e.local_path));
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
    if (take_opt(args, "--dir", &d)) dir = user_path(d);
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
        for (const std::string& p : args) printf("ignoring '%s' in all backup trees (%s)\n", p.c_str(), native_path(g.path).c_str());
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
        printf("%s '%s' (%s)\n", include ? "including" : "ignoring", p.c_str(), native_path(dc.path).c_str());

    if (include && std::none_of(g.roots.begin(), g.roots.end(),
                                [&](const std::string& r) { return path_equal(r, dir); })) {
        // Reload: when dir is $HOME, the save above rewrote ~/.bup/config.json.
        if (!load_global(&g)) return 1;
        g.roots.push_back(dir);
        if (!save_global_config(g, &err)) {
            fprintf(stderr, "bup: %s\n", err.c_str());
            return 1;
        }
        printf("registered backup tree %s\n", native_path(dir).c_str());
    }
    if (!include) {
        RuleChain chain;
        rules_build_chain(dir, g.global_ignore, &chain, &err);
        if (!chain.has_includes())
            printf("note: %s is not inside a backup tree yet; use 'bup include' to select files\n",
                   native_path(dir).c_str());
    }
    return 0;
}

static int cmd_roots()
{
    GlobalConfig g;
    if (!load_global(&g)) return 1;
    for (const std::string& r : g.roots) printf("%s%s\n", native_path(r).c_str(), has_bup_dir(r) ? "" : "  (missing)");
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
    std::string answer;
    return os_prompt((std::string(question) + " [y/N] ").c_str(), true, &answer) && !answer.empty() &&
           (answer[0] == 'y' || answer[0] == 'Y');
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
        printf("Compare it with the output of 'bups fingerprint' on the silo.\n");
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
    os_init_process();
    std::vector<std::string> args = os_args(argc, argv);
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
    std::string cmd = args[0];
    args.erase(args.begin());
    LOGI("command: %s", cmd.c_str());
    int rc;
    if (cmd == "backup") rc = cmd_backup(args, verbose);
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
