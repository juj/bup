// bup_ui configuration and status window.
#pragma once

#include "ui/app.h"

#include <string>

Panel* panel_create(App* a);
void panel_present(Panel* p, PanelTab tab, const std::string& activation_token);

// Status tab: per-silo state, schedule, buttons. Cheap; called on every refresh.
void panel_update_status(Panel* p);
// Silo list, tree list and schedule settings from a.cfg.
void panel_reload_lists(Panel* p);

void panel_append_log(Panel* p, const std::string& line);
void panel_clear_log(Panel* p);

// Renders every tab to <dir>/panel_<tab>.png.
bool panel_save_screenshots(Panel* p, const std::string& dir);
