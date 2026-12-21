#include "ui/schedule.h"
#include "common/util.h"

#include <algorithm>

static std::string minutes_text(int64_t seconds)
{
    int64_t m = (seconds + 59) / 60;
    if (m < 60) return std::to_string(m) + " min";
    return std::to_string(m / 60) + " h " + std::to_string(m % 60) + " min";
}

ScheduleDecision schedule_decide(const ScheduleInput& in)
{
    ScheduleDecision d;
    if (!in.cfg.enabled) {
        d.reason = "Automatic backups are turned off";
        return d;
    }
    if (!in.have_silos) {
        d.reason = "No silos configured";
        return d;
    }
    if (!in.have_trees) {
        d.reason = "No backup trees configured";
        return d;
    }
    int64_t interval = std::max<int64_t>(1, (int64_t)(in.cfg.interval_hours * 3600.0));
    d.due_at = in.last_success == 0 ? in.now : in.last_success + interval;
    if (in.last_attempt_failed && in.last_attempt > 0)
        d.due_at = std::max<int64_t>(d.due_at, in.last_attempt + (int64_t)std::max(1, in.cfg.retry_minutes) * 60);
    if (in.now < d.due_at) {
        d.reason = "Next backup " + format_local_time(d.due_at).substr(0, 16);
        return d;
    }
    int64_t need_idle = (int64_t)std::max(0, in.cfg.idle_minutes) * 60;
    bool overdue = in.last_success != 0 && in.now >= in.last_success + 2 * interval;
    if (in.idle_seconds >= 0 && in.idle_seconds < need_idle && !overdue) {
        d.reason = "Backup due; waiting until the computer has been idle for " + minutes_text(need_idle) +
                   " (idle " + minutes_text(in.idle_seconds) + ")";
        return d;
    }
    d.run = true;
    d.reason = overdue && in.idle_seconds >= 0 && in.idle_seconds < need_idle ? "Backup overdue" : "Backup due";
    return d;
}
