// Developer debug log: ~/.bup/debug_{tool}.log, enabled with --verbose.
#pragma once

#include "common/os.h"

#include <string>

enum LogLevel { LOG_DEBUG = 0, LOG_INFO = 1, LOG_WARN = 2, LOG_ERROR = 3 };

// Opens ~/.bup/debug_<tool>.log for appending when verbose is set.
// Without verbose, nothing is written to the log file.
void log_init(const char* tool, bool verbose);
void log_close();
bool log_enabled();
std::string log_file_path();

void log_msg(LogLevel level, const char* fmt, ...) BUP_PRINTF(2, 3);

#define LOGD(...) do { if (log_enabled()) log_msg(LOG_DEBUG, __VA_ARGS__); } while (0)
#define LOGI(...) do { if (log_enabled()) log_msg(LOG_INFO, __VA_ARGS__); } while (0)
#define LOGW(...) do { if (log_enabled()) log_msg(LOG_WARN, __VA_ARGS__); } while (0)
#define LOGE(...) do { if (log_enabled()) log_msg(LOG_ERROR, __VA_ARGS__); } while (0)
