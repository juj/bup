// Shared by the macOS parts of bup_ui.
#pragma once

#include "ui/tray.h"

#include <functional>

// Carbon, which AppKit includes, has a FileInfo too (ours is in os.h).
#define FileInfo CarbonFileInfo
#import <AppKit/AppKit.h>
#undef FileInfo

// Runs `work` on a new thread, then `done` on the UI thread.
void run_async(std::function<void()> work, std::function<void()> done);

// The state icon, `size` points wide.
NSImage* tray_icon_image(TrayIconState state, CGFloat size);
// The image as a PNG file of `pixels` x `pixels`.
NSData* image_png(NSImage* image, int pixels);

// ---- icon overlays in the Finder ----------------------------------------------------

// Answers the Finder extension until finder_stop() (finder.mm).
void finder_start();
void finder_stop();
// Whether the Finder uses the extension, and turning it on or off; turning it on
// installs the application first if necessary (desktop.mm). These take a moment.
bool overlays_enabled();
bool overlays_change(bool on, std::string* err);
