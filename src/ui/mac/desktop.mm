// Desktop integration on macOS: an application bundle in ~/Applications, and
// a launch agent that starts it at login.
#include "common/log.h"
#include "common/util.h"
#include "ui/app.h"
#include "ui/mac/ui_mac.h"

#include <errno.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>

static NSString* const BUNDLE_ID = @"io.github.juj.bup";

static std::string app_path() { return home_dir() + "/Applications/bup backup.app"; }
static std::string app_exe() { return app_path() + "/Contents/MacOS/bup_ui"; }
static std::string agent_path() { return home_dir() + "/Library/LaunchAgents/io.github.juj.bup.plist"; }

static NSString* ns(const std::string& path) { return [NSFileManager.defaultManager stringWithFileSystemRepresentation:path.c_str() length:path.size()]; }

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
    NSData* xml = [NSPropertyListSerialization dataWithPropertyList:agent
                                                             format:NSPropertyListXMLFormat_v1_0
                                                            options:0
                                                              error:nil];
    make_dirs(path_dirname(path));
    if (!write_file_atomic(path, std::string((const char*)xml.bytes, xml.length), 0644)) {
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

// Gives the bundle a signature that covers all of it. macOS ties privacy
// permissions such as Full Disk Access to it.
static void sign(const std::string& bundle)
{
    NSTask* t = [NSTask new];
    t.executableURL = [NSURL fileURLWithPath:@"/usr/bin/codesign"];
    t.arguments = @[ @"--force", @"--sign", @"-", ns(bundle) ];
    t.standardOutput = t.standardError = NSFileHandle.fileHandleWithNullDevice;
    if (![t launchAndReturnError:nil]) {
        LOGW("cannot run codesign");
        return;
    }
    [t waitUntilExit];
    if (t.terminationStatus != 0) LOGW("codesign failed (%d)", t.terminationStatus);
}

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
    if (!on) return remove_bundle(app, err);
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
    if (ok) {
        sign(tmp);
        ok = remove_bundle(app, err);
        if (ok && !os_rename(tmp, app)) {
            *err = "cannot create " + app + ": " + errno_str();
            ok = false;
        }
    }
    if (!ok) {
        std::string ignored;
        remove_bundle(tmp, &ignored);
    }
    return ok;
}
