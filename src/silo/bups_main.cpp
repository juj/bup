// bups: the backup silo server daemon and its administration commands.
#include "common/log.h"
#include "common/tls.h"
#include "common/util.h"
#include "common/wire.h"
#include "silo/server.h"
#include "silo/silo_config.h"
#include "silo/store.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <string>
#include <vector>

// Lock-free atomics are async-signal-safe and visible to all session threads.
static std::atomic<bool> g_stop{false};
static_assert(std::atomic<bool>::is_always_lock_free, "signal flag must be lock-free");
static void on_signal(int) { g_stop = true; }

static void usage()
{
    printf(
        "usage: bups [--verbose] [--config FILE] <command> [args]\n"
        "\n"
        "commands:\n"
        "  init <root> [--name NAME] [--port PORT]   create the silo configuration and TLS certificate\n"
        "  serve [--port PORT]                       run the silo server (default command)\n"
        "  adduser <account> [--password-stdin]      add an account or change its password\n"
        "  deluser <account>                         remove an account (its backups stay on disk)\n"
        "  users                                     list accounts\n"
        "  fingerprint                               print the TLS certificate fingerprint\n"
        "  gc                                        free content no longer referenced by any backup\n"
        "                                            (run while the server is stopped)\n"
        "\n"
        "options:\n"
        "  --config FILE   configuration file (default ~/.bup/silo.json)\n"
        "  --verbose       write a debug log to ~/.bup/debug_bups.log\n"
        "  --version       print version information\n"
        "\n"
        "Accounts are the clients' machine names: backups of account JOHN live in <root>/JOHN/.\n");
}

static bool take_opt(std::vector<std::string>& args, const char* name, std::string* value)
{
    for (size_t i = 0; i < args.size(); i++) {
        if (args[i] == name && i + 1 < args.size()) {
            *value = args[i + 1];
            args.erase(args.begin() + i, args.begin() + i + 2);
            return true;
        }
        std::string prefix = std::string(name) + "=";
        if (args[i].compare(0, prefix.size(), prefix) == 0) {
            *value = args[i].substr(prefix.size());
            args.erase(args.begin() + i);
            return true;
        }
    }
    return false;
}

static bool take_flag(std::vector<std::string>& args, const char* name)
{
    for (size_t i = 0; i < args.size(); i++) {
        if (args[i] == name) {
            args.erase(args.begin() + i);
            return true;
        }
    }
    return false;
}

static int cmd_init(const std::string& config_path, std::vector<std::string>& args)
{
    std::string name = local_hostname(), port_s;
    take_opt(args, "--name", &name);
    bool have_port = take_opt(args, "--port", &port_s);
    if (args.size() != 1) {
        fprintf(stderr, "usage: bups init <root> [--name NAME] [--port PORT]\n");
        return 2;
    }
    SiloConfig cfg;
    std::string err;
    if (load_silo_config(config_path, &cfg, &err)) {
        printf("updating existing configuration %s\n", native_path(config_path).c_str());
    } else {
        cfg.path = config_path;
        cfg.port = BUP_DEFAULT_PORT;
        cfg.cert = bup_home_dir() + "/silo_cert.pem";
        cfg.key = bup_home_dir() + "/silo_key.pem";
    }
    cfg.name = name;
    cfg.root = user_path(args[0]);
    if (have_port) cfg.port = (uint16_t)atoi(port_s.c_str());
    if (!make_dirs(cfg.root, 0755)) {
        fprintf(stderr, "bups: cannot create %s: %s\n", native_path(cfg.root).c_str(), errno_str().c_str());
        return 1;
    }
    if (!save_silo_config(cfg, &err)) {
        fprintf(stderr, "bups: %s\n", err.c_str());
        return 1;
    }
    if (!os_exists(cfg.cert)) {
        make_dirs(path_dirname(cfg.cert), 0700);
        if (!generate_self_signed_cert(cfg.cert, cfg.key, cfg.name, &err)) {
            fprintf(stderr, "bups: %s\n", err.c_str());
            return 1;
        }
    }
    printf("silo '%s' configured: root %s, port %u\n", cfg.name.c_str(), native_path(cfg.root).c_str(), cfg.port);
    printf("certificate fingerprint: %s\n", cert_file_fingerprint(cfg.cert).c_str());
    printf("next: add an account per client machine with 'bups adduser <machine-name>'\n");
    return 0;
}

