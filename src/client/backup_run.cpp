#include "client/backup_run.h"
#include "client/rules.h"
#include "client/scan.h"
#include "client/status.h"
#include "common/log.h"
#include "common/util.h"

#include <stdio.h>

#include <algorithm>
#include <thread>

using json = nlohmann::json;

std::vector<std::string> registered_trees(const GlobalConfig& g)
{
    std::vector<std::string> roots, out;
    for (const std::string& r : g.roots)
        if (has_bup_dir(r)) roots.push_back(user_path(r));
    std::sort(roots.begin(), roots.end());
    roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
    for (const std::string& r : roots) {
        bool nested = false;
        for (const std::string& t : out) nested |= path_is_within(r, t);
        if (!nested) out.push_back(r);
    }
    return out;
}

std::string tree_root_for(const std::string& dir)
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
        if (is_root_path(cur)) break;
        cur = path_dirname(cur);
    }
    return best;
}

static void append_log(const std::string& root, const json& rec)
{
    std::string path = path_join(path_join(root, ".bup"), "bup.log");
    FILE* f = os_fopen(path, "a");
    if (!f) {
        LOGW("cannot append to %s: %s", path.c_str(), errno_str().c_str());
        return;
    }
    fprintf(f, "%s\n", rec.dump().c_str());
    fclose(f);
}

std::vector<json> read_logs_for(const std::string& dir)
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
                    if (rec.is_object() && rec.contains("path") && path_is_within(dir, normalize_path(rec.value("path", std::string())))) out.push_back(rec);
                } catch (...) {
                }
            }
        }
        if (is_root_path(cur)) break;
        cur = path_dirname(cur);
    }
    std::sort(out.begin(), out.end(),
              [](const json& a, const json& b) { return a.value("started", 0LL) < b.value("started", 0LL); });
    return out;
}

bool chain_for(const GlobalConfig& g, const std::string& dir, RuleChain* chain, std::string* err)
{
    if (!rules_build_chain(dir, g.global_ignore, chain, err)) return false;
    if (!chain->has_includes()) {
        *err = native_path(dir) + " is not inside a backup tree.\n"
                     "     Run 'bup include \"*\"' in the directory you want to back up.";
        return false;
    }
    return true;
}

// ~/.bup/backup.lock: one backup at a time per user, CLI or daemon.
static int acquire_backup_lock(const BackupRunOptions& opt, Printer* out, bool* busy)
{
    *busy = false;
    make_dirs(bup_home_dir(), 0700);
    std::string path = bup_home_dir() + "/backup.lock";
    int fd = os_lock_file(path, busy);
    if (fd >= 0 || !*busy || !opt.wait_for_lock) return fd;
    out->line("", "Another backup is in progress; waiting for it to finish...");
    while (fd < 0 && *busy) {
        if (opt.cancel && *opt.cancel) {
            *busy = false;
            return -1;
        }
        os_sleep_ms(200);
        fd = os_lock_file(path, busy);
    }
    return fd;
}

