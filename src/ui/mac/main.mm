// bup_ui for macOS: persistent backup daemon with a menu bar icon and
// settings window.
#include "common/log.h"
#include "common/util.h"
#include "common/wire.h"
#include "ui/app.h"
#include "ui/mac/finder_ipc.h"
#include "ui/mac/ui_mac.h"
#include "ui/panel.h"
#include "ui/platform.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <algorithm>
#include <deque>
#include <mutex>
#include <thread>

static App* g_app;
static std::mutex g_post_mu;
static std::deque<std::function<void()>> g_posted;

static void usage()
{
    printf(
        "usage: bup_ui [options]\n"
        "\n"
        "Runs bup in the background: a menu bar icon shows the backup state, backups run\n"
        "automatically on the configured schedule, and the window manages silos,\n"
        "backup trees and the schedule. Only one bup_ui runs per user; starting it\n"
        "again opens the window of the running one.\n"
        "\n"
        "options:\n"
        "  --background     start without opening the window (used at login)\n"
        "  --install        install \"bup backup\" in ~/Applications and start it at login\n"
        "  --uninstall      remove both again\n"
        "  --install-overlays, --uninstall-overlays\n"
        "                   show the backup state on file icons in the Finder, or stop it\n"
        "  --verbose        write a debug log to ~/.bup/debug_bup_ui.log\n"
        "  --version        print version information\n");
}

// ---- ui/platform.h, ui_mac.h --------------------------------------------------------

static void run_posted();

// Not the main dispatch queue: that one stands still while a function on it
// runs a nested event loop, as app_quit() does.
static void wake_up()
{
    CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{
      run_posted();
    });
    CFRunLoopWakeUp(CFRunLoopGetMain());
}

static void run_posted()
{
    for (;;) {
        std::function<void()> fn;
        bool more;
        {
            std::lock_guard<std::mutex> lk(g_post_mu);
            if (g_posted.empty()) return;
            fn = std::move(g_posted.front());
            g_posted.pop_front();
            more = !g_posted.empty();
        }
        if (more) wake_up();  // in case fn() runs a nested event loop
        fn();
    }
}

void ui_post(std::function<void()> fn)
{
    {
        std::lock_guard<std::mutex> lk(g_post_mu);
        g_posted.push_back(std::move(fn));
    }
    wake_up();
}

void run_async(std::function<void()> work, std::function<void()> done)
{
    std::thread([work = std::move(work), done = std::move(done)]() mutable {
        work();
        // Moved: `done` may hold the last reference to a window, which must
        // be released on the UI thread.
        ui_post(std::move(done));
    }).detach();
}

void ui_pump_events()
{
    @autoreleasepool {
        while (NSEvent* e = [NSApp nextEventMatchingMask:NSEventMaskAny
                                               untilDate:NSDate.distantPast
                                                  inMode:NSDefaultRunLoopMode
                                                 dequeue:YES])
            [NSApp sendEvent:e];
    }
}

static void shut_down()
{
    App* a = g_app;
    if (a->worker.joinable()) {
        if (a->running) a->worker.detach();
        else a->worker.join();
    }
    tray_destroy(a->tray);
    finder_stop();
    log_close();
    fflush(stdout);
    // Skip static destructors: a detached worker may still be using them.
    _exit(0);
}

void ui_quit() { shut_down(); }

// ---- application --------------------------------------------------------------------

static void on_tick()
{
    app_refresh(g_app);
    if (g_app->decision.run && !g_app->running) {
        LOGI("schedule: %s", g_app->decision.reason.c_str());
        app_start_backup(g_app, true);
    }
}

@interface BupAppDelegate : NSObject <NSApplicationDelegate>
@end

@implementation BupAppDelegate

// Opened again from the Finder, Spotlight or the Dock.
- (BOOL)applicationShouldHandleReopen:(NSApplication*)sender hasVisibleWindows:(BOOL)visible
{
    app_open_panel(g_app, TAB_STATUS);
    return NO;
}

// Logging off or shutting down (Quit goes through app_quit()). The silo
// discards an unfinished upload, and the next backup continues from there.
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)sender
{
    g_app->cancel = true;
    LOGI("session is ending");
    return NSTerminateNow;
}

- (void)applicationWillTerminate:(NSNotification*)n
{
    shut_down();
}

- (BOOL)applicationSupportsSecureRestorableState:(NSApplication*)app
{
    return YES;
}

