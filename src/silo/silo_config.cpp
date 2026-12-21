#include "silo/silo_config.h"
#include "common/tls.h"
#include "common/util.h"
#include "common/wire.h"

#include <nlohmann/json.hpp>

using json = nlohmann::json;

static const int PBKDF2_ITERATIONS = 200000;

std::string default_silo_config_path() { return bup_home_dir() + "/silo.json"; }

static std::string expand_home(const std::string& p)
{
    if (p.size() >= 1 && p[0] == '~' && (p.size() == 1 || p[1] == '/' || p[1] == '\\')) return home_dir() + p.substr(1);
    return p;
}

bool load_silo_config(const std::string& path, SiloConfig* cfg, std::string* err)
{
    std::string text;
    if (!read_whole_file(path, &text)) {
        *err = "cannot read " + native_path(path) + " (run 'bups init <root>' first)";
        return false;
    }
    try {
        json j = json::parse(text);
        cfg->path = path;
        cfg->name = j.value("name", local_hostname());
        cfg->root = expand_home(j.value("root", std::string()));
        cfg->bind = j.value("bind", std::string());
        cfg->port = (uint16_t)j.value("port", (int)BUP_DEFAULT_PORT);
        cfg->cert = expand_home(j.value("cert", bup_home_dir() + "/silo_cert.pem"));
        cfg->key = expand_home(j.value("key", bup_home_dir() + "/silo_key.pem"));
        cfg->users.clear();
        if (j.contains("users")) {
            for (auto& kv : j["users"].items()) {
                SiloUser u;
                u.salt_hex = kv.value().value("salt", "");
                u.hash_hex = kv.value().value("hash", "");
                u.iterations = kv.value().value("iterations", PBKDF2_ITERATIONS);
                cfg->users[kv.key()] = u;
            }
        }
    } catch (const std::exception& e) {
        *err = "invalid " + native_path(path) + ": " + e.what();
        return false;
    }
    if (cfg->root.empty()) {
        *err = native_path(path) + ": \"root\" is not set";
        return false;
    }
    cfg->root = normalize_path(cfg->root);
    cfg->cert = normalize_path(cfg->cert);
    cfg->key = normalize_path(cfg->key);
    return true;
}

bool save_silo_config(const SiloConfig& cfg, std::string* err)
{
    json j;
    j["name"] = cfg.name;
    j["root"] = native_path(cfg.root);
    j["bind"] = cfg.bind;
    j["port"] = cfg.port;
    j["cert"] = native_path(cfg.cert);
    j["key"] = native_path(cfg.key);
    j["users"] = json::object();
    for (auto& kv : cfg.users)
        j["users"][kv.first] = {{"salt", kv.second.salt_hex}, {"hash", kv.second.hash_hex}, {"iterations", kv.second.iterations}};
    make_dirs(path_dirname(cfg.path), 0700);
    if (!write_file_atomic(cfg.path, j.dump(2) + "\n", 0600)) {
        *err = "cannot write " + native_path(cfg.path);
        return false;
    }
    return true;
}

void silo_set_password(SiloConfig* cfg, const std::string& user, const std::string& password)
{
    SiloUser u;
    std::string salt = random_bytes(16);
    u.salt_hex = hex_encode(salt);
    u.iterations = PBKDF2_ITERATIONS;
    u.hash_hex = hex_encode(pbkdf2_sha256(password, salt, u.iterations));
    cfg->users[user] = u;
}

bool silo_check_password(const SiloConfig& cfg, const std::string& user, const std::string& password)
{
    auto it = cfg.users.find(user);
    // Hash anyway for unknown users so timing does not reveal account names.
    std::string salt = "bup-unknown-user";
    std::string expected(32, '\0');
    int iterations = PBKDF2_ITERATIONS;
    if (it != cfg.users.end()) {
        std::string s, h;
        if (!hex_decode(it->second.salt_hex, &s) || !hex_decode(it->second.hash_hex, &h)) return false;
        salt = s;
        expected = h;
        iterations = it->second.iterations > 0 ? it->second.iterations : PBKDF2_ITERATIONS;
    }
    std::string got = pbkdf2_sha256(password, salt, iterations);
    return constant_time_equal(got, expected) && it != cfg.users.end();
}
