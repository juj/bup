// The little that the shared daemon logic (app.cpp) needs from the UI
// toolkit's event loop. Implemented in gtk/main.cpp, win/main.cpp and
// mac/main.mm.
#pragma once

#include <functional>

// Runs `fn` on the UI thread soon. Callable from any thread.
void ui_post(std::function<void()> fn);
// Handles pending events without waiting.
void ui_pump_events();
// Ends the event loop, and with it the program.
void ui_quit();
