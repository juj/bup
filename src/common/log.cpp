#include "common/log.h"
#include "common/util.h"

#include <stdarg.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <mutex>

static FILE* g_log = nullptr;
static std::mutex g_log_mutex;
static std::string g_log_path;

void log_init(const char* tool, bool verbose)
{
    if (!verbose) return;
    std::string dir = bup_home_dir();
    make_dirs(dir, 0700);
    g_log_path = dir + "/debug_" + tool + ".log";
    g_log = fopen(g_log_path.c_str(), "a");
    if (!g_log) {
        fprintf(stderr, "warning: cannot open debug log %s\n", g_log_path.c_str());
        return;
    }
    log_msg(LOG_INFO, "---- %s %s started (pid %d) ----", tool, BUP_VERSION_STRING, (int)getpid());
}

void log_close()
{
    std::lock_guard<std::mutex> lk(g_log_mutex);
    if (g_log) fclose(g_log);
    g_log = nullptr;
}

bool log_enabled() { return g_log != nullptr; }
std::string log_file_path() { return g_log_path; }

void log_msg(LogLevel level, const char* fmt, ...)
{
    static const char* names[] = {"DEBUG", "INFO", "WARN", "ERROR"};
    if (!g_log) return;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);
    char tbuf[64];
    strftime(tbuf, sizeof tbuf, "%Y-%m-%d %H:%M:%S", &tm);

    std::lock_guard<std::mutex> lk(g_log_mutex);
    if (!g_log) return;
    fprintf(g_log, "%s.%03ld [%s] [tid %ld] ", tbuf, ts.tv_nsec / 1000000, names[level], (long)syscall(SYS_gettid));
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}