static int cmd_adduser(const std::string& config_path, std::vector<std::string>& args)
{
    bool from_stdin = take_flag(args, "--password-stdin");
    if (args.size() != 1) {
        fprintf(stderr, "usage: bups adduser <account> [--password-stdin]\n");
        return 2;
    }
    const std::string& user = args[0];
    if (!valid_account_name(user)) {
        fprintf(stderr, "bups: invalid account name '%s' (use letters, digits, '_', '-', '.')\n", user.c_str());
        return 2;
    }
    SiloConfig cfg;
    std::string err;
    if (!load_silo_config(config_path, &cfg, &err)) {
        fprintf(stderr, "bups: %s\n", err.c_str());
        return 1;
    }
    std::string pw, pw2;
    std::string prompt = "Specify new password for user '" + user + "': ";
    if (!read_password(prompt.c_str(), from_stdin, &pw) || pw.empty()) {
        fprintf(stderr, "bups: no password given\n");
        return 1;
    }
    if (!from_stdin) {
        read_password("Repeat password: ", false, &pw2);
        if (pw != pw2) {
            fprintf(stderr, "bups: passwords do not match\n");
            return 1;
        }
    }
    bool existed = cfg.users.count(user) > 0;
    silo_set_password(&cfg, user, pw);
    if (!save_silo_config(cfg, &err)) {
        fprintf(stderr, "bups: %s\n", err.c_str());
        return 1;
    }
    printf("account '%s' %s; its backups will be stored in %s\n", user.c_str(), existed ? "updated" : "added",
           native_path(path_join(cfg.root, user)).c_str());
    return 0;
}

static int cmd_deluser(const std::string& config_path, std::vector<std::string>& args)
{
    if (args.size() != 1) {
        fprintf(stderr, "usage: bups deluser <account>\n");
        return 2;
    }
    SiloConfig cfg;
    std::string err;
    if (!load_silo_config(config_path, &cfg, &err)) {
        fprintf(stderr, "bups: %s\n", err.c_str());
        return 1;
    }
    if (!cfg.users.erase(args[0])) {
        fprintf(stderr, "bups: no account '%s'\n", args[0].c_str());
        return 1;
    }
    if (!save_silo_config(cfg, &err)) {
        fprintf(stderr, "bups: %s\n", err.c_str());
        return 1;
    }
    printf("account '%s' removed (backups in %s were not touched)\n", args[0].c_str(),
           native_path(path_join(cfg.root, args[0])).c_str());
    return 0;
}

int main(int argc, char** argv)
{
    os_init_process();
    std::vector<std::string> args = os_args(argc, argv);
    bool verbose = take_flag(args, "--verbose") || take_flag(args, "-v");
    std::string config_path = default_silo_config_path();
    take_opt(args, "--config", &config_path);
    config_path = normalize_path(config_path);
    if (take_flag(args, "--help") || take_flag(args, "-h")) {
        usage();
        return 0;
    }
    if (take_flag(args, "--version")) {
        printf("bups %s (protocol %u)\n", BUP_VERSION_STRING, BUP_PROTOCOL_VERSION);
        return 0;
    }
    log_init("bups", verbose);

    std::string cmd = args.empty() ? "serve" : args[0];
    if (!args.empty()) args.erase(args.begin());
    int rc = 0;
    if (cmd == "init") {
        rc = cmd_init(config_path, args);
    } else if (cmd == "adduser") {
        rc = cmd_adduser(config_path, args);
    } else if (cmd == "deluser") {
        rc = cmd_deluser(config_path, args);
    } else if (cmd == "users") {
        SiloConfig cfg;
        std::string err;
        if (!load_silo_config(config_path, &cfg, &err)) {
            fprintf(stderr, "bups: %s\n", err.c_str());
            return 1;
        }
        for (auto& kv : cfg.users) printf("%s\n", kv.first.c_str());
    } else if (cmd == "fingerprint") {
        SiloConfig cfg;
        std::string err;
        if (!load_silo_config(config_path, &cfg, &err)) {
            fprintf(stderr, "bups: %s\n", err.c_str());
            return 1;
        }
        std::string fp = cert_file_fingerprint(cfg.cert);
        if (fp.empty()) {
            fprintf(stderr, "bups: no certificate at %s\n", native_path(cfg.cert).c_str());
            return 1;
        }
        printf("%s\n", fp.c_str());
    } else if (cmd == "gc") {
        SiloConfig cfg;
        std::string err;
        uint64_t removed, bytes;
        if (!load_silo_config(config_path, &cfg, &err) || !store_gc(cfg.root, &removed, &bytes, &err)) {
            fprintf(stderr, "bups: %s\n", err.c_str());
            return 1;
        }
        printf("removed %llu unreferenced objects (%s)\n", (unsigned long long)removed, human_bytes(bytes).c_str());
    } else if (cmd == "serve") {
        ServerOptions opt;
        opt.config_path = config_path;
        std::string v;
        if (take_opt(args, "--port", &v)) opt.port_override = atoi(v.c_str());
        if (take_opt(args, "--port-file", &v)) opt.port_file = v;
        if (take_opt(args, "--idle-timeout", &v)) opt.idle_timeout_ms = atoi(v.c_str()) * 1000;
        if (!args.empty()) {
            fprintf(stderr, "bups: unexpected argument '%s'\n", args[0].c_str());
            return 2;
        }
#ifdef _WIN32
        signal(SIGINT, on_signal);
        signal(SIGBREAK, on_signal);
#else
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_signal;
        sigaction(SIGINT, &sa, nullptr);
        sigaction(SIGTERM, &sa, nullptr);
#endif
        rc = run_server(opt, &g_stop);
    } else {
        fprintf(stderr, "bups: unknown command '%s'\n\n", cmd.c_str());
        usage();
        rc = 2;
    }
    log_close();
    return rc;
}
