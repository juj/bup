// Finder extension that shows the backup state on file icons. It only draws:
// bup_ui decides about the states (see finder_ipc.h), so there are none while
// bup_ui is not running.
#include "ui/mac/finder_ipc.h"

#define FileInfo CarbonFileInfo
#import <AppKit/AppKit.h>
#import <FinderSync/FinderSync.h>
#undef FileInfo

#include <algorithm>
#include <map>
#include <vector>

static const size_t MAX_PATHS_PER_MESSAGE = 500;
static const size_t MAX_DIRS = 2000;

NSString* g_finder_port;  // set by the test; otherwise from Info.plist

struct ShownItem {
    NSURL* url;
    char state = 0;  // the badge it has; 0: not known, the Finder may remember an older one
};

@interface BupFinderSync : FIFinderSync
@end

@implementation BupFinderSync {
    dispatch_queue_t _queue;  // guards everything below
    std::map<std::string, std::map<std::string, ShownItem>> _shown;  // by directory, then path
    std::vector<std::string> _asked;                                // paths the Finder waits for
    NSSet<NSURL*>* _trees;
    BOOL _refreshing;
}

static NSImage* dot(unsigned rgb)
{
    // The Finder scales it down and puts it in a corner of the icon.
    return [NSImage imageWithSize:NSMakeSize(320, 320)
                          flipped:NO
                   drawingHandler:^BOOL(NSRect r) {
                     [NSColor.whiteColor set];
                     [[NSBezierPath bezierPathWithOvalInRect:NSInsetRect(r, 8, 8)] fill];
                     [[NSColor colorWithSRGBRed:(rgb >> 16) / 255.0
                                          green:((rgb >> 8) & 255) / 255.0
                                           blue:(rgb & 255) / 255.0
                                          alpha:1] set];
                     [[NSBezierPath bezierPathWithOvalInRect:NSInsetRect(r, 44, 44)] fill];
                     return YES;
                   }];
}

- (instancetype)init
{
    self = [super init];
    if (!self) return nil;
    if (!g_finder_port) g_finder_port = [NSBundle.mainBundle objectForInfoDictionaryKey:FINDER_PORT_KEY];
    _queue = dispatch_queue_create("bup.finder", DISPATCH_QUEUE_SERIAL);
    _trees = [NSSet set];
    FIFinderSyncController* c = FIFinderSyncController.defaultController;
    [c setBadgeImage:dot(0x2EAA46) label:@"Backed up" forBadgeIdentifier:@"ok"];
    [c setBadgeImage:dot(0xF58C0A) label:@"Changed since the last backup" forBadgeIdentifier:@"pending"];
    c.directoryURLs = _trees;
    [NSDistributedNotificationCenter.defaultCenter addObserver:self
                                                      selector:@selector(statesChanged:)
                                                          name:g_finder_port
                                                        object:nil
                                            suspensionBehavior:NSNotificationSuspensionBehaviorDeliverImmediately];
    [self statesChanged:nil];
    return self;
}

- (void)statesChanged:(NSNotification*)n
{
    dispatch_async(_queue, ^{
      if (self->_refreshing) return;
      self->_refreshing = YES;
      dispatch_async(self->_queue, ^{
        self->_refreshing = NO;
        [self refresh];
      });
    });
}

// ---- called by the Finder ------------------------------------------------------------

- (void)requestBadgeIdentifierForURL:(NSURL*)url
{
    dispatch_async(_queue, ^{
      std::string path = url.fileSystemRepresentation;
      if (self->_shown.size() > MAX_DIRS) self->_shown.clear();
      self->_shown[path_dirname(path)][path] = ShownItem{url};
      self->_asked.push_back(path);
      // Later, so that one message covers a whole folder.
      if (self->_asked.size() == 1)
          dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_MSEC), self->_queue, ^{
            std::vector<std::string> paths;
            paths.swap(self->_asked);
            [self updatePaths:paths];
          });
    });
}

