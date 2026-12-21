// When does bup_ui run an automatic backup? Pure logic, no GTK.
//
// A backup is due `interval_hours` after the last run that backed up every
// tree to every silo (immediately if that never happened). After a failed
// run, the next attempt waits at least `retry_minutes`. A due backup starts
// once the user has been idle for `idle_minutes`, so it does not compete
// with interactive work; if the user is never idle that long, it starts
// anyway once it is a full interval overdue.
#pragma once

#include "client/config.h"

#include <stdint.h>

#include <string>

struct ScheduleInput {
    ScheduleConfig cfg;
    int64_t now = 0;                 // unix seconds
    bool have_silos = false;
    bool have_trees = false;
    int64_t last_success = 0;        // every tree on every silo backed up as of this time; 0 = never
    int64_t last_attempt = 0;        // most recent run (any outcome); 0 = none
    bool last_attempt_failed = false;
    int64_t idle_seconds = -1;       // -1: idle time unknown (treated as idle)
};

struct ScheduleDecision {
    bool run = false;
    int64_t due_at = 0;  // 0 when automatic backups are not possible
    std::string reason;  // human-readable explanation of the decision
};

ScheduleDecision schedule_decide(const ScheduleInput& in);
