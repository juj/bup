// bup_silo network server.
#pragma once

#include <signal.h>
#include <stdint.h>

#include <atomic>
#include <string>

struct ServerOptions {
    std::string config_path;
    int port_override = -1;              // -1: use config
    std::string port_file;               // if set, the bound port is written here (tests)
    int idle_timeout_ms = 10 * 60 * 1000;
    int max_sessions = 64;
};

// Runs until *stop becomes true (signal handler). Returns a process exit code.
int run_server(const ServerOptions& opt, std::atomic<bool>* stop);
