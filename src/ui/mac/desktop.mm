// Desktop integration on macOS: an application bundle in ~/Applications with
// the Finder extension inside, and a launch agent that starts it at login.
#include "common/log.h"
#include "common/util.h"
#include "ui/app.h"
#include "ui/mac/finder_ipc.h"
#include "ui/mac/ui_mac.h"

#include <errno.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <pwd.h>
#include <unistd.h>

static NSString* const BUNDLE_ID = @"io.github.juj.bup";
static NSString* const FINDER_BUNDLE_ID = @"io.github.juj.bup.finder";  // must begin with the app's

static std::string app_path() { return home_dir() + "/Applications/bup backup.app"; }
static std::string app_exe() { return app_path() + "/Contents/MacOS/bup_ui"; }
static std::string extension_path(const std::string& app) { return app + "/Contents/PlugIns/bup_finder.appex"; }
static std::string agent_path() { return home_dir() + "/Library/LaunchAgents/io.github.juj.bup.plist"; }

static NSString* ns(const std::string& path) { return [NSFileManager.defaultManager stringWithFileSystemRepresentation:path.c_str() length:path.size()]; }

static bool write_plist(const std::string& path, NSDictionary* d)
{
    NSData* xml = [NSPropertyListSerialization dataWithPropertyList:d
                                                             format:NSPropertyListXMLFormat_v1_0
                                                            options:0
                                                              error:nil];
    return write_file_atomic(path, std::string((const char*)xml.bytes, xml.length), 0644);
}

// ---- start at login ----------------------------------------------------------------

bool autostart_enabled() { return os_exists(agent_path()); }

bool set_autostart(bool on, std::string* err)
{
    std::string path = agent_path();
    if (!on) {
        if (os_unlink(path) || errno == ENOENT) return true;
        *err = "cannot remove " + path + ": " + errno_str();
        return false;
    }
    std::string exe = os_exists(app_exe()) ? app_exe() : os_self_exe();
    NSDictionary* agent = @{
        @"Label" : BUNDLE_ID,
        @"ProgramArguments" : @[ ns(exe), @"--background" ],
        @"RunAtLoad" : @YES,
        @"LimitLoadToSessionType" : @"Aqua",
        @"ProcessType" : @"Interactive",               // no throttling
        @"AssociatedBundleIdentifiers" : BUNDLE_ID,  // for the list of login items in System Settings
    };
    make_dirs(path_dirname(path));
    if (!write_plist(path, agent)) {
        *err = "cannot write " + path + ": " + errno_str();
        return false;
    }
    return true;
}

// ---- application bundle ------------------------------------------------------------

static NSData* icns_data()
{
    NSMutableData* d = [NSMutableData data];
    auto put_u32 = [&](uint32_t v) {
        v = CFSwapInt32HostToBig(v);
        [d appendBytes:&v length:4];
    };
    [d appendBytes:"icns" length:4];
    put_u32(0);  // total size, below
    static const struct {
        const char* type;
        int pixels;
    } images[] = {{"ic11", 32}, {"ic07", 128}, {"ic08", 256}, {"ic09", 512}, {"ic10", 1024}};
    for (auto& im : images) {
        // Leaves the usual margin around the disk.
        NSImage* icon = [NSImage imageWithSize:NSMakeSize(100, 100)
                                       flipped:NO
                                drawingHandler:^BOOL(NSRect) {
                                  [tray_icon_image(TRAY_ICON_OK, 84) drawInRect:NSMakeRect(8, 8, 84, 84)];
                                  return YES;
                                }];
        NSData* png = image_png(icon, im.pixels);
        [d appendBytes:im.type length:4];
        put_u32((uint32_t)png.length + 8);
        [d appendData:png];
    }
    uint32_t total = CFSwapInt32HostToBig((uint32_t)d.length);
    [d replaceBytesInRange:NSMakeRange(4, 4) withBytes:&total];
    return d;
}