- (void)endObservingDirectoryAtURL:(NSURL*)url
{
    dispatch_async(_queue, ^{
      self->_shown.erase(url.fileSystemRepresentation);
    });
}

// ---- on _queue ------------------------------------------------------------------------

// Returns nil without an answer; *gone tells if bup_ui is not running.
- (NSData*)send:(FinderMessage)what data:(const std::string&)data gone:(BOOL*)gone
{
    CFMessagePortRef port = CFMessagePortCreateRemote(nullptr, (__bridge CFStringRef)g_finder_port);
    *gone = !port;
    if (!port) return nil;
    CFDataRef reply = nullptr;
    NSData* d = [NSData dataWithBytes:data.data() length:data.size()];
    SInt32 rc = CFMessagePortSendRequest(port, what, (__bridge CFDataRef)d, 5, 5, kCFRunLoopDefaultMode, &reply);
    CFRelease(port);
    *gone = rc == kCFMessagePortIsInvalid || rc == kCFMessagePortBecameInvalidError;
    NSData* r = CFBridgingRelease(reply);
    if (rc == kCFMessagePortSuccess) return r ? r : [NSData data];
    if (!*gone)  // busy or just quitting
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), _queue, ^{
          [self statesChanged:nil];
        });
    return nil;
}

- (void)setState:(char)state of:(ShownItem&)item
{
    if (item.state == state) return;
    item.state = state;
    NSString* badge = state == FINDER_OK ? @"ok" : state == FINDER_PENDING ? @"pending" : @"";
    [FIFinderSyncController.defaultController setBadgeIdentifier:badge forURL:item.url];
}

- (void)setTrees:(NSSet<NSURL*>*)trees
{
    if ([trees isEqual:_trees]) return;
    _trees = trees;
    FIFinderSyncController.defaultController.directoryURLs = trees;
}

- (void)programGone
{
    for (auto& dir : _shown)
        for (auto& item : dir.second) [self setState:FINDER_NONE of:item.second];
    [self setTrees:[NSSet set]];
}

- (void)updatePaths:(const std::vector<std::string>&)paths
{
    for (size_t start = 0; start < paths.size(); start += MAX_PATHS_PER_MESSAGE) {
        size_t end = std::min(paths.size(), start + MAX_PATHS_PER_MESSAGE);
        std::string msg;
        for (size_t i = start; i < end; i++) msg.append(paths[i].c_str(), paths[i].size() + 1);
        BOOL gone;
        NSData* reply = [self send:FINDER_STATES data:msg gone:&gone];
        if (gone) return [self programGone];
        if (reply.length != end - start) continue;
        const char* states = (const char*)reply.bytes;
        for (size_t i = start; i < end; i++) {
            auto dir = _shown.find(path_dirname(paths[i]));
            if (dir == _shown.end()) continue;
            auto item = dir->second.find(paths[i]);
            if (item != dir->second.end()) [self setState:states[i - start] of:item->second];
        }
    }
}

- (void)refresh
{
    BOOL gone;
    NSData* reply = [self send:FINDER_TREES data:"" gone:&gone];
    if (gone) return [self programGone];
    if (reply) {
        NSMutableSet<NSURL*>* trees = [NSMutableSet set];
        const char* p = (const char*)reply.bytes;
        const char* end = p + reply.length;
        while (p < end) {
            size_t n = strnlen(p, (size_t)(end - p));
            NSString* path = [NSFileManager.defaultManager stringWithFileSystemRepresentation:p length:n];
            [trees addObject:[NSURL fileURLWithPath:path isDirectory:YES]];
            p += n + 1;
        }
        [self setTrees:trees];
    }
    std::vector<std::string> paths;
    for (auto& dir : _shown)
        for (auto& item : dir.second) paths.push_back(item.first);
    [self updatePaths:paths];
}

@end