void run_backups(const GlobalConfig& g, const std::vector<std::string>& targets, const BackupRunOptions& opt,
                 Printer* out, BackupRunResult* res)
{
    *res = BackupRunResult();
    std::vector<SiloEntry> silos;
    for (const SiloEntry& s : g.silos) {
        bool wanted = opt.only_silos.empty()
                          ? s.enabled
                          : std::find(opt.only_silos.begin(), opt.only_silos.end(), s.name) != opt.only_silos.end();
        if (wanted) silos.push_back(s);
    }
    for (const std::string& n : opt.only_silos) {
        bool found = false;
        for (const SiloEntry& s : g.silos) found |= s.name == n;
        if (!found) {
            res->error = "no silo named '" + n + "'";
            return;
        }
    }
    if (silos.empty()) {
        res->error = "no silos configured. Add one with 'bup silo add NAME HOST'.";
        return;
    }
    if (targets.empty()) {
        res->error = "no backup trees registered. Use 'bup include \"*\"' in a directory first.";
        return;
    }

    bool busy;
    int lock_fd = acquire_backup_lock(opt, out, &busy);
    if (lock_fd < 0) {
        res->lock_busy = busy;
        res->error = busy ? "another backup is already running" : "backup cancelled";
        return;
    }

    // One connection per silo, shared by all trees.
    std::vector<SiloLink> links(silos.size());
    for (size_t i = 0; i < silos.size(); i++) links[i].silo = &silos[i];

    res->ok = true;
    for (const std::string& target : targets) {
        if (opt.cancel && *opt.cancel) {
            res->ok = false;
            res->error = "backup cancelled";
            break;
        }
        TreeRunResult tr;
        tr.path = target;
        RuleChain chain;
        ScanResult scan;
        std::string err;
        if (!chain_for(g, target, &chain, &err)) {
            tr.error = err;
            out->error("bup: %s", err.c_str());
            res->ok = false;
            res->trees.push_back(tr);
            continue;
        }
        out->line("", "Scanning %s ...", native_path(target).c_str());
        if (!scan_tree(target, chain, &scan, &err, opt.cancel)) {
            tr.error = err;
            out->error("bup: %s", err.c_str());
            res->ok = false;
            res->trees.push_back(tr);
            continue;
        }
        for (const std::string& n : scan.notes) out->line("  skipped: ", "%s", n.c_str());
        out->line("", "%llu files (%s) in %zu directories, backing up to %zu silo(s)", (unsigned long long)scan.files,
                  human_bytes(scan.bytes).c_str(), scan.dirs.size(), silos.size());

        int64_t covered_before = backup_covered_since_ns(g, target);
        HashCache cache;
        tr.silos.resize(silos.size());
        std::vector<std::thread> threads;
        for (size_t i = 0; i < silos.size(); i++) {
            tr.silos[i].silo = silos[i].name;
            threads.emplace_back(backup_to_silo, &links[i], std::cref(scan), &cache, out,
                                 &tr.silos[i].stats, opt.cancel);
        }
        for (std::thread& t : threads) t.join();

        std::string root = tree_root_for(target);
        for (size_t i = 0; i < silos.size(); i++) {
            const BackupStats& st = tr.silos[i].stats;
            std::string pre = "[" + silos[i].name + "] ";
            if (st.ok) {
                out->line(pre, "backup complete: %llu files: %llu uploaded (%s), %llu deduplicated, %llu unchanged; "
                               "%llu archived; %llds",
                          (unsigned long long)st.files, (unsigned long long)st.uploaded,
                          human_bytes(st.bytes_uploaded).c_str(), (unsigned long long)st.linked,
                          (unsigned long long)st.unchanged, (unsigned long long)st.archived,
                          (long long)(st.finished - st.started));
            } else {
                out->line(pre, "BACKUP FAILED: %s", st.error.c_str());
                res->ok = false;
            }
            if (!root.empty()) {
                json rec = {{"started", st.started},     {"started_ns", st.started_ns}, {"finished", st.finished},
                            {"silo", silos[i].name},     {"path", native_path(target)},              {"ok", st.ok},
                            {"error", st.error},         {"files", st.files},           {"uploaded", st.uploaded},
                            {"linked", st.linked},       {"unchanged", st.unchanged},   {"updated", st.updated},
                            {"failed", st.failed},       {"archived", st.archived},     {"bytes", st.bytes_uploaded}};
                append_log(root, rec);
            }
        }
        notify_backup_state_changed(scan, covered_before);
        res->trees.push_back(tr);
    }
    for (SiloLink& l : links) silo_link_close(&l);
    os_close(lock_fd);
}

std::vector<SiloStatus> silo_statuses(const GlobalConfig& g, const std::vector<std::string>& trees)
{
    std::vector<SiloStatus> out;
    std::vector<std::vector<json>> logs;
    for (const std::string& t : trees) logs.push_back(read_logs_for(t));
    for (const SiloEntry& s : g.silos) {
        if (!s.enabled) continue;
        SiloStatus st;
        st.silo = s.name;
        st.never = trees.empty();
        bool first = true;
        for (size_t t = 0; t < trees.size(); t++) {
            const json* last_ok = nullptr;
            for (const json& r : logs[t]) {
                if (r.value("silo", std::string()) != s.name) continue;
                int64_t fin = r.value("finished", 0LL);
                if (fin >= st.last_attempt) {
                    st.last_attempt = fin;
                    st.last_attempt_ok = r.value("ok", false);
                    st.last_error = r.value("error", std::string());
                }
                if (r.value("ok", false)) last_ok = &r;
            }
            if (!last_ok) {
                st.never = true;
                continue;
            }
            int64_t fin = last_ok->value("finished", 0LL);
            int64_t started_ns = last_ok->value("started_ns", last_ok->value("started", 0LL) * 1000000000LL);
            if (first || fin < st.last_success) st.last_success = fin;
            if (first || started_ns < st.covered_since_ns) st.covered_since_ns = started_ns;
            first = false;
        }
        if (st.never) {
            st.last_success = 0;
            st.covered_since_ns = 0;
        }
        out.push_back(st);
    }
    return out;
}
