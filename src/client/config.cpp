#include "client/config.h"
#include "common/util.h"
#include "common/wire.h"

#include <nlohmann/json.hpp>

using json = nlohmann::json;

std::string global_config_path() { return bup_home_dir() + "/config.json"; }

bool has_bup_dir(const std::string& dir)
{
    FileInfo fi;
    return os_stat(path_join(dir, ".bup"), false, &fi) && fi.kind == FK_DIR;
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
        std::string why = errno_str();
        if (os_exists(path)) {
            // Not the same as missing: saving would then wipe what is in there.
            *err = "cannot read " + native_path(path) + ": " + why;
            return false;
        }
        *j = json::object();
        return true;
    }
    try {
        *j = text.find_first_not_of(" \t\r\n") == std::string::npos ? json::object() : json::parse(text);
        if (!j->is_object()) throw std::runtime_error("top level must be an object");
    } catch (const std::exception& e) {
        *err = "invalid " + native_path(path) + ": " + e.what();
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
        cfg->roots.clear();
        for (const std::string& r : string_list(j, "roots")) cfg->roots.push_back(normalize_path(r));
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
        *err = "invalid " + native_path(cfg->path) + ": " + e.what();
        return false;
    }
    return true;
}

bool save_global_config(const GlobalConfig& cfg, std::string* err)
{
    json j = cfg.extra_json.empty() ? json::object() : json::parse(cfg.extra_json);
    j["machine_name"] = cfg.machine_name;
    j["global_ignore"] = cfg.global_ignore;
    j["roots"] = json::array();
    for (const std::string& r : cfg.roots) j["roots"].push_back(native_path(r));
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
        *err = "cannot write " + native_path(cfg.path) + ": " + errno_str();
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
    cfg->back_up_hidden.reset();
    if (j.contains("back_up_hidden")) {
        if (!j["back_up_hidden"].is_boolean()) {
            *err = "invalid " + native_path(cfg->path) + ": back_up_hidden must be true or false";
            return false;
        }
        cfg->back_up_hidden = j["back_up_hidden"].get<bool>();
    }
    json extra = j;
    extra.erase("include");
    extra.erase("ignore");
    extra.erase("back_up_hidden");
    cfg->extra_json = extra.dump();
    return true;
}

bool save_dir_config(const DirConfig& cfg, std::string* err)
{
    json j = cfg.extra_json.empty() ? json::object() : json::parse(cfg.extra_json);
    j["include"] = cfg.include;
    j["ignore"] = cfg.ignore;
    if (cfg.back_up_hidden) j["back_up_hidden"] = *cfg.back_up_hidden;
    std::string bupdir = path_join(cfg.dir, ".bup");
    bool created = !os_exists(bupdir);
    if (!make_dirs(bupdir, 0755)) {
        *err = "cannot create " + native_path(bupdir) + ": " + errno_str();
        return false;
    }
    if (created) os_set_hidden(bupdir);
    // ~/.bup/config.json also holds silo passwords; keep it private.
    FileInfo fi;
    int mode = os_stat(cfg.path, true, &fi) ? fi.mode : 0644;
    if (path_equal(cfg.path, global_config_path())) mode = 0600;
    if (!write_file_atomic(cfg.path, j.dump(2) + "\n", mode)) {
        *err = "cannot write " + native_path(cfg.path) + ": " + errno_str();
        return false;
    }
    return true;
}
