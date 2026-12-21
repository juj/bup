#include "client/config.h"
#include "common/util.h"
#include "common/wire.h"

#include <sys/stat.h>

#include <nlohmann/json.hpp>

using json = nlohmann::json;

std::string global_config_path() { return bup_home_dir() + "/config.json"; }

bool has_bup_dir(const std::string& dir)
{
    struct stat st;
    return lstat(path_join(dir, ".bup").c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

static std::vector<std::string> string_list(const json& j, const char* key)
{
    std::vector<std::string> out;
    if (j.contains(key) && j[key].is_array())
        for (auto& v : j[key])
            if (v.is_string()) out.push_back(v.get<std::string>());
    return out;
}

static bool parse_file(const std::string& path, json* j, bool* exists, std::string* err)
{
    std::string text;
    *exists = read_whole_file(path, &text);
    if (!*exists) {
        *j = json::object();
        return true;
    }
    try {
        *j = text.find_first_not_of(" \t\r\n") == std::string::npos ? json::object() : json::parse(text);
        if (!j->is_object()) throw std::runtime_error("top level must be an object");
    } catch (const std::exception& e) {
        *err = "invalid " + path + ": " + e.what();
        return false;
    }
    return true;
}

bool load_global_config(GlobalConfig* cfg, std::string* err)
{
    cfg->path = global_config_path();
    json j;
    bool exists;
    if (!parse_file(cfg->path, &j, &exists, err)) return false;
    try {
        cfg->machine_name = j.value("machine_name", local_hostname());
        cfg->global_ignore = string_list(j, "global_ignore");
        cfg->roots = string_list(j, "roots");
        cfg->schedule = ScheduleConfig();
        if (j.contains("schedule") && j["schedule"].is_object()) {
            const json& s = j["schedule"];
            cfg->schedule.enabled = s.value("enabled", cfg->schedule.enabled);
            cfg->schedule.interval_hours = s.value("interval_hours", cfg->schedule.interval_hours);
            cfg->schedule.idle_minutes = s.value("idle_minutes", cfg->schedule.idle_minutes);
            cfg->schedule.retry_minutes = s.value("retry_minutes", cfg->schedule.retry_minutes);
        }
        cfg->silos.clear();
        if (j.contains("silos") && j["silos"].is_array()) {
            for (auto& s : j["silos"]) {
                SiloEntry e;
                e.name = s.value("name", "");
                e.host = s.value("host", "");
                e.port = (uint16_t)s.value("port", (int)BUP_DEFAULT_PORT);
                e.account = s.value("account", cfg->machine_name);
                e.password = s.value("password", "");
                e.fingerprint = s.value("fingerprint", "");
                e.enabled = s.value("enabled", true);
                cfg->silos.push_back(e);
            }
        }
        json extra = j;
        for (const char* k : {"machine_name", "global_ignore", "roots", "silos", "schedule"}) extra.erase(k);
        cfg->extra_json = extra.dump();
    } catch (const std::exception& e) {
        *err = "invalid " + cfg->path + ": " + e.what();
        return false;
    }
    return true;
}

bool save_global_config(const GlobalConfig& cfg, std::string* err)
{
    json j = cfg.extra_json.empty() ? json::object() : json::parse(cfg.extra_json);
    j["machine_name"] = cfg.machine_name;
    j["global_ignore"] = cfg.global_ignore;
    j["roots"] = cfg.roots;
    j["schedule"] = {{"enabled", cfg.schedule.enabled},
                     {"interval_hours", cfg.schedule.interval_hours},
                     {"idle_minutes", cfg.schedule.idle_minutes},
                     {"retry_minutes", cfg.schedule.retry_minutes}};
    j["silos"] = json::array();
    for (const SiloEntry& s : cfg.silos)
        j["silos"].push_back({{"name", s.name},
                              {"host", s.host},
                              {"port", s.port},
                              {"account", s.account},
                              {"password", s.password},
                              {"fingerprint", s.fingerprint},
                              {"enabled", s.enabled}});
    make_dirs(path_dirname(cfg.path), 0700);
    // Holds silo passwords: owner-only.
    if (!write_file_atomic(cfg.path, j.dump(2) + "\n", 0600)) {
        *err = "cannot write " + cfg.path + ": " + errno_str();
        return false;
    }
    return true;
}

bool load_dir_config(const std::string& dir, DirConfig* cfg, std::string* err)
{
    cfg->dir = dir;
    cfg->path = path_join(path_join(dir, ".bup"), "config.json");
    json j;
    bool exists;
    if (!parse_file(cfg->path, &j, &exists, err)) return false;
    cfg->include = string_list(j, "include");
    cfg->ignore = string_list(j, "ignore");
    json extra = j;
    extra.erase("include");
    extra.erase("ignore");
    cfg->extra_json = extra.dump();
    return true;
}

bool save_dir_config(const DirConfig& cfg, std::string* err)
{
    json j = cfg.extra_json.empty() ? json::object() : json::parse(cfg.extra_json);
    j["include"] = cfg.include;
    j["ignore"] = cfg.ignore;
    std::string bupdir = path_join(cfg.dir, ".bup");
    if (!make_dirs(bupdir, 0755)) {
        *err = "cannot create " + bupdir + ": " + errno_str();
        return false;
    }
    // ~/.bup/config.json also holds silo passwords; keep it private.
    struct stat st;
    int mode = stat(cfg.path.c_str(), &st) == 0 ? (int)(st.st_mode & 0777) : 0644;
    if (!write_file_atomic(cfg.path, j.dump(2) + "\n", mode)) {
        *err = "cannot write " + cfg.path + ": " + errno_str();
        return false;
    }
    return true;
}
