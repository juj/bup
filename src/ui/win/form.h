// Minimal window layout for the settings window and its dialogs: a form is a
// column of rows, a row is a line of controls. Sizes are in 96-dpi pixels and
// scale with the monitor the window is on.
#pragma once

#include <windows.h>

#include <functional>
#include <set>
#include <string>
#include <vector>

enum CellKind { CELL_LABEL, CELL_BUTTON, CELL_CHECK, CELL_FIELD, CELL_SILOS };
static const int WIDTH_AUTO = 0;   // as wide as the text
static const int WIDTH_FILL = -1;  // shares what is left in the row

struct Cell {
    HWND hwnd;
    CellKind kind;
    int width;
    int gap;  // to the previous cell
};

struct Row {
    std::vector<Cell> cells;
    int above;       // space above the row
    int min_height;  // 0: from the contents
    bool grow;       // takes the leftover height
};

struct StatusLine {
    COLORREF color;  // of the dot; CLR_INVALID: no dot
    std::string text;
};

// A form is either a top-level window or a page inside one. Pages pass
// WM_COMMAND, WM_NOTIFY and WM_CLOSE handling to their top-level window.
struct Form {
    HWND hwnd = nullptr;
    int dpi = 96;
    HFONT font = nullptr, bold = nullptr, mono = nullptr;
    int margin = 16;
    std::vector<Row> rows;
    std::set<HWND> dim, bold_set, mono_set, shield;  // text styles; buttons with an elevation shield
    std::vector<StatusLine> silo_lines;  // content of the CELL_SILOS control
    HWND last_focus = nullptr;
    int default_id = 0;  // button pressed by Enter
    int min_width = 0, min_height = 0;
    std::function<void(int id, int code, HWND ctl)> on_command;
    std::function<LRESULT(NMHDR*)> on_notify;
    std::function<void()> on_close;
    std::function<void()> on_layout;  // after the rows are placed
    std::function<void(UINT_PTR)> on_timer;
};

// Creates the window, hidden. `parent` is the owner of a top-level form, the
// parent of a page.
void form_create(Form* f, const std::string& title, HWND parent, bool page);
void form_destroy(Form* f);
void form_layout(Form* f);
// Height the client area needs at its current width, in physical pixels.
int form_needed_height(Form* f, int client_width);
// Sizes a top-level form to `width` (96-dpi) and the height its rows need
// (at least `height`), centered on the owner or the screen.
void form_size_and_center(Form* f, int width, int height);
// Makes the window taller if its contents no longer fit.
void form_grow_to_fit(Form* f);
int form_px(const Form* f, int v);
// Shows the form and handles messages until *done.
void form_run_modal(Form* f, const bool* done);

Row* form_row(Form* f, int above = 10, int min_height = 0, bool grow = false);
HWND form_label(Form* f, const std::string& text, int width = WIDTH_FILL, DWORD style = 0, int gap = 8);
HWND form_dim_label(Form* f, const std::string& text);
HWND form_button(Form* f, const std::string& text, int id);
HWND form_check(Form* f, const std::string& text, int id, bool checked);
HWND form_edit(Form* f, const std::string& text, int width = WIDTH_FILL, DWORD style = 0, int id = 0);
HWND form_editor(Form* f, const std::string& text, int id = 0, DWORD style = ES_WANTRETURN);
// Number field with up/down arrows.
HWND form_number(Form* f, int value, int lo, int hi, int step, int id = 0);
HWND form_list(Form* f, int id, bool checkboxes);
HWND form_silo_lines(Form* f);

std::string ctl_text(HWND h);
void ctl_set_text(HWND h, const std::string& text);  // no-op if unchanged
bool ctl_checked(HWND h);
