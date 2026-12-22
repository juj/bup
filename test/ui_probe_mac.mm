// Test helper for bup_ui on macOS. ui_test_mac.py has the dynamic linker load
// this into bup_ui. It reads commands (JSON arrays, one per line) from the
// socket in BUP_PROBE_FD, carries them out on the UI thread the way a user
// would, and answers each with a line of JSON.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <thread>

#import <AppKit/AppKit.h>

static bool g_menu_open;

static void collect(NSView* v, Class cls, NSMutableArray* out)
{
    if (v.hidden) return;
    if ([v isKindOfClass:cls]) [out addObject:v];
    for (NSView* c in v.subviews) collect(c, cls, out);
}

static NSStatusBarButton* status_button()
{
    for (NSWindow* w in NSApp.windows) {
        NSMutableArray* found = [NSMutableArray array];
        collect(w.contentView.superview ?: w.contentView, NSStatusBarButton.class, found);
        if (found.count) return found[0];
    }
    return nil;
}

static NSMenu* status_menu() { return [status_button().target valueForKey:@"menu"]; }

// The settings window or, if there is one, its innermost sheet.
static NSWindow* top_window()
{
    for (NSWindow* w in NSApp.windows) {
        if (!w.visible || w.sheetParent || !(w.styleMask & NSWindowStyleMaskTitled)) continue;
        NSWindow* top = w;
        while (top.attachedSheet) top = top.attachedSheet;
        return top;
    }
    return nil;
}

static NSArray* views(Class cls)
{
    NSMutableArray* out = [NSMutableArray array];
    if (NSWindow* w = top_window()) collect(w.contentView, cls, out);
    return out;
}

// Runs `fn` after the answer has been sent, for actions that return only once
// a menu or dialog has closed. With a timer: run loop blocks queued behind one
// that does not return would wait for it, and those carry the next commands.
static void later(void (^fn)())
{
    [NSRunLoop.mainRunLoop addTimer:[NSTimer timerWithTimeInterval:0
                                                           repeats:NO
                                                             block:^(NSTimer*) {
                                                               fn();
                                                             }]
                            forMode:NSRunLoopCommonModes];
}

