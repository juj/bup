#include "ui/idle.h"

#include <ApplicationServices/ApplicationServices.h>

int64_t session_idle_seconds(std::string* source)
{
    if (source) *source = "macOS";
    double s = CGEventSourceSecondsSinceLastEventType(kCGEventSourceStateCombinedSessionState, kCGAnyInputEventType);
    return s >= 0 ? (int64_t)s : -1;
}
