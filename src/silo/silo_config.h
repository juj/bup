// bup_silo configuration: ~/.bup/silo.json
//
// {
//   "name":  "homesilo",                 // shown to clients
//   "root":  "/srv/bup",                 // where backups are stored
//   "bind":  "",                         // listen address ("" = all interfaces)
//   "port":  47474,
//   "cert":  "~/.bup/silo_cert.pem",
//   "key":   "~/.bup/silo_key.pem",
//   "users": { "JOHN": { "salt": "<hex>", "hash": "<hex>", "iterations": 200000 } }
// }
//
// Each account name is also the top-level directory of that client's backups
// in the silo root (<root>/JOHN/...).
#pragma once

#include <stdint.h>

#include <map>
#include <string>

struct SiloUser {
    std::string salt_hex;
    std::string hash_hex;
    int iterations = 0;
};

struct SiloConfig {
    std::string path;
    std::string name;
    std::string root;
    std::string bind;
    uint16_t port = 0;
    std::string cert;
    std::string key;
    std::map<std::string, SiloUser> users;
};

std::string default_silo_config_path();
bool load_silo_config(const std::string& path, SiloConfig* cfg, std::string* err);
bool save_silo_config(const SiloConfig& cfg, std::string* err);

void silo_set_password(SiloConfig* cfg, const std::string& user, const std::string& password);
bool silo_check_password(const SiloConfig& cfg, const std::string& user, const std::string& password);
