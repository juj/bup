// Runs the Finder extension's code (finder_sync.mm) against a stand-in for the
// Finder, and tells which badges the icons would have. bup_ui must be running
// with the same $HOME.
//
// Commands on stdin, one per line; each is answered with one line:
//   show DIR     the Finder opens DIR: badges are requested for all in it
//   hide DIR     it closes DIR
//   badge PATH   prints "none", "ok" or "pending"
//   trees        prints the watched folders, separated by tabs
#include "ui/mac/finder_ipc.h"

#define FileInfo CarbonFileInfo
#import <AppKit/AppKit.h>
#import <FinderSync/FinderSync.h>
#undef FileInfo
#import <objc/runtime.h>

#include <iostream>
#include <string>

extern NSString* g_finder_port;

@interface FakeController : NSObject
@property(copy) NSSet<NSURL*>* directoryURLs;
@property(readonly) NSMutableDictionary<NSString*, NSString*>* badges;
@property(readonly) NSMutableSet<NSString*>* images;
@end

@implementation FakeController
- (instancetype)init
{
    self = [super init];
    _badges = [NSMutableDictionary dictionary];
    _images = [NSMutableSet set];
    return self;
}
- (void)setBadgeImage:(NSImage*)image label:(NSString*)label forBadgeIdentifier:(NSString*)badge
{
    if (image.valid && label.length) [_images addObject:badge];
}
- (void)setBadgeIdentifier:(NSString*)badge forURL:(NSURL*)url
{
    @synchronized(self) {
        // An unknown image would show nothing.
        _badges[url.path] = !badge.length ? nil : [_images containsObject:badge] ? badge : @"unknown";
    }
}
@end

static FakeController* g_fake;

int main()
{
    @autoreleasepool {
        g_fake = [FakeController new];
        method_setImplementation(class_getClassMethod(FIFinderSyncController.class, @selector(defaultController)),
                                 imp_implementationWithBlock(^id(id) {
                                   return g_fake;
                                 }));
        g_finder_port = @(finder_port_name().c_str());
        NSObject<FIFinderSync>* ext = [NSClassFromString(@"BupFinderSync") new];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
          std::string line;
          while (std::getline(std::cin, line)) {
              @autoreleasepool {
                  size_t sp = line.find(' ');
                  std::string cmd = line.substr(0, sp), arg = sp == std::string::npos ? "" : line.substr(sp + 1);
                  NSURL* url = [NSURL fileURLWithPath:@(arg.c_str())];
                  std::string out = "done";
                  if (cmd == "show") {
                      if ([ext respondsToSelector:@selector(beginObservingDirectoryAtURL:)])
                          [ext beginObservingDirectoryAtURL:url];
                      for (NSString* n in [NSFileManager.defaultManager contentsOfDirectoryAtPath:url.path error:nil])
                          [ext requestBadgeIdentifierForURL:[url URLByAppendingPathComponent:n]];
                  } else if (cmd == "hide") {
                      [ext endObservingDirectoryAtURL:url];
                  } else if (cmd == "badge") {
                      @synchronized(g_fake) {
                          NSString* b = g_fake.badges[url.path];
                          out = b ? b.UTF8String : "none";
                      }
                  } else if (cmd == "trees") {
                      out.clear();
                      for (NSURL* u in g_fake.directoryURLs) out += std::string(out.empty() ? "" : "\t") + u.path.UTF8String;
                  }
                  std::cout << out << std::endl;
              }
          }
          exit(0);
        });
        [NSRunLoop.mainRunLoop run];
    }
}