// Runs a system tool; returns its output, or nil if it failed.
static NSString* run_tool(NSString* tool, NSArray<NSString*>* args)
{
    NSTask* t = [NSTask new];
    NSPipe* out = [NSPipe pipe];
    t.executableURL = [NSURL fileURLWithPath:tool];
    t.arguments = args;
    t.standardOutput = out;
    t.standardError = NSFileHandle.fileHandleWithNullDevice;
    if (![t launchAndReturnError:nil]) {
        LOGW("cannot run %s", tool.UTF8String);
        return nil;
    }
    NSData* d = [out.fileHandleForReading readDataToEndOfFile];
    [t waitUntilExit];
    if (t.terminationStatus != 0) {
        LOGW("%s failed (%d)", tool.UTF8String, t.terminationStatus);
        return nil;
    }
    return [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding];
}

// Gives the bundle a signature that covers all of it. macOS ties privacy
// permissions such as Full Disk Access to it.
static bool sign(const std::string& bundle, const std::string& entitlements = "")
{
    NSMutableArray<NSString*>* args = [@[ @"--force", @"--sign", @"-" ] mutableCopy];
    if (!entitlements.empty()) [args addObjectsFromArray:@[ @"--entitlements", ns(entitlements) ]];
    [args addObject:ns(bundle)];
    return run_tool(@"/usr/bin/codesign", args) != nil;
}

// ---- Finder extension ----------------------------------------------------------------

// The program next to bup_ui becomes an extension bundle inside `app`.
static bool add_extension(const std::string& app, const std::string& program, std::string* err)
{
    std::string ext = extension_path(app);
    std::string entitlements = app + "/entitlements.plist";
    NSString* port = @(finder_port_name().c_str());
    NSDictionary* info = @{
        @"CFBundleIdentifier" : FINDER_BUNDLE_ID,
        @"CFBundleName" : @"bup backup",
        @"CFBundleDisplayName" : @"bup backup",
        @"CFBundleExecutable" : @"bup_finder",
        @"CFBundlePackageType" : @"XPC!",
        @"CFBundleShortVersionString" : @BUP_VERSION_STRING,
        @"CFBundleVersion" : @BUP_VERSION_STRING,
        @"CFBundleInfoDictionaryVersion" : @"6.0",
        @"CFBundleSupportedPlatforms" : @[ @"MacOSX" ],
        @"LSUIElement" : @YES,
        FINDER_PORT_KEY : port,
        @"NSExtension" : @{
            @"NSExtensionAttributes" : @{},
            @"NSExtensionPointIdentifier" : @"com.apple.FinderSync",
            @"NSExtensionPrincipalClass" : @"BupFinderSync",
        },
    };
    // The Finder only runs sandboxed extensions. All that this one may do is
    // talk to bup_ui.
    NSDictionary* rights = @{
        @"com.apple.security.app-sandbox" : @YES,
        @"com.apple.security.temporary-exception.mach-lookup.global-name" : @[ port ],
    };
    if (!make_dirs(ext + "/Contents/MacOS") || !write_plist(ext + "/Contents/Info.plist", info) ||
        !write_plist(entitlements, rights)) {
        *err = "cannot create " + ext + ": " + errno_str();
        return false;
    }
    NSError* e = nil;
    if (![NSFileManager.defaultManager copyItemAtPath:ns(program) toPath:ns(ext + "/Contents/MacOS/bup_finder") error:&e]) {
        *err = std::string("cannot copy bup_finder: ") + e.localizedDescription.UTF8String;
        return false;
    }
    bool ok = sign(ext, entitlements);
    os_unlink(entitlements);
    if (!ok) *err = "cannot sign the Finder extension";
    return ok;
}

// macOS keeps one list of extensions per user, whatever $HOME says: an app in
// another (test) home must not replace the user's own.
static bool manages_extensions()
{
    if (!os_env("BUP_TEST_FINDER").empty()) return true;
    struct passwd* pw = getpwuid(getuid());
    return pw && path_equal(home_dir(), pw->pw_dir);
}

static NSString* pluginkit(NSArray<NSString*>* args) { return run_tool(@"/usr/bin/pluginkit", args); }

bool overlays_enabled()
{
    return manages_extensions() && [pluginkit(@[ @"-m", @"-i", FINDER_BUNDLE_ID ]) hasPrefix:@"+"];
}

static void elect_extension(bool on) { pluginkit(@[ @"-e", on ? @"use" : @"ignore", @"-i", FINDER_BUNDLE_ID ]); }

