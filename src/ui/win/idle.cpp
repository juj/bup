#include "ui/idle.h"

#include <windows.h>

int64_t session_idle_seconds(std::string* source)
{
    LASTINPUTINFO li = {sizeof li, 0};
    if (!GetLastInputInfo(&li)) return -1;
    if (source) *source = "Windows";
    return (int64_t)((DWORD)(GetTickCount() - li.dwTime) / 1000);  // DWORD arithmetic survives the 49-day wrap
}
