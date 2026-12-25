// The settings window on macOS. Same tabs, dialogs and texts as gtk/panel.cpp.
// Dialogs are sheets: they do not block, but call back when they are done.
#include "ui/panel.h"
#include "client/session.h"
#include "common/log.h"
#include "common/net.h"
#include "common/tls.h"
#include "common/util.h"
#include "common/wire.h"
#include "ui/mac/ui_mac.h"
#include "ui/platform.h"

#include <stdlib.h>

#include <openssl/ssl.h>

#include <algorithm>
#include <memory>

static const int TABS = 4;
static const int MAX_LOG_LINES = 5000;
static const CGFloat GAP = 10, MARGIN = 16;

@interface BupPanel : NSObject <NSWindowDelegate, NSTableViewDataSource, NSTableViewDelegate, NSTextFieldDelegate>
@end

struct TreeRow {
    std::string dir, include, ignore, last;
};

struct Panel {
    App* app;
    BupPanel* ctl;
    NSWindow* win;
    NSTabView* tabs;

    NSTextField *silo_lines, *summary;
    std::vector<std::pair<int, std::string>> shown_lines;  // what silo_lines shows
    NSButton *backup_btn, *cancel_btn;
    NSTextView* log_view;
    int log_lines = 0;

    NSTableView* silo_table;
    std::vector<SiloEntry> silo_rows;
    NSButton *silo_edit_btn, *silo_test_btn, *silo_remove_btn;
    bool testing = false;

    NSTableView* tree_table;
    std::vector<TreeRow> tree_rows;
    NSButton *tree_edit_btn, *tree_open_btn, *tree_remove_btn;
    NSTextField* global_ignore;
    NSTextField* overlays_label;
    NSButton* overlays_btn;
    bool overlays_on = false;

    NSButton *sched_enabled, *sched_autostart;
    NSTextField *sched_interval, *sched_idle, *sched_info;
    NSStepper *interval_stepper, *idle_stepper;
    NSTimer* sched_timer;  // set while typed numbers are not saved yet
    bool updating = false;
};

// ---- helpers ----------------------------------------------------------------------

static NSString* ns(const std::string& s) { return [NSString stringWithUTF8String:s.c_str()] ?: @"?"; }

static std::string text_of(NSControl* c) { return c.stringValue.UTF8String; }

static std::string trimmed_text_of(NSControl* c)
{
    return [c.stringValue stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet].UTF8String;
}

static void set_text(NSTextField* f, const std::string& s)
{
    if (text_of(f) != s) f.stringValue = ns(s);
}

static std::string join_lines(const std::vector<std::string>& v, const char* sep = "\n")
{
    std::string out;
    for (const std::string& s : v) out += (out.empty() ? "" : sep) + s;
    return out;
}

static std::vector<std::string> split_lines(const std::string& text)
{
    std::vector<std::string> out;
    size_t i = 0;
    while (i <= text.size()) {
        size_t j = text.find('\n', i);
        if (j == std::string::npos) j = text.size();
        std::string line = text.substr(i, j - i);
        i = j + 1;
        size_t a = line.find_first_not_of(" \t\r"), b = line.find_last_not_of(" \t\r");
        if (a == std::string::npos) continue;
        line = line.substr(a, b - a + 1);
        if (line[0] == '#') continue;
        out.push_back(line);
    }
    return out;
}

// The window that a new dialog belongs to: the panel, or its open sheet.
static NSWindow* active_window(Panel* p)
{
    NSWindow* w = p->win;
    while (w.attachedSheet) w = w.attachedSheet;
    return w;
}

static void show_message(NSWindow* owner, NSAlertStyle style, const std::string& primary, const std::string& secondary = "")
{
    NSAlert* a = [NSAlert new];
    a.alertStyle = style;
    a.messageText = ns(primary);
    a.informativeText = ns(secondary);
    [a beginSheetModalForWindow:owner completionHandler:nil];
}

// Calls `done(checked)` if the user agrees, else `cancelled()`. With
// `check_text`, shows a check box.
static void confirm(NSWindow* owner, const std::string& primary, const std::string& secondary, const char* ok_label,
                    bool destructive, const std::string& check_text, std::function<void(bool checked)> done,
                    std::function<void()> cancelled = nullptr)
{
    NSAlert* a = [NSAlert new];
    a.messageText = ns(primary);
    a.informativeText = ns(secondary);
    NSButton* ok = [a addButtonWithTitle:@(ok_label)];
    NSButton* cancel = [a addButtonWithTitle:@"Cancel"];
    // Return must not agree by accident.
    ok.keyEquivalent = @"";
    ok.hasDestructiveAction = destructive;
    cancel.keyEquivalent = @"\033";
    if (!check_text.empty()) {
        a.showsSuppressionButton = YES;
        a.suppressionButton.title = ns(check_text);
    }
    [a beginSheetModalForWindow:owner
              completionHandler:^(NSModalResponse r) {
                bool checked = a.suppressionButton.state == NSControlStateValueOn;
                // After this sheet is gone, so that the next one can open.
                ui_post([=] {
                    if (r == NSAlertFirstButtonReturn) done(checked);
                    else if (cancelled) cancelled();
                });
              }];
}

static NSTextField* make_label(const std::string& text, bool dim = false, bool bold = false)
{
    NSTextField* l = [NSTextField wrappingLabelWithString:ns(text)];
    l.selectable = NO;
    if (dim) l.textColor = NSColor.secondaryLabelColor;
    if (bold) l.font = [NSFont boldSystemFontOfSize:NSFont.systemFontSize];
    [l setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow
                                forOrientation:NSLayoutConstraintOrientationHorizontal];
    [l setContentHuggingPriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationVertical];
    return l;
}

// One line that ends in "..." when there is no room.
static NSTextField* make_line(const std::string& text, NSLineBreakMode mode = NSLineBreakByTruncatingTail)
{
    NSTextField* l = [NSTextField labelWithString:ns(text)];
    l.lineBreakMode = mode;
    [l setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow
                                forOrientation:NSLayoutConstraintOrientationHorizontal];
    return l;
}

static NSButton* make_button(NSString* title, id target, SEL action)
{
    NSButton* b = [NSButton buttonWithTitle:title target:target action:action];
    [b setContentCompressionResistancePriority:NSLayoutPriorityRequired
                                forOrientation:NSLayoutConstraintOrientationHorizontal];
    return b;
}

static NSStackView* make_row(NSArray<NSView*>* views)
{
    NSStackView* s = [NSStackView stackViewWithViews:views];
    s.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    s.alignment = NSLayoutAttributeCenterY;
    s.spacing = 8;
    [s setHuggingPriority:NSLayoutPriorityDefaultHigh forOrientation:NSLayoutConstraintOrientationVertical];
    return s;
}