static id run(NSArray* cmd)
{
    NSString* op = cmd[0];
    NSString* arg = cmd.count > 1 ? cmd[1] : nil;
    if ([op isEqual:@"menu"]) {
        NSMutableArray* out = [NSMutableArray array];
        for (NSMenuItem* i in status_menu().itemArray)
            [out addObject:@[ i.separatorItem ? @"----" : i.title, @(i.enabled) ]];
        return out;
    }
    if ([op isEqual:@"choose"]) {
        NSInteger i = [status_menu() indexOfItemWithTitle:arg];
        if (i < 0 || ![status_menu() itemAtIndex:i].enabled) return @NO;
        [status_menu() performActionForItemAtIndex:i];
        return @YES;
    }
    if ([op isEqual:@"click_icon"]) {
        [status_button() performClick:nil];
        return @YES;
    }
    if ([op isEqual:@"open_menu"]) {
        id target = status_button().target;
        later(^{
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Warc-performSelector-leaks"
          [target performSelector:NSSelectorFromString(@"showMenu")];
#pragma clang diagnostic pop
        });
        return @YES;
    }
    if ([op isEqual:@"menu_open"]) return @(g_menu_open);
    if ([op isEqual:@"close_menu"]) {
        [status_menu() cancelTracking];
        return @YES;
    }
    if ([op isEqual:@"icon"]) return status_button().image.accessibilityDescription ?: @"";
    if ([op isEqual:@"tooltip"]) return status_button().toolTip ?: @"";
    if ([op isEqual:@"window"]) return @[ top_window().title ?: @"", @(top_window() != nil), @(top_window().sheetParent != nil) ];
    if ([op isEqual:@"texts"]) {
        NSMutableArray* out = [NSMutableArray array];
        for (NSTextField* f in views(NSTextField.class)) [out addObject:f.stringValue];
        for (NSTextView* t in views(NSTextView.class))
            if (!t.fieldEditor) [out addObject:[t.string copy]];
        return [out componentsJoinedByString:@"\n"];
    }
    if ([op isEqual:@"tab"]) {
        NSTabView* t = [views(NSTabView.class) firstObject];
        [t selectTabViewItemWithIdentifier:arg];
        return @([t.selectedTabViewItem.label isEqual:arg]);
    }
    if ([op isEqual:@"press"] || [op isEqual:@"checked"]) {
        for (NSButton* b in views(NSButton.class)) {
            if (![b.title isEqual:arg] && ![b.accessibilityLabel isEqual:arg]) continue;
            if ([op isEqual:@"checked"]) return @(b.state == NSControlStateValueOn);
            if (!b.enabled) return @NO;
            later(^{
              [b performClick:nil];
            });
            return @YES;
        }
        return @NO;
    }
    if ([op isEqual:@"enabled"]) {
        for (NSButton* b in views(NSButton.class))
            if ([b.title isEqual:arg]) return @(b.enabled);
        return NSNull.null;
    }
    if ([op isEqual:@"set"]) {
        for (NSTextField* f in views(NSTextField.class))
            if (f.editable && [f.accessibilityLabel isEqual:arg]) {
                f.stringValue = cmd[2];
                NSNotification* n = [NSNotification notificationWithName:NSControlTextDidChangeNotification object:f];
                if ([f.delegate respondsToSelector:@selector(controlTextDidChange:)]) [f.delegate controlTextDidChange:n];
                return @YES;
            }
        return @NO;
    }
    if ([op isEqual:@"get"]) {
        for (NSTextField* f in views(NSTextField.class))
            if (f.editable && [f.accessibilityLabel isEqual:arg]) return f.stringValue;
        return NSNull.null;
    }
    if ([op isEqual:@"edit"]) {
        NSMutableArray<NSTextView*>* editors = [NSMutableArray array];
        for (NSTextView* t in views(NSTextView.class))
            if (t.editable && !t.fieldEditor) [editors addObject:t];
        NSUInteger i = [cmd[1] unsignedIntegerValue];
        if (i >= editors.count) return @NO;
        editors[i].string = @"";
        // As typed, so that automatic substitutions would show.
        [editors[i] insertText:cmd[2] replacementRange:NSMakeRange(0, 0)];
        return @YES;
    }
    if ([op isEqual:@"select"]) {
        NSTableView* t = [views(NSTableView.class) firstObject];
        if ([cmd[1] integerValue] >= t.numberOfRows) return @NO;
        [t selectRowIndexes:[NSIndexSet indexSetWithIndex:[cmd[1] unsignedIntegerValue]] byExtendingSelection:NO];
        return @YES;
    }
    if ([op isEqual:@"key"]) {  // with Command
        NSEvent* e = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                      location:NSZeroPoint
                                 modifierFlags:NSEventModifierFlagCommand
                                     timestamp:0
                                  windowNumber:top_window().windowNumber
                                       context:nil
                                    characters:arg
                   charactersIgnoringModifiers:arg
                                     isARepeat:NO
                                       keyCode:0];
        return @([NSApp.mainMenu performKeyEquivalent:e]);
    }
    return [NSString stringWithFormat:@"unknown command %@", op];
}

static void serve(int fd)
{
    FILE* in = fdopen(fd, "r");
    char* line = nullptr;
    size_t cap = 0;
    while (getline(&line, &cap, in) > 0) {
        @autoreleasepool {
            NSData* d = [NSData dataWithBytes:line length:strlen(line)];
            NSArray* cmd = [NSJSONSerialization JSONObjectWithData:d options:0 error:nil];
            __block id result = nil;
            dispatch_semaphore_t done = dispatch_semaphore_create(0);
            CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{
              result = run(cmd);
              dispatch_semaphore_signal(done);
            });
            CFRunLoopWakeUp(CFRunLoopGetMain());
            dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
            NSMutableData* out = [[NSJSONSerialization dataWithJSONObject:@[ result ] options:0 error:nil] mutableCopy];
            [out appendBytes:"\n" length:1];
            if (write(fd, out.bytes, out.length) < 0) break;
        }
    }
}

__attribute__((constructor)) static void probe_init()
{
    const char* fd = getenv("BUP_PROBE_FD");
    if (!fd) return;
    [NSNotificationCenter.defaultCenter addObserverForName:NSMenuDidBeginTrackingNotification
                                                    object:nil
                                                     queue:nil
                                                usingBlock:^(NSNotification*) {
                                                  g_menu_open = true;
                                                }];
    [NSNotificationCenter.defaultCenter addObserverForName:NSMenuDidEndTrackingNotification
                                                    object:nil
                                                     queue:nil
                                                usingBlock:^(NSNotification*) {
                                                  g_menu_open = false;
                                                }];
    std::thread(serve, atoi(fd)).detach();
}