- (void)quitFromMenu:(id)sender
{
    ui_post([] { app_quit(g_app); });
}

@end

// An app without a Dock icon does not show its main menu, but the menu still
// provides the keyboard shortcuts, including copy and paste in text fields.
static NSMenu* create_main_menu(BupAppDelegate* delegate)
{
    NSMenu* bar = [NSMenu new];
    auto submenu = [&](NSString* title) {
        NSMenu* m = [[NSMenu alloc] initWithTitle:title];
        [bar addItemWithTitle:title action:nil keyEquivalent:@""].submenu = m;
        return m;
    };
    NSMenu* app = submenu(@"bup backup");
    [app addItemWithTitle:@"Quit bup" action:@selector(quitFromMenu:) keyEquivalent:@"q"].target = delegate;
    NSMenu* edit = submenu(@"Edit");
    [edit addItemWithTitle:@"Undo" action:@selector(undo:) keyEquivalent:@"z"];
    [edit addItemWithTitle:@"Redo" action:@selector(redo:) keyEquivalent:@"Z"];
    [edit addItem:NSMenuItem.separatorItem];
    [edit addItemWithTitle:@"Cut" action:@selector(cut:) keyEquivalent:@"x"];
    [edit addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
    [edit addItemWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"];
    [edit addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];
    NSMenu* window = submenu(@"Window");
    [window addItemWithTitle:@"Close" action:@selector(performClose:) keyEquivalent:@"w"];
    [window addItemWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
    return bar;
}

static bool take_screenshots(App* a, const std::string& dir)
{
    make_dirs(dir);
    app_open_panel(a, TAB_STATUS);
    bool ok = panel_save_screenshots(a->panel, dir);
    static const char* names[] = {"ok", "busy", "warn", "error", "neutral"};
    for (int s = 0; s < 5; s++)
        for (int size : {18, 36, 64})
            ok &= tray_save_icon_png((TrayIconState)s, size,
                                     (dir + "/icon_" + names[s] + "_" + std::to_string(size) + ".png").c_str());
    std::string menu;
    for (const TrayMenuItem& it : a->menu)
        menu += it.separator ? std::string("----\n") : (it.enabled ? "" : "(disabled) ") + it.label + "\n";
    ok &= write_file_atomic(dir + "/menu.txt", menu);
    printf("screenshots %s in %s\n", ok ? "saved" : "FAILED", dir.c_str());
    return ok;
}

// ---- single instance ------------------------------------------------------------------
//
// The first bup_ui of a user owns a named message port, which disappears with
// the process. The others send it a message.

static CFDataRef on_port_message(CFMessagePortRef, SInt32, CFDataRef, void*)
{
    ui_post([] { app_open_panel(g_app, TAB_STATUS); });
    return nullptr;
}

static bool own_port(CFStringRef name)
{
    Boolean should_free = false;
    CFMessagePortContext ctx = {};
    CFMessagePortRef port = CFMessagePortCreateLocal(nullptr, name, on_port_message, &ctx, &should_free);
    if (!port) return false;
    CFRunLoopSourceRef src = CFMessagePortCreateRunLoopSource(nullptr, port, 0);
    CFRunLoopAddSource(CFRunLoopGetMain(), src, kCFRunLoopCommonModes);
    CFRelease(src);
    return true;
}

static bool activate_running(CFStringRef name)
{
    CFMessagePortRef port = CFMessagePortCreateRemote(nullptr, name);
    if (!port) return false;
    CFDataRef reply = nullptr;
    SInt32 rc = CFMessagePortSendRequest(port, 1, nullptr, 10, 10, kCFRunLoopDefaultMode, &reply);
    if (reply) CFRelease(reply);
    CFRelease(port);
    return rc == kCFMessagePortSuccess;
}

int main(int argc, char** argv)
{
    os_init_process();
    bool verbose = false, background = false, install = false, uninstall = false;
    int overlays = -1;
    std::string screenshot_dir;
    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        if (arg == "--verbose" || arg == "-v") verbose = true;
        else if (arg == "--background") background = true;
        else if (arg == "--install") install = true;
        else if (arg == "--uninstall") uninstall = true;
        else if (arg == "--install-overlays") overlays = 1;
        else if (arg == "--uninstall-overlays") overlays = 0;
        else if (arg == "--screenshot" && i + 1 < argc) screenshot_dir = normalize_path(argv[++i]);
        else if (arg == "--help" || arg == "-h") {
            usage();
            return 0;
        } else if (arg == "--version") {
            printf("bup_ui %s (protocol %u)\n", BUP_VERSION_STRING, BUP_PROTOCOL_VERSION);
            return 0;
        } else {
            fprintf(stderr, "bup_ui: unknown option '%s'\n\n", arg.c_str());
            usage();
            return 2;
        }
    }
    log_init("bup_ui", verbose);

    @autoreleasepool {
        if (install || uninstall) {
            std::string err;
            // The app first: the login item starts it if it is there.
            if (!set_launcher(install, &err) || !set_autostart(install, &err)) {
                fprintf(stderr, "bup_ui: %s\n", err.c_str());
                return 1;
            }
            printf(install ? "\"bup backup\" installed in ~/Applications and set to start at login.\n"
                           : "\"bup backup\" removed from ~/Applications and from login startup.\n");
            return 0;
        }

        if (overlays >= 0) {
            std::string err;
            if (!overlays_change(overlays == 1, &err)) {
                fprintf(stderr, "bup_ui: %s\n", err.c_str());
                return 1;
            }
            printf(overlays ? "The Finder shows the backup state on file icons while bup_ui is running.\n"
                            : "The Finder no longer shows the backup state.\n");
            return 0;
        }

        if (screenshot_dir.empty()) {
            CFStringRef name = CFStringCreateWithCString(nullptr, bup_instance_name().c_str(), kCFStringEncodingUTF8);
            if (!own_port(name)) {
                // Without --background, ask the other instance to show its window.
                LOGI("another instance is running; %s", background ? "exiting" : "activating it");
                if (background || activate_running(name)) return 0;
                fprintf(stderr, "bup_ui: another instance is running but does not answer\n");
                return 1;
            }
            CFRelease(name);
        }

        [NSApplication sharedApplication];
        NSApp.activationPolicy = NSApplicationActivationPolicyAccessory;  // no Dock icon
        static BupAppDelegate* delegate = [BupAppDelegate new];           // NSApp does not retain it
        NSApp.delegate = delegate;
        NSApp.mainMenu = create_main_menu(delegate);

        App* a = new App();
        g_app = a;
        a->background = background;
        int tick = atoi(os_env("BUP_UI_TICK_MS").c_str());
        if (tick > 0) a->tick_ms = tick;
        TrayCallbacks cb;
        cb.activate = [a]() { app_open_panel(a, TAB_STATUS); };
        cb.menu_clicked = [a](int id) { app_menu_clicked(a, id); };
        cb.menu_about_to_show = [a]() { app_refresh(a); };
        a->tray = tray_create("bup", "bup backup", cb);
        app_refresh(a);
        if (!screenshot_dir.empty()) {
            [NSApp finishLaunching];
            bool ok = take_screenshots(a, screenshot_dir);
            tray_destroy(a->tray);
            return ok ? 0 : 1;
        }

        finder_start();

        // Keeps App Nap from slowing down the schedule and backups. The Mac
        // itself may sleep, except during a backup (see tray_set_icon).
        static id activity =
            [NSProcessInfo.processInfo beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep
                                                         reason:@"Backup schedule"];
        (void)activity;

        auto add_timer = [](double seconds, bool repeats) {
            NSTimer* t = [NSTimer timerWithTimeInterval:seconds
                                                repeats:repeats
                                                  block:^(NSTimer*) {
                                                    on_tick();
                                                  }];
            [NSRunLoop.mainRunLoop addTimer:t forMode:NSRunLoopCommonModes];
        };
        add_timer(a->tick_ms / 1000.0, true);
        // Evaluate the schedule soon after start too (e.g. a backup overdue since boot).
        add_timer(std::min(a->tick_ms, 5000) / 1000.0, false);

        static dispatch_source_t signals[2];
        int n = 0;
        for (int sig : {SIGTERM, SIGINT}) {
            signal(sig, SIG_IGN);  // the source still sees it
            dispatch_source_t s =
                dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, (uintptr_t)sig, 0, dispatch_get_main_queue());
            dispatch_source_set_event_handler(s, ^{
              ui_post([] { app_quit(g_app); });
            });
            dispatch_resume(s);
            signals[n++] = s;
        }
        LOGI("bup_ui started (tick %d ms)", a->tick_ms);
        if (!background) ui_post([a] { app_open_panel(a, TAB_STATUS); });
        [NSApp run];
    }
    return 0;
}