static void register_extension()
{
    if (!manages_extensions() || !os_exists(extension_path(app_path()))) return;
    // The app first: macOS ignores extensions of apps it does not know.
    OSStatus rc = LSRegisterURL((__bridge CFURLRef)[NSURL fileURLWithPath:ns(app_path())], true);
    if (rc != noErr) LOGW("cannot register the app: %d", (int)rc);
    pluginkit(@[ @"-a", ns(extension_path(app_path())) ]);
}

static void unregister_extension()
{
    if (manages_extensions() && os_exists(extension_path(app_path())))
        pluginkit(@[ @"-r", ns(extension_path(app_path())) ]);
}

bool overlays_change(bool on, std::string* err)
{
    if (!manages_extensions()) {
        *err = "the Finder extension can only be changed for your own home folder";
        return false;
    }
    if (on) {
        if (!os_exists(extension_path(app_path())) && !set_launcher(true, err)) return false;
        if (!os_exists(extension_path(app_path()))) {
            *err = "bup_finder is missing next to " + os_self_exe();
            return false;
        }
        register_extension();
    }
    elect_extension(on);
    // The list is updated with a delay.
    for (int i = 0; i < 30; i++) {
        if (overlays_enabled() == on) return true;
        os_sleep_ms(100);
    }
    *err = "macOS did not accept the change. Look for \"bup backup\" in System Settings > General > Login Items & "
           "Extensions.";
    return false;
}

// ---- application bundle, continued ----------------------------------------------------

static bool remove_bundle(const std::string& path, std::string* err)
{
    NSError* e = nil;
    if (!os_exists(path) || [NSFileManager.defaultManager removeItemAtPath:ns(path) error:&e]) return true;
    *err = "cannot remove " + path + ": " + e.localizedDescription.UTF8String;
    return false;
}

bool set_launcher(bool on, std::string* err)
{
    std::string app = app_path();
    if (os_exists(app)) {
        NSDictionary* info = [NSDictionary dictionaryWithContentsOfFile:ns(app + "/Contents/Info.plist")];
        if (![info[@"CFBundleIdentifier"] isEqual:BUNDLE_ID]) {
            *err = app + " is another program";
            return false;
        }
    }
    if (!on) {
        unregister_extension();
        return remove_bundle(app, err);
    }
    std::string self = os_self_exe();
    if (path_equal(self, app_exe())) return true;  // running from there

    // A copy, so that it does not depend on the build folder. Built under
    // another name first; a running instance keeps its deleted program file.
    std::string tmp = app + ".new";
    if (!remove_bundle(tmp, err)) return false;
    unsigned long plist_size = 0;
    const uint8_t* plist = getsectiondata(&_mh_execute_header, "__TEXT", "__info_plist", &plist_size);
    NSData* icon = icns_data();
    NSError* e = nil;
    bool ok = plist && make_dirs(tmp + "/Contents/MacOS") && make_dirs(tmp + "/Contents/Resources") &&
              write_file_atomic(tmp + "/Contents/Info.plist", std::string((const char*)plist, plist_size)) &&
              write_file_atomic(tmp + "/Contents/Resources/bup.icns",
                                std::string((const char*)icon.bytes, icon.length));
    if (!ok) *err = "cannot create " + tmp + ": " + errno_str();
    if (ok && ![NSFileManager.defaultManager copyItemAtPath:ns(self) toPath:ns(tmp + "/Contents/MacOS/bup_ui") error:&e]) {
        *err = std::string("cannot copy bup_ui: ") + e.localizedDescription.UTF8String;
        ok = false;
    }
    std::string finder = path_dirname(self) + "/bup_finder";
    if (ok && os_exists(finder)) ok = add_extension(tmp, finder, err);
    if (ok) {
        bool overlays = overlays_enabled();
        sign(tmp);
        ok = remove_bundle(app, err);
        if (ok && !os_rename(tmp, app)) {
            *err = "cannot create " + app + ": " + errno_str();
            ok = false;
        }
        if (ok) register_extension();
        if (ok && overlays) {  // off and on again: the Finder then loads the new one
            elect_extension(false);
            elect_extension(true);
        }
    }
    if (!ok) {
        std::string ignored;
        remove_bundle(tmp, &ignored);
    }
    return ok;
}