static NSStackView* make_column()
{
    NSStackView* s = [NSStackView new];
    s.orientation = NSUserInterfaceLayoutOrientationVertical;
    s.alignment = NSLayoutAttributeLeading;
    s.distribution = NSStackViewDistributionFill;
    s.spacing = GAP;
    s.edgeInsets = NSEdgeInsetsMake(MARGIN, MARGIN, MARGIN, MARGIN);
    return s;
}

// Adds a view as wide as the column.
static void add_wide(NSStackView* column, NSView* v)
{
    [column addArrangedSubview:v];
    [v.widthAnchor constraintEqualToAnchor:column.widthAnchor constant:-2 * MARGIN].active = YES;
}

static NSView* make_spacer()
{
    NSView* v = [NSView new];
    [v setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
    [v setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationVertical];
    return v;
}

// A multi-line text field for patterns or program output. Adds it to the
// column, where it takes the spare height.
static NSTextView* add_editor(NSStackView* column, const std::string& text, CGFloat min_height, bool editable)
{
    NSScrollView* scroll = [NSTextView scrollableTextView];
    scroll.borderType = NSBezelBorder;
    NSTextView* t = (NSTextView*)scroll.documentView;
    t.editable = editable;
    t.richText = NO;
    t.font = [NSFont monospacedSystemFontOfSize:NSFont.smallSystemFontSize weight:NSFontWeightRegular];
    t.textColor = NSColor.textColor;
    t.allowsUndo = editable;
    // These would change what the user types into other characters.
    t.automaticQuoteSubstitutionEnabled = NO;
    t.automaticDashSubstitutionEnabled = NO;
    t.automaticTextReplacementEnabled = NO;
    t.automaticSpellingCorrectionEnabled = NO;
    t.continuousSpellCheckingEnabled = NO;
    t.textContainerInset = NSMakeSize(2, 4);
    t.string = ns(text);
    [scroll setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationVertical];
    [scroll.heightAnchor constraintGreaterThanOrEqualToConstant:min_height].active = YES;
    add_wide(column, scroll);
    return t;
}

static NSTableView* add_table(Panel* p, NSStackView* column, NSArray<NSString*>* titles, const std::vector<CGFloat>& widths,
                              SEL double_click)
{
    NSTableView* t = [NSTableView new];
    for (NSUInteger i = 0; i < titles.count; i++) {
        NSTableColumn* c = [[NSTableColumn alloc] initWithIdentifier:titles[i]];
        c.title = titles[i];
        c.width = widths[i];
        c.minWidth = 40;
        [t addTableColumn:c];
    }
    t.usesAlternatingRowBackgroundColors = YES;
    t.columnAutoresizingStyle = NSTableViewUniformColumnAutoresizingStyle;
    t.dataSource = p->ctl;
    t.delegate = p->ctl;
    t.target = p->ctl;
    t.doubleAction = double_click;
    NSScrollView* scroll = [NSScrollView new];
    scroll.documentView = t;
    scroll.hasVerticalScroller = YES;
    scroll.borderType = NSBezelBorder;
    [scroll setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationVertical];
    [scroll.heightAnchor constraintGreaterThanOrEqualToConstant:100].active = YES;
    add_wide(column, scroll);
    return t;
}

static NSWindow* make_sheet(NSStackView* column, CGFloat width, CGFloat height)
{
    NSWindow* w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, width, height)
                                              styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskResizable
                                                backing:NSBackingStoreBuffered
                                                  defer:YES];
    w.releasedWhenClosed = NO;
    w.contentView = column;
    [column.widthAnchor constraintGreaterThanOrEqualToConstant:width].active = YES;
    return w;
}

// ---- controller ---------------------------------------------------------------------

struct SiloDialog;
static void silo_dialog_open(Panel* p, const SiloEntry* existing);
static void silo_dialog_ok(std::shared_ptr<SiloDialog> d);
static void silo_dialog_cancel(SiloDialog* d);
static void on_silo_toggled(Panel* p, NSInteger row, bool on);
static void on_silo_test(Panel* p);
static void on_silo_remove(Panel* p);
static void edit_rules(Panel* p, const std::string& dir);
static void on_tree_add(Panel* p);
static void on_tree_remove(Panel* p);
static void on_global_ignore(Panel* p);
static void on_overlays(Panel* p);
static void save_schedule(Panel* p);
static void on_autostart(Panel* p);
static NSView* table_cell(Panel* p, NSTableView* table, NSInteger col, NSInteger row);

static const SiloEntry* selected_silo(Panel* p)
{
    NSInteger i = p->silo_table.selectedRow;
    return i >= 0 && (size_t)i < p->silo_rows.size() ? &p->silo_rows[(size_t)i] : nullptr;
}

static const TreeRow* selected_tree(Panel* p)
{
    NSInteger i = p->tree_table.selectedRow;
    return i >= 0 && (size_t)i < p->tree_rows.size() ? &p->tree_rows[(size_t)i] : nullptr;
}

static void update_buttons(Panel* p)
{
    bool silo = selected_silo(p) != nullptr, tree = selected_tree(p) != nullptr;
    p->silo_edit_btn.enabled = silo;
    p->silo_test_btn.enabled = silo && !p->testing;
    p->silo_remove_btn.enabled = silo;
    p->tree_edit_btn.enabled = tree;
    p->tree_open_btn.enabled = tree;
    p->tree_remove_btn.enabled = tree;
}

@implementation BupPanel {
  @public
    Panel* p;
}

- (void)backupNow:(id)sender { app_start_backup(p->app, false); }
- (void)cancelBackup:(id)sender { app_cancel_backup(p->app); }

- (void)siloAdd:(id)sender { silo_dialog_open(p, nullptr); }
- (void)siloEdit:(id)sender
{
    if (const SiloEntry* s = selected_silo(p)) {
        SiloEntry copy = *s;
        silo_dialog_open(p, &copy);
    }
}
- (void)siloTest:(id)sender { on_silo_test(p); }
- (void)siloRemove:(id)sender { on_silo_remove(p); }
- (void)siloToggled:(NSButton*)sender
{
    // The config change reloads the table, which removes the check box.
    NSInteger row = [p->silo_table rowForView:sender];
    bool on = sender.state == NSControlStateValueOn;
    Panel* panel = p;
    ui_post([panel, row, on] { on_silo_toggled(panel, row, on); });
}

