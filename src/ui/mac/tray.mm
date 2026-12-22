#include "ui/tray.h"
#include "common/log.h"
#include "ui/mac/ui_mac.h"
#include "ui/platform.h"

static const CGFloat ICON_SIZE = 18;

@interface BupTray : NSObject
@property(strong) NSStatusItem* item;
@property(strong) NSMenu* menu;
@end

struct Tray {
    TrayCallbacks cb;
    BupTray* ctl;
    std::vector<TrayMenuItem> items;
    TrayIconState state = TRAY_ICON_NEUTRAL;
    std::string tip;
    id<NSObject> awake;  // keeps the Mac from sleeping
};

@implementation BupTray {
  @public
    Tray* tray;
}

- (void)clicked:(id)sender
{
    NSEvent* e = NSApp.currentEvent;
    if (e.type == NSEventTypeRightMouseUp || (e.modifierFlags & NSEventModifierFlagControl)) [self showMenu];
    else if (tray->cb.activate) tray->cb.activate();
}

- (void)showMenu
{
    if (tray->cb.menu_about_to_show) tray->cb.menu_about_to_show();
    // With a menu set, a click opens it, even this simulated one. Without,
    // clicks come here.
    self.item.menu = self.menu;
    [self.item.button performClick:nil];
    self.item.menu = nil;
}

- (void)menuItemChosen:(NSMenuItem*)sender
{
    int id = (int)sender.tag;
    LOGI("tray menu: item %d clicked", id);
    // Once the menu has closed.
    Tray* t = tray;
    ui_post([t, id] {
        if (t->cb.menu_clicked) t->cb.menu_clicked(id);
    });
}

@end

// ---- icon drawing ----------------------------------------------------------------

// A filled disk in the state colour with a white glyph: a check mark when
// up to date, "!" on errors/overdue, an upward arrow otherwise. Coordinates
// are on a 16x16 grid, y down.
NSImage* tray_icon_image(TrayIconState s, CGFloat size)
{
    return [NSImage imageWithSize:NSMakeSize(size, size)
                          flipped:YES
                   drawingHandler:^BOOL(NSRect r) {
                     NSAffineTransform* scale = [NSAffineTransform transform];
                     [scale scaleBy:r.size.width / 16];
                     [scale concat];
                     unsigned c;
                     switch (s) {
                     case TRAY_ICON_OK: c = 0x2E8F3D; break;
                     case TRAY_ICON_BUSY: c = 0x2173D9; break;
                     case TRAY_ICON_WARN: c = 0xED850D; break;
                     case TRAY_ICON_ERROR: c = 0xCC2B2B; break;
                     default: c = 0x808085; break;
                     }
                     [NSColor.whiteColor setFill];
                     [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(0.5, 0.5, 15, 15)] fill];
                     [[NSColor colorWithSRGBRed:(c >> 16) / 255.0
                                          green:((c >> 8) & 255) / 255.0
                                           blue:(c & 255) / 255.0
                                          alpha:1] setFill];
                     [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(1, 1, 14, 14)] fill];

                     [NSColor.whiteColor set];
                     NSBezierPath* p = [NSBezierPath bezierPath];
                     p.lineWidth = 1.9;
                     p.lineCapStyle = NSLineCapStyleRound;
                     p.lineJoinStyle = NSLineJoinStyleRound;
                     if (s == TRAY_ICON_OK) {
                         [p moveToPoint:NSMakePoint(4.6, 8.4)];
                         [p lineToPoint:NSMakePoint(7, 10.8)];
                         [p lineToPoint:NSMakePoint(11.4, 5.6)];
                     } else if (s == TRAY_ICON_ERROR || s == TRAY_ICON_WARN) {
                         [p moveToPoint:NSMakePoint(8, 4.2)];
                         [p lineToPoint:NSMakePoint(8, 9)];
                         [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(6.85, 10.55, 2.3, 2.3)] fill];
                     } else {
                         [p moveToPoint:NSMakePoint(8, 11.8)];
                         [p lineToPoint:NSMakePoint(8, 4.6)];
                         [p moveToPoint:NSMakePoint(5.2, 7.6)];
                         [p lineToPoint:NSMakePoint(8, 4.4)];
                         [p lineToPoint:NSMakePoint(10.8, 7.6)];
                     }
                     [p stroke];
                     return YES;
                   }];
}