- (void)treeAdd:(id)sender { on_tree_add(p); }
- (void)treeEdit:(id)sender
{
    if (const TreeRow* t = selected_tree(p)) edit_rules(p, std::string(t->dir));
}
- (void)treeOpen:(id)sender
{
    if (const TreeRow* t = selected_tree(p)) [NSWorkspace.sharedWorkspace openURL:[NSURL fileURLWithPath:ns(t->dir)]];
}
- (void)treeRemove:(id)sender { on_tree_remove(p); }
- (void)globalIgnore:(id)sender { on_global_ignore(p); }
- (void)overlays:(id)sender { on_overlays(p); }
- (void)privacySettings:(id)sender
{
    [NSWorkspace.sharedWorkspace
        openURL:[NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_AllFiles"]];
}

- (void)scheduleChanged:(id)sender { save_schedule(p); }
- (void)stepperChanged:(NSStepper*)sender
{
    NSTextField* f = sender == p->interval_stepper ? p->sched_interval : p->sched_idle;
    f.integerValue = sender.integerValue;
    [self scheduleEdited];
}
- (void)autostartChanged:(id)sender { on_autostart(p); }

// Saves when the typing or clicking pauses.
- (void)scheduleEdited
{
    [p->sched_timer invalidate];
    Panel* panel = p;
    p->sched_timer = [NSTimer timerWithTimeInterval:1
                                            repeats:NO
                                              block:^(NSTimer*) {
                                                save_schedule(panel);
                                              }];
    [NSRunLoop.mainRunLoop addTimer:p->sched_timer forMode:NSRunLoopCommonModes];
}
- (void)controlTextDidChange:(NSNotification*)n { [self scheduleEdited]; }
- (void)controlTextDidEndEditing:(NSNotification*)n
{
    if (p->sched_timer) save_schedule(p);
}

- (NSInteger)numberOfRowsInTableView:(NSTableView*)t
{
    return (NSInteger)(t == p->silo_table ? p->silo_rows.size() : p->tree_rows.size());
}
- (NSView*)tableView:(NSTableView*)t viewForTableColumn:(NSTableColumn*)c row:(NSInteger)row
{
    return table_cell(p, t, [t.tableColumns indexOfObject:c], row);
}
- (void)tableViewSelectionDidChange:(NSNotification*)n
{
    if (!p->updating) update_buttons(p);
}

// Closing the window keeps bup running in the menu bar.
- (BOOL)windowShouldClose:(NSWindow*)w
{
    if (p->sched_timer) save_schedule(p);
    [w orderOut:nil];
    return NO;
}

@end

// ---- status tab ---------------------------------------------------------------------

static NSView* build_status_tab(Panel* p)
{
    NSStackView* c = make_column();
    p->silo_lines = make_label("");
    add_wide(c, p->silo_lines);
    p->summary = make_label("", true);
    add_wide(c, p->summary);
    p->backup_btn = make_button(@"Backup now", p->ctl, @selector(backupNow:));
    p->cancel_btn = make_button(@"Cancel backup", p->ctl, @selector(cancelBackup:));
    p->cancel_btn.hidden = YES;
    [c addArrangedSubview:make_row(@[ p->backup_btn, p->cancel_btn ])];
    add_wide(c, make_label("Backup activity", false, true));
    p->log_view = add_editor(c, "", 100, false);
    return c;
}

void panel_update_status(Panel* p)
{
    App* a = p->app;
    enum { PLAIN, RED, ORANGE, GREEN };
    std::vector<std::pair<int, std::string>> lines;
    if (!a->cfg_error.empty()) lines.push_back({RED, "Configuration error: " + a->cfg_error});
    if (a->statuses.empty()) lines.push_back({PLAIN, "No silos configured yet. Add one on the Silos tab."});
    for (const SiloStatus& s : a->statuses)
        lines.push_back({(s.last_attempt && !s.last_attempt_ok) ? RED : s.never ? ORANGE : GREEN, silo_status_line(s)});
    if (lines != p->shown_lines) {
        p->shown_lines = lines;
        NSArray<NSColor*>* colors = @[ NSColor.labelColor, NSColor.systemRedColor, NSColor.systemOrangeColor, NSColor.systemGreenColor ];
        NSMutableAttributedString* text = [NSMutableAttributedString new];
        NSFont* font = [NSFont systemFontOfSize:NSFont.systemFontSize];
        for (size_t i = 0; i < lines.size(); i++) {
            auto add = [&](NSString* s, NSColor* color) {
                [text appendAttributedString:[[NSAttributedString alloc]
                                                 initWithString:s
                                                     attributes:@{
                                                         NSForegroundColorAttributeName : color,
                                                         NSFontAttributeName : font
                                                     }]];
            };
            if (i) add(@"\n", NSColor.labelColor);
            // Coloured text is hard to read on a light background; a dot is not.
            if (lines[i].first != PLAIN) add(@"\u25CF ", colors[(NSUInteger)lines[i].first]);
            add(ns(lines[i].second), NSColor.labelColor);
        }
        p->silo_lines.attributedStringValue = text;
    }

    set_text(p->summary,
             trees_line(a->trees.size()) + ". " + (a->running ? "A backup is in progress." : a->decision.reason + "."));
    p->backup_btn.enabled = !a->running && !a->statuses.empty() && !a->trees.empty();
    p->cancel_btn.hidden = !a->running;

    // Schedule tab info line.
    std::string info = a->decision.reason + ".";
    if (a->idle_seconds >= 0)
        info += "\nIdle detection (" + a->idle_source + "): idle for " + std::to_string(a->idle_seconds / 60) + " min.";
    else
        info += "\nThe desktop does not report idle time; due backups start right away.";
    set_text(p->sched_info, info);
}

void panel_append_log(Panel* p, const std::string& line)
{
    NSTextStorage* s = p->log_view.textStorage;
    // Keep the view bounded.
    if (p->log_lines >= MAX_LOG_LINES) {
        NSString* all = s.string;
        NSUInteger end = 0;
        for (int i = 0; i < 1000 && end < all.length; i++) end = NSMaxRange([all lineRangeForRange:NSMakeRange(end, 0)]);
        [s deleteCharactersInRange:NSMakeRange(0, end)];
        p->log_lines -= 1000;
    }
    [s appendAttributedString:[[NSAttributedString alloc] initWithString:ns(line + "\n")
                                                              attributes:p->log_view.typingAttributes]];
    p->log_lines += 1 + (int)std::count(line.begin(), line.end(), '\n');
    [p->log_view scrollRangeToVisible:NSMakeRange(s.length, 0)];
}

void panel_clear_log(Panel* p)
{
    p->log_view.string = @"";
    p->log_lines = 0;
}

// ---- silos tab ---------------------------------------------------------------------

struct SiloDialog {
    Panel* p;
    NSWindow* win;
    NSTextField *name, *host, *port, *account, *password, *status;
    NSButton *enabled, *ok, *cancel;
    bool is_new;
    SiloEntry orig;
    bool closed = false;
};
typedef std::shared_ptr<SiloDialog> SiloDialogPtr;  // outlives the window if a login is still running

@interface BupSiloDialog : NSObject
@end
@implementation BupSiloDialog {
  @public
    SiloDialogPtr d;
}
- (void)ok:(id)sender { silo_dialog_ok(d); }
- (void)cancel:(id)sender { silo_dialog_cancel(d.get()); }
@end

static void silo_dialog_set_busy(SiloDialog* d, bool busy, const std::string& status)
{
    // Cancel stays enabled: it abandons the login.
    for (NSControl* c : {(NSControl*)d->name, (NSControl*)d->host, (NSControl*)d->port, (NSControl*)d->account,
                         (NSControl*)d->password, (NSControl*)d->enabled, (NSControl*)d->ok})
        c.enabled = !busy;
    set_text(d->status, status);
}

static void silo_dialog_cancel(SiloDialog* d)
{
    if (d->closed) return;
    d->closed = true;
    [d->p->win endSheet:d->win];
}

static void silo_dialog_save(SiloDialog* d, const SiloEntry& e)
{
    std::string err;
    std::string orig_name = d->is_new ? "" : d->orig.name;
    bool ok = app_modify_config(
        d->p->app,
        [&](GlobalConfig& g) {
            bool replaced = false;
            for (SiloEntry& s : g.silos)
                if (!orig_name.empty() && s.name == orig_name) {
                    s = e;
                    replaced = true;
                }
            if (!replaced) g.silos.push_back(e);
        },
        &err);
    if (!ok) {
        silo_dialog_set_busy(d, false, err);
        return;
    }
    panel_reload_lists(d->p);
    silo_dialog_cancel(d);
}

// Logs in and out. *err is empty on success.
static void try_login(const SiloEntry& e, std::string* silo_name, std::string* err)
{
    SSL_CTX* ctx = tls_client_ctx(err);
    Conn c;
    if (ctx && silo_connect(e, ctx, &c, silo_name, err)) {
        silo_disconnect(&c);
        err->clear();
    } else if (err->empty()) {
        *err = "cannot connect";
    }
    if (ctx) SSL_CTX_free(ctx);
}

static void silo_dialog_login(SiloDialogPtr d, SiloEntry e)
{
    silo_dialog_set_busy(d.get(), true, "Logging in to " + e.host + "...");
    auto err = std::make_shared<std::string>();
    run_async(
        [e, err] {
            std::string name;
            try_login(e, &name, err.get());
        },
        [d, e, err] {
            if (d->closed) return;
            if (err->empty()) silo_dialog_save(d.get(), e);
            else silo_dialog_set_busy(d.get(), false, "Login failed: " + *err);
        });
}

static void silo_dialog_ok(SiloDialogPtr d)
{
    SiloEntry e = d->orig;
    e.name = trimmed_text_of(d->name);
    e.host = trimmed_text_of(d->host);
    int port = atoi(text_of(d->port).c_str());
    e.account = trimmed_text_of(d->account);
    std::string pw = text_of(d->password);
    if (!pw.empty() || d->is_new) e.password = pw;
    e.enabled = d->enabled.state == NSControlStateValueOn;

    std::string problem;
    if (e.name.empty()) problem = "Give the silo a name.";
    else if (e.host.empty()) problem = "Enter the silo's host name or IP address.";
    else if (port < 1 || port > 65535) problem = "The port is a number from 1 to 65535.";
    else if (!valid_account_name(e.account)) problem = "The account name may contain letters, digits, '_', '-' and '.'.";
    else if (e.password.empty()) problem = "Enter the account password.";
    for (const SiloEntry& s : d->p->app->cfg.silos)
        if (s.name == e.name && (d->is_new || s.name != d->orig.name)) problem = "A silo with this name already exists.";
    if (!problem.empty()) {
        set_text(d->status, problem);
        return;
    }
    e.port = (uint16_t)port;

    if (!d->is_new && e.host == d->orig.host && e.port == d->orig.port && !e.fingerprint.empty()) {
        silo_dialog_login(d, e);
        return;
    }
    // New endpoint: fetch the certificate fingerprint and let the user confirm it.
    silo_dialog_set_busy(d.get(), true, "Connecting to " + e.host + "...");
    auto fp = std::make_shared<std::string>();
    auto err = std::make_shared<std::string>();
    run_async([e, fp, err] { silo_probe_fingerprint(e.host, e.port, fp.get(), err.get()); },
              [d, e, fp, err] {
                  if (d->closed) return;
                  if (fp->empty()) {
                      silo_dialog_set_busy(d.get(), false, "Cannot reach the silo: " + *err);
                      return;
                  }
                  silo_dialog_set_busy(d.get(), true, "Waiting for confirmation...");
                  std::string msg = "The silo at " + e.host + ":" + std::to_string(e.port) +
                                    " identifies itself with the certificate fingerprint\n\n" + *fp +
                                    "\n\nTo make sure you are connecting to your own silo, compare it with the "
                                    "output of 'bups fingerprint' on the silo machine.";
                  SiloEntry trusted = e;
                  trusted.fingerprint = *fp;
                  confirm(
                      d->win, "Trust this silo?", msg, "Trust", false, "",
                      [d, trusted](bool) {
                          if (!d->closed) silo_dialog_login(d, trusted);
                      },
                      [d] {
                          if (!d->closed) silo_dialog_set_busy(d.get(), false, "Silo not trusted.");
                      });
              });
}

static void silo_dialog_open(Panel* p, const SiloEntry* existing)
{
    if (p->win.attachedSheet) return;
    SiloDialogPtr d = std::make_shared<SiloDialog>();
    d->p = p;
    d->is_new = existing == nullptr;
    if (existing) d->orig = *existing;
    else {
        d->orig.port = BUP_DEFAULT_PORT;
        d->orig.account = p->app->cfg.machine_name;
        d->orig.enabled = true;
    }
    BupSiloDialog* ctl = [BupSiloDialog new];
    ctl->d = d;

    NSStackView* c = make_column();
    add_wide(c, make_label(d->is_new ? "Add silo" : "Edit silo", false, true));
    NSGridView* grid = [NSGridView gridViewWithNumberOfColumns:2 rows:0];
    grid.rowSpacing = 8;
    grid.columnSpacing = 8;
    grid.rowAlignment = NSGridRowAlignmentFirstBaseline;
    auto field = [&](NSString* label, NSTextField* f, const std::string& text, NSString* placeholder) {
        f.stringValue = ns(text);
        f.placeholderString = placeholder;
        f.accessibilityLabel = label;
        [grid addRowWithViews:@[ [NSTextField labelWithString:label], f ]];
        return f;
    };
    d->name = field(@"Name", [NSTextField new], d->orig.name, @"e.g. home");
    d->host = field(@"Host", [NSTextField new], d->orig.host, @"host name or IP address");
    d->port = field(@"Port", [NSTextField new], std::to_string(d->orig.port ? d->orig.port : BUP_DEFAULT_PORT), nil);
    d->account = field(@"Account", [NSTextField new], d->orig.account, nil);
    d->password = field(@"Password", [NSSecureTextField new], "", d->is_new ? nil : @"unchanged");
    d->enabled = [NSButton checkboxWithTitle:@"Back up to this silo" target:nil action:nil];
    d->enabled.state = d->orig.enabled ? NSControlStateValueOn : NSControlStateValueOff;
    [grid addRowWithViews:@[ NSGridCell.emptyContentView, d->enabled ]];
    [grid columnAtIndex:0].xPlacement = NSGridCellPlacementTrailing;
    add_wide(c, grid);
    add_wide(c, make_label("The account is created on the silo with 'bups adduser NAME'. The silo accepts uploads only; it "
                           "never lets this computer delete backups.",
                           true));
    d->status = make_label("");
    add_wide(c, d->status);
    d->cancel = make_button(@"Cancel", ctl, @selector(cancel:));
    d->cancel.keyEquivalent = @"\033";
    d->ok = make_button(d->is_new ? @"Add" : @"Save", ctl, @selector(ok:));
    d->ok.keyEquivalent = @"\r";
    add_wide(c, make_row(@[ make_spacer(), d->cancel, d->ok ]));
    d->win = make_sheet(c, 440, 10);
    d->win.initialFirstResponder = d->name;
    [p->win beginSheet:d->win
        completionHandler:^(NSModalResponse) {
          ctl->d.reset();  // also keeps `ctl` alive until here: buttons do not retain it
        }];
}

static void on_silo_remove(Panel* p)
{
    const SiloEntry* s = selected_silo(p);
    if (!s) return;
    std::string name = s->name;
    confirm(active_window(p), "Remove silo '" + name + "'?",
            "This computer stops backing up to it. Backups already stored on the silo are not deleted.", "Remove", true, "",
            [p, name](bool) {
                std::string err;
                if (!app_modify_config(
                        p->app,
                        [&](GlobalConfig& g) {
                            g.silos.erase(std::remove_if(g.silos.begin(), g.silos.end(),
                                                         [&](const SiloEntry& x) { return x.name == name; }),
                                          g.silos.end());
                        },
                        &err))
                    show_message(active_window(p), NSAlertStyleCritical, "Could not save the configuration", err);
                panel_reload_lists(p);
            });
}

static void on_silo_test(Panel* p)
{
    const SiloEntry* sel = selected_silo(p);
    if (!sel) return;
    SiloEntry s = *sel;
    p->testing = true;
    update_buttons(p);
    auto err = std::make_shared<std::string>();
    auto name = std::make_shared<std::string>();
    run_async([s, err, name] { try_login(s, name.get(), err.get()); },
              [p, s, err, name] {
                  p->testing = false;
                  update_buttons(p);
                  if (err->empty())
                      show_message(active_window(p), NSAlertStyleInformational, "Connection to '" + s.name + "' works",
                                   "Logged in to silo '" + *name + "' as '" + s.account + "'.");
                  else
                      show_message(active_window(p), NSAlertStyleCritical, "Cannot connect to '" + s.name + "'", *err);
              });
}

static void on_silo_toggled(Panel* p, NSInteger row, bool on)
{
    if (row < 0 || (size_t)row >= p->silo_rows.size()) return;
    std::string n = p->silo_rows[(size_t)row].name, err;
    if (!app_modify_config(
            p->app,
            [&](GlobalConfig& g) {
                for (SiloEntry& s : g.silos)
                    if (s.name == n) s.enabled = on;
            },
            &err))
        show_message(active_window(p), NSAlertStyleCritical, "Could not save the configuration", err);
    panel_reload_lists(p);
}

static NSView* build_silos_tab(Panel* p)
{
    NSStackView* c = make_column();
    add_wide(c, make_label("Every enabled silo receives a full copy of your backups. Silos run 'bups' on another computer, at "
                           "home or elsewhere.",
                           true));
    p->silo_table = add_table(p, c, @[ @"Enabled", @"Name", @"Address", @"Account", @"Certificate" ],
                              {55, 110, 170, 110, 220}, @selector(siloEdit:));
    p->silo_edit_btn = make_button(@"Edit...", p->ctl, @selector(siloEdit:));
    p->silo_test_btn = make_button(@"Test connection", p->ctl, @selector(siloTest:));
    p->silo_remove_btn = make_button(@"Remove", p->ctl, @selector(siloRemove:));
    [c addArrangedSubview:make_row(@[
        make_button(@"Add silo...", p->ctl, @selector(siloAdd:)), p->silo_edit_btn, p->silo_test_btn, p->silo_remove_btn
    ])];
    return c;
}

// ---- backup trees tab ------------------------------------------------------------

static const char* PATTERN_HELP =
    "One pattern per line, git style: '*.tmp' matches a name anywhere, 'docs/*.md' is relative to the folder, "
    "a trailing '/' matches folders only, '**' spans folders, and '!pattern' makes an exception.";

@interface BupSheet : NSObject
@property(strong) NSWindow* win;
@end
@implementation BupSheet
- (void)save:(id)sender { [self.win.sheetParent endSheet:self.win returnCode:NSModalResponseOK]; }
- (void)cancel:(id)sender { [self.win.sheetParent endSheet:self.win returnCode:NSModalResponseCancel]; }
@end

// Shows the filled-in column as a sheet with Save and Cancel buttons below.
static void run_save_sheet(Panel* p, NSStackView* c, CGFloat width, CGFloat height, NSView* focus,
                           std::function<void()> save)
{
    BupSheet* ctl = [BupSheet new];
    NSButton* cancel = make_button(@"Cancel", ctl, @selector(cancel:));
    cancel.keyEquivalent = @"\033";
    NSButton* ok = make_button(@"Save", ctl, @selector(save:));
    ok.keyEquivalent = @"\r";  // the editors take plain Return themselves
    add_wide(c, make_row(@[ make_spacer(), cancel, ok ]));
    ctl.win = make_sheet(c, width, height);
    ctl.win.initialFirstResponder = focus;
    [p->win beginSheet:ctl.win
        completionHandler:^(NSModalResponse r) {
          ctl.win = nil;  // also keeps `ctl` alive until here: buttons do not retain it
          // After this sheet is gone, so that a message can open.
          if (r == NSModalResponseOK) ui_post(save);
        }];
}

static void edit_rules(Panel* p, const std::string& dir)
{
    if (p->win.attachedSheet) return;
    DirConfig dc;
    std::string err;
    if (!load_dir_config(dir, &dc, &err)) {
        show_message(active_window(p), NSAlertStyleCritical, "Cannot read the backup rules", err);
        return;
    }
    NSStackView* c = make_column();
    NSTextField* title = make_line(native_path(dir), NSLineBreakByTruncatingMiddle);
    title.font = [NSFont boldSystemFontOfSize:NSFont.systemFontSize];
    add_wide(c, title);
    add_wide(c, make_label(PATTERN_HELP, true));
    add_wide(c, make_label("Back up (include):"));
    NSTextView* inc = add_editor(c, join_lines(dc.include), 90, true);
    add_wide(c, make_label("Leave out (ignore):"));
    NSTextView* ign = add_editor(c, join_lines(dc.ignore), 90, true);
    [inc.enclosingScrollView.heightAnchor constraintEqualToAnchor:ign.enclosingScrollView.heightAnchor].active = YES;
    run_save_sheet(p, c, 560, 440, inc, [p, dc, inc, ign]() mutable {
        dc.include = split_lines(inc.string.UTF8String);
        dc.ignore = split_lines(ign.string.UTF8String);
        std::string err;
        if (!save_dir_config(dc, &err))
            show_message(active_window(p), NSAlertStyleCritical, "Cannot save the backup rules", err);
        else if (dc.include.empty())
            show_message(active_window(p), NSAlertStyleWarning, "Nothing is selected for backup",
                         "Without include patterns, nothing in this folder is backed up. Use '*' to back up everything.");
        app_refresh(p->app);
        panel_reload_lists(p);
    });
}

static void add_tree(Panel* p, const std::string& dir)
{
    DirConfig dc;
    std::string err;
    bool ok = load_dir_config(dir, &dc, &err);
    if (ok && dc.include.empty()) {
        dc.include.push_back("*");
        ok = save_dir_config(dc, &err);
    }
    if (ok)
        ok = app_modify_config(
            p->app,
            [&](GlobalConfig& g) {
                for (const std::string& r : g.roots)
                    if (path_equal(r, dir)) return;
                g.roots.push_back(dir);
            },
            &err);
    if (!ok) show_message(active_window(p), NSAlertStyleCritical, "Cannot add the folder", err);
    panel_reload_lists(p);
}

static void on_tree_add(Panel* p)
{
    if (p->win.attachedSheet) return;
    NSOpenPanel* o = [NSOpenPanel openPanel];
    o.canChooseFiles = NO;
    o.canChooseDirectories = YES;
    o.canCreateDirectories = YES;
    o.message = @"Choose a folder to back up";
    o.prompt = @"Back up this folder";
    o.directoryURL = [NSURL fileURLWithPath:ns(home_dir())];
    [o beginSheetModalForWindow:p->win
              completionHandler:^(NSModalResponse r) {
                if (r != NSModalResponseOK || !o.URL) return;
                std::string dir = user_path(o.URL.fileSystemRepresentation);
                ui_post([p, dir] { add_tree(p, dir); });
              }];
}

static void on_tree_remove(Panel* p)
{
    const TreeRow* sel = selected_tree(p);
    if (!sel) return;
    std::string dir = sel->dir;
    confirm(active_window(p), "Stop backing up this folder?",
            native_path(dir) + "\n\nFiles already backed up stay on the silos.", "Stop backing up", true,
            "Also delete the backup rules in its .bup folder", [p, dir](bool delete_rules) {
                std::string err;
                if (!app_modify_config(
                        p->app,
                        [&](GlobalConfig& g) {
                            g.roots.erase(std::remove(g.roots.begin(), g.roots.end(), dir), g.roots.end());
                        },
                        &err))
                    show_message(active_window(p), NSAlertStyleCritical, "Could not save the configuration", err);
                else if (delete_rules) {
                    // Keep bup.log (history); drop the rules so the folder is no longer a backup tree.
                    std::string bupdir = path_join(dir, ".bup");
                    os_unlink(path_join(bupdir, "config.json"));
                    os_rmdir(bupdir);  // only succeeds when empty
                }
                app_refresh(p->app);
                panel_reload_lists(p);
            });
}

static void on_global_ignore(Panel* p)
{
    if (p->win.attachedSheet) return;
    NSStackView* c = make_column();
    add_wide(c, make_label("Global ignore patterns", false, true));
    add_wide(c, make_label("Left out of every backup tree, unless a tree's own rules make an exception with '!pattern'.", true));
    add_wide(c, make_label(PATTERN_HELP, true));
    NSTextView* ed = add_editor(c, join_lines(p->app->cfg.global_ignore), 160, true);
    run_save_sheet(p, c, 520, 360, ed, [p, ed] {
        std::vector<std::string> pats = split_lines(ed.string.UTF8String);
        std::string err;
        if (!app_modify_config(p->app, [&](GlobalConfig& g) { g.global_ignore = pats; }, &err))
            show_message(active_window(p), NSAlertStyleCritical, "Could not save the configuration", err);
        panel_reload_lists(p);
    });
}

static void show_overlays_row(Panel* p)
{
    set_text(p->overlays_label, p->overlays_on
                                    ? "The Finder shows the backup state on file icons (green: backed up, orange: changed)."
                                    : "The Finder can show the backup state on file icons.");
    p->overlays_btn.title = p->overlays_on ? @"Hide in Finder" : @"Show in Finder";
}

// It can also be changed in System Settings.
static void update_overlays_row(Panel* p)
{
    auto on = std::make_shared<bool>();
    run_async([on] { *on = overlays_enabled(); },
              [p, on] {
                  if (!p->overlays_btn.enabled) return;  // being changed
                  p->overlays_on = *on;
                  show_overlays_row(p);
              });
}

static void on_overlays(Panel* p)
{
    bool on = !p->overlays_on;
    p->overlays_btn.enabled = NO;
    auto err = std::make_shared<std::string>();
    run_async([on, err] { overlays_change(on, err.get()); },
              [p, on, err] {
                  p->overlays_btn.enabled = YES;
                  if (err->empty()) p->overlays_on = on;
                  else show_message(active_window(p), NSAlertStyleCritical, "Could not change the Finder icons", *err);
                  show_overlays_row(p);
              });
}

static NSView* build_trees_tab(Panel* p)
{
    NSStackView* c = make_column();
    add_wide(c, make_label("Folders backed up to your silos. Each keeps its rules in a .bup folder inside it; folders nested "
                           "inside another tree are covered by that tree.",
                           true));
    p->tree_table = add_table(p, c, @[ @"Folder", @"Backed up", @"Left out", @"Last backup" ], {250, 90, 120, 200},
                              @selector(treeEdit:));
    p->tree_edit_btn = make_button(@"Edit rules...", p->ctl, @selector(treeEdit:));
    p->tree_open_btn = make_button(@"Open folder", p->ctl, @selector(treeOpen:));
    p->tree_remove_btn = make_button(@"Stop backing up...", p->ctl, @selector(treeRemove:));
    [c addArrangedSubview:make_row(@[
        make_button(@"Add folder...", p->ctl, @selector(treeAdd:)), p->tree_edit_btn, p->tree_open_btn, p->tree_remove_btn
    ])];
    p->global_ignore = make_line("");
    [p->global_ignore setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
    add_wide(c, make_row(@[
        p->global_ignore, make_button(@"Global ignore patterns...", p->ctl, @selector(globalIgnore:))
    ]));
    p->overlays_label = make_label("", true);
    [p->overlays_label setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
    p->overlays_btn = make_button(@"Show in Finder", p->ctl, @selector(overlays:));
    add_wide(c, make_row(@[ p->overlays_label, p->overlays_btn ]));
    show_overlays_row(p);
    NSTextField* privacy = make_label("macOS protects some folders, such as Mail and Photos. To back them up, allow \"bup "
                                      "backup\" Full Disk Access.",
                                      true);
    [privacy setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
    add_wide(c, make_row(@[ privacy, make_button(@"Privacy settings...", p->ctl, @selector(privacySettings:)) ]));
    return c;
}

// ---- schedule tab ---------------------------------------------------------------------

static void save_schedule(Panel* p)
{
    [p->sched_timer invalidate];
    p->sched_timer = nil;
    bool enabled = p->sched_enabled.state == NSControlStateValueOn;
    int hours = std::max(1, std::min(168, atoi(text_of(p->sched_interval).c_str())));
    int idle = std::max(0, std::min(240, atoi(text_of(p->sched_idle).c_str())));
    std::string err;
    if (!app_modify_config(
            p->app,
            [&](GlobalConfig& g) {
                g.schedule.enabled = enabled;
                g.schedule.interval_hours = hours;
                g.schedule.idle_minutes = idle;
            },
            &err))
        show_message(active_window(p), NSAlertStyleCritical, "Could not save the schedule", err);
    panel_reload_lists(p);  // shows out-of-range numbers corrected
}

static void on_autostart(Panel* p)
{
    std::string err;
    if (!set_autostart(p->sched_autostart.state == NSControlStateValueOn, &err))
        show_message(active_window(p), NSAlertStyleCritical, "Could not change the login setting", err);
}

static NSView* build_schedule_tab(Panel* p)
{
    NSStackView* c = make_column();
    p->sched_enabled = [NSButton checkboxWithTitle:@"Back up automatically"
                                            target:p->ctl
                                            action:@selector(scheduleChanged:)];
    [c addArrangedSubview:p->sched_enabled];
    NSGridView* grid = [NSGridView gridViewWithNumberOfColumns:2 rows:0];
    grid.rowSpacing = 8;
    grid.columnSpacing = 8;
    grid.rowAlignment = NSGridRowAlignmentFirstBaseline;
    auto number = [&](NSString* label, NSString* unit, int lo, int hi, int step, NSStepper* __strong* stepper) {
        NSTextField* f = [NSTextField new];
        f.alignment = NSTextAlignmentRight;
        f.delegate = p->ctl;
        f.accessibilityLabel = label;
        [f.widthAnchor constraintEqualToConstant:56].active = YES;
        NSStepper* s = [NSStepper new];
        s.minValue = lo;
        s.maxValue = hi;
        s.increment = step;
        s.valueWraps = NO;
        s.target = p->ctl;
        s.action = @selector(stepperChanged:);
        *stepper = s;
        [grid addRowWithViews:@[ [NSTextField labelWithString:label], make_row(@[ f, s, [NSTextField labelWithString:unit] ]) ]];
        return f;
    };
    p->sched_interval = number(@"Back up every", @"hours", 1, 168, 1, &p->interval_stepper);
    p->sched_idle = number(@"Wait until the computer has been idle for", @"minutes", 0, 240, 5, &p->idle_stepper);
    [grid setContentHuggingPriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationHorizontal];
    add_wide(c, make_row(@[ grid, make_spacer() ]));
    add_wide(c, make_label("A due backup waits for you to step away from the computer, so it does not slow down your work. If "
                           "you never do, it runs anyway once it is a full interval late. After a failed backup, bup tries "
                           "again within an hour. bup cannot run while the Mac sleeps: choose a time shorter than the one "
                           "after which it goes to sleep.",
                           true));
    p->sched_info = make_label("");
    add_wide(c, p->sched_info);
    p->sched_autostart = [NSButton checkboxWithTitle:@"Start bup when I log in"
                                              target:p->ctl
                                              action:@selector(autostartChanged:)];
    [c addArrangedSubview:p->sched_autostart];
    [c addArrangedSubview:make_spacer()];
    return c;
}

// ---- lists ------------------------------------------------------------------------

static NSView* table_cell(Panel* p, NSTableView* table, NSInteger col, NSInteger row)
{
    std::string text;
    NSLineBreakMode mode = NSLineBreakByTruncatingTail;
    if (table == p->silo_table) {
        if ((size_t)row >= p->silo_rows.size()) return nil;
        const SiloEntry& s = p->silo_rows[(size_t)row];
        if (col == 0) {
            NSButton* b = [NSButton checkboxWithTitle:@"" target:p->ctl action:@selector(siloToggled:)];
            b.state = s.enabled ? NSControlStateValueOn : NSControlStateValueOff;
            b.accessibilityLabel = ns("Back up to " + s.name);
            return b;
        }
        text = col == 1 ? s.name : col == 2 ? s.host + ":" + std::to_string(s.port) : col == 3 ? s.account : s.fingerprint;
    } else {
        if ((size_t)row >= p->tree_rows.size()) return nil;
        const TreeRow& t = p->tree_rows[(size_t)row];
        text = col == 0 ? native_path(t.dir) : col == 1 ? t.include : col == 2 ? t.ignore : t.last;
        if (col == 0) mode = NSLineBreakByTruncatingMiddle;
    }
    NSTextField* l = make_line(text, mode);
    l.toolTip = ns(text);
    NSTableCellView* cell = [NSTableCellView new];
    [cell addSubview:l];
    cell.textField = l;
    l.translatesAutoresizingMaskIntoConstraints = NO;
    [NSLayoutConstraint activateConstraints:@[
        [l.leadingAnchor constraintEqualToAnchor:cell.leadingAnchor constant:2],
        [l.trailingAnchor constraintEqualToAnchor:cell.trailingAnchor constant:-2],
        [l.centerYAnchor constraintEqualToAnchor:cell.centerYAnchor],
    ]];
    return cell;
}

static void reload_table(NSTableView* t, NSInteger select)
{
    [t reloadData];
    if (select >= 0) [t selectRowIndexes:[NSIndexSet indexSetWithIndex:(NSUInteger)select] byExtendingSelection:NO];
    else [t deselectAll:nil];
}

void panel_reload_lists(Panel* p)
{
    App* a = p->app;
    p->updating = true;

    std::string keep_silo, keep_tree;
    if (const SiloEntry* s = selected_silo(p)) keep_silo = s->name;
    if (const TreeRow* t = selected_tree(p)) keep_tree = t->dir;

    p->silo_rows = a->cfg.silos;
    NSInteger select = -1;
    for (size_t i = 0; i < p->silo_rows.size(); i++)
        if (!keep_silo.empty() && p->silo_rows[i].name == keep_silo) select = (NSInteger)i;
    reload_table(p->silo_table, select);

    std::vector<std::string> roots = a->cfg.roots;
    std::sort(roots.begin(), roots.end());
    p->tree_rows.clear();
    select = -1;
    for (const std::string& r : roots) {
        TreeRow row;
        row.dir = r;
        row.last = "folder missing";
        if (has_bup_dir(r)) {
            DirConfig dc;
            std::string err;
            load_dir_config(r, &dc, &err);
            row.include = join_lines(dc.include, " ");
            row.ignore = join_lines(dc.ignore, " ");
            row.last.clear();
            for (const SiloStatus& s : silo_statuses(a->cfg, {r}))
                row.last += (row.last.empty() ? "" : ",  ") + s.silo + ": " +
                            (s.never ? "never" : format_minutes(s.last_success));
        }
        if (r == keep_tree) select = (NSInteger)p->tree_rows.size();
        p->tree_rows.push_back(row);
    }
    reload_table(p->tree_table, select);
    set_text(p->global_ignore, "Left out everywhere: " + (a->cfg.global_ignore.empty()
                                                              ? std::string("(nothing)")
                                                              : join_lines(a->cfg.global_ignore, "  ")));

    const ScheduleConfig& sc = a->cfg.schedule;
    if (!p->sched_timer) {
        p->sched_enabled.state = sc.enabled ? NSControlStateValueOn : NSControlStateValueOff;
        set_text(p->sched_interval, std::to_string(std::max(1, std::min(168, (int)(sc.interval_hours + 0.5)))));
        set_text(p->sched_idle, std::to_string(sc.idle_minutes));
        p->interval_stepper.integerValue = p->sched_interval.integerValue;
        p->idle_stepper.integerValue = p->sched_idle.integerValue;
    }
    for (NSControl* c : {(NSControl*)p->sched_interval, (NSControl*)p->sched_idle, (NSControl*)p->interval_stepper,
                         (NSControl*)p->idle_stepper})
        c.enabled = sc.enabled;
    p->sched_autostart.state = autostart_enabled() ? NSControlStateValueOn : NSControlStateValueOff;
    p->updating = false;
    update_buttons(p);
}

// ---- window -------------------------------------------------------------------------

Panel* panel_create(App* a)
{
    Panel* p = new Panel();
    p->app = a;
    p->ctl = [BupPanel new];
    p->ctl->p = p;
    p->win = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 780, 540)
                                         styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                   NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                           backing:NSBackingStoreBuffered
                                             defer:YES];
    p->win.title = @"bup backup";
    p->win.releasedWhenClosed = NO;
    p->win.delegate = p->ctl;
    p->win.contentMinSize = NSMakeSize(680, 440);
    // Opens on the desktop the user is looking at, not where it was last.
    p->win.collectionBehavior = NSWindowCollectionBehaviorMoveToActiveSpace;

    p->tabs = [NSTabView new];
    NSView* pages[TABS] = {build_status_tab(p), build_silos_tab(p), build_trees_tab(p), build_schedule_tab(p)};
    NSArray<NSString*>* titles = @[ @"Status", @"Silos", @"Backup trees", @"Schedule" ];
    for (int i = 0; i < TABS; i++) {
        NSTabViewItem* it = [[NSTabViewItem alloc] initWithIdentifier:titles[(NSUInteger)i]];
        it.label = titles[(NSUInteger)i];
        it.view = pages[i];
        [p->tabs addTabViewItem:it];
    }
    NSView* content = p->win.contentView;
    [content addSubview:p->tabs];
    p->tabs.translatesAutoresizingMaskIntoConstraints = NO;
    [NSLayoutConstraint activateConstraints:@[
        [p->tabs.leadingAnchor constraintEqualToAnchor:content.leadingAnchor constant:12],
        [p->tabs.trailingAnchor constraintEqualToAnchor:content.trailingAnchor constant:-12],
        [p->tabs.topAnchor constraintEqualToAnchor:content.topAnchor constant:12],
        [p->tabs.bottomAnchor constraintEqualToAnchor:content.bottomAnchor constant:-12],
    ]];
    [p->win center];
    return p;
}

void panel_present(Panel* p, PanelTab tab, const std::string&)
{
    if (!p->win.attachedSheet) [p->tabs selectTabViewItemAtIndex:(NSInteger)tab];
    update_overlays_row(p);
    if (p->win.miniaturized) [p->win deminiaturize:nil];
    // The replacement in macOS 14 leaves the window behind others when the
    // request comes from another process (bup_ui started again).
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    [NSApp activateIgnoringOtherApps:YES];
#pragma clang diagnostic pop
    [p->win makeKeyAndOrderFront:nil];
}

bool panel_save_screenshots(Panel* p, const std::string& dir)
{
    static const char* names[] = {"status", "silos", "trees", "schedule"};
    bool ok = true;
    for (int i = 0; i < TABS; i++) {
        [p->tabs selectTabViewItemAtIndex:i];
        [p->win layoutIfNeeded];
        ui_pump_events();
        // The frame view, which includes the window's background.
        NSView* v = p->win.contentView.superview;
        NSBitmapImageRep* rep = [v bitmapImageRepForCachingDisplayInRect:v.bounds];
        [v cacheDisplayInRect:v.bounds toBitmapImageRep:rep];
        NSData* png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
        ok = [png writeToFile:ns(dir + "/panel_" + names[i] + ".png") atomically:YES] && ok;
    }
    return ok;
}