NSData* image_png(NSImage* image, int pixels)
{
    NSBitmapImageRep* rep = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:nullptr
                                                                    pixelsWide:pixels
                                                                    pixelsHigh:pixels
                                                                 bitsPerSample:8
                                                               samplesPerPixel:4
                                                                      hasAlpha:YES
                                                                      isPlanar:NO
                                                                colorSpaceName:NSCalibratedRGBColorSpace
                                                                   bytesPerRow:0
                                                                  bitsPerPixel:0];
    rep = [rep bitmapImageRepByRetaggingWithColorSpace:NSColorSpace.sRGBColorSpace];
    [NSGraphicsContext saveGraphicsState];
    NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithBitmapImageRep:rep];
    [image drawInRect:NSMakeRect(0, 0, pixels, pixels)];
    [NSGraphicsContext restoreGraphicsState];
    return [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
}

bool tray_save_icon_png(TrayIconState state, int size, const char* path)
{
    return [image_png(tray_icon_image(state, size), size) writeToFile:@(path) atomically:YES];
}

// ---- menu bar item -----------------------------------------------------------------

static void show_icon(Tray* t)
{
    static NSString* const names[] = {@"up to date", @"backup running", @"backup overdue", @"backup failed", @"not set up"};
    NSImage* img = tray_icon_image(t->state, ICON_SIZE);
    img.accessibilityDescription = [@"bup backup: " stringByAppendingString:names[t->state]];
    t->ctl.item.button.image = img;
}

Tray* tray_create(const char* id, const char* title, const TrayCallbacks& cb)
{
    Tray* t = new Tray();
    t->cb = cb;
    t->tip = title;
    t->ctl = [BupTray new];
    t->ctl->tray = t;
    t->ctl.menu = [NSMenu new];
    t->ctl.menu.autoenablesItems = NO;
    t->ctl.item = [NSStatusBar.systemStatusBar statusItemWithLength:NSSquareStatusItemLength];
    t->ctl.item.autosaveName = @(id);  // remembers where the user moved it
    NSStatusBarButton* b = t->ctl.item.button;
    b.target = t->ctl;
    b.action = @selector(clicked:);
    b.toolTip = @(title);
    [b sendActionOn:NSEventMaskLeftMouseUp | NSEventMaskRightMouseUp];
    show_icon(t);
    LOGI("tray: icon added to the menu bar");
    return t;
}

// The program is about to end, which removes the item. Removing it here would
// also forget where the user moved it.
void tray_destroy(Tray*) {}

static bool same_items(const std::vector<TrayMenuItem>& a, const std::vector<TrayMenuItem>& b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++)
        if (a[i].id != b[i].id || a[i].label != b[i].label || a[i].enabled != b[i].enabled ||
            a[i].separator != b[i].separator)
            return false;
    return true;
}

void tray_set_menu(Tray* t, const std::vector<TrayMenuItem>& items)
{
    if (same_items(items, t->items)) return;  // leaves an open menu alone
    t->items = items;
    [t->ctl.menu removeAllItems];
    for (const TrayMenuItem& it : items) {
        if (it.separator) {
            [t->ctl.menu addItem:NSMenuItem.separatorItem];
            continue;
        }
        NSMenuItem* m = [t->ctl.menu addItemWithTitle:@(it.label.c_str()) ?: @"?"
                                               action:@selector(menuItemChosen:)
                                        keyEquivalent:@""];
        m.target = t->ctl;
        m.tag = it.id;
        m.enabled = it.enabled;
    }
}

void tray_set_icon(Tray* t, TrayIconState state)
{
    if (t->state == state) return;
    t->state = state;
    show_icon(t);
    // The icon is "busy" for as long as a backup runs. Scheduled ones start
    // when the user is away, which is also when the Mac wants to sleep.
    NSProcessInfo* pi = NSProcessInfo.processInfo;
    if (state == TRAY_ICON_BUSY) {
        t->awake = [pi beginActivityWithOptions:NSActivityUserInitiated reason:@"Backup running"];
    } else if (t->awake) {
        [pi endActivity:t->awake];
        t->awake = nil;
    }
}

void tray_set_tooltip(Tray* t, const std::string& title, const std::string& text)
{
    std::string tip = title + "\n" + text;
    if (t->tip == tip) return;
    t->tip = tip;
    t->ctl.item.button.toolTip = @(tip.c_str());
}

bool tray_is_registered(Tray* t) { return t->ctl.item != nil; }
