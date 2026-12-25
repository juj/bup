// Tells the Finder extension the backup state of files, and watches the backup
// trees for changes (see finder_ipc.h).
#include "common/log.h"
#include "common/util.h"
#include "overlay/overlay_state.h"
#include "ui/mac/finder_ipc.h"
#include "ui/mac/ui_mac.h"

#include <algorithm>
#include <atomic>
#include <string>
#include <vector>

struct WatchedTree {
    std::string real;  // as the Finder and FSEvents name it, without symlinks
    std::string path;  // as in bup's configuration
    bool operator==(const WatchedTree& o) const { return real == o.real && path == o.path; }
};

static dispatch_queue_t g_queue;  // guards the rest
static CFMessagePortRef g_port;
static FSEventStreamRef g_stream;
static FSEventStreamEventId g_seen;  // events up to this one are taken into account
static std::vector<WatchedTree> g_trees;
static std::string g_home_real, g_home_stamp;
static std::atomic<bool> g_notifying{false};

static NSString* port_name() { return @(finder_port_name().c_str()); }

static void post_notification()
{
    [NSDistributedNotificationCenter.defaultCenter postNotificationName:port_name()
                                                                 object:nil
                                                               userInfo:nil
                                                     deliverImmediately:YES];
}

// Any thread. Several changes in a row become one notification.
static void notify_soon()
{
    if (g_notifying.exchange(true)) return;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC), g_queue, ^{
      g_notifying = false;
      post_notification();
    });
}

// ---- changes --------------------------------------------------------------------------

static std::string real_path(const std::string& path)
{
    std::string r;
    return os_realpath(path, &r) ? r : path;
}

// ~/.bup also holds logs and locks that say nothing about files.
static std::string home_stamp()
{
    std::string s;
    for (const char* name : {"/config.json", "/bup.log"}) {
        FileInfo fi;
        if (os_stat(g_home_real + name, true, &fi)) s += std::to_string(fi.mtime_ns) + "," + std::to_string(fi.size);
        s += ";";
    }
    return s;
}

static void update_trees();

static void on_events(ConstFSEventStreamRef, void*, size_t count, void* paths, const FSEventStreamEventFlags* flags,
                      const FSEventStreamEventId*)
{
    bool changed = false;
    for (size_t i = 0; i < count; i++) {
        if (flags[i] & kFSEventStreamEventFlagHistoryDone) continue;
        std::string p = ((char**)paths)[i];
        while (p.size() > 1 && p.back() == '/') p.pop_back();
        if (path_is_within(p, g_home_real)) {
            std::string stamp = home_stamp();
            if (stamp == g_home_stamp) continue;
            g_home_stamp = stamp;
            overlay_files_changed("");
        } else if ((flags[i] & kFSEventStreamEventFlagMustScanSubDirs) || path_basename(p) == ".bup") {
            overlay_files_changed("");  // rules or a finished backup
        } else {
            for (const WatchedTree& t : g_trees)
                if (path_is_within(p, t.real)) overlay_files_changed(path_join(t.path, path_below(p, t.real)));
        }
        changed = true;
    }
    if (!changed) return;
    // Not from here: it may replace the stream.
    dispatch_async(g_queue, ^{
      update_trees();
    });
    notify_soon();
}

static void watch()
{
    if (g_stream) {
        g_seen = std::max(g_seen, FSEventStreamGetLatestEventId(g_stream));
        FSEventStreamStop(g_stream);
        FSEventStreamInvalidate(g_stream);
        FSEventStreamRelease(g_stream);
    }
    NSMutableArray<NSString*>* dirs = [NSMutableArray arrayWithObject:@(g_home_real.c_str())];
    for (const WatchedTree& t : g_trees)
        [dirs addObject:[NSFileManager.defaultManager stringWithFileSystemRepresentation:t.real.c_str() length:t.real.size()]];
    g_stream = FSEventStreamCreate(nullptr, on_events, nullptr, (__bridge CFArrayRef)dirs, g_seen, 1.0,
                                   kFSEventStreamCreateFlagNoDefer);
    if (!g_stream) {
        LOGW("cannot watch the backup trees for changes");
        return;
    }
    FSEventStreamSetDispatchQueue(g_stream, g_queue);
    if (!FSEventStreamStart(g_stream)) LOGW("cannot watch the backup trees for changes");
}

static void update_trees()
{
    std::vector<WatchedTree> trees;
    for (const std::string& t : overlay_trees()) trees.push_back({real_path(t), t});
    if (g_stream && trees == g_trees) return;
    g_trees = trees;
    watch();
    overlay_files_changed("");
    notify_soon();
}

// ---- answers --------------------------------------------------------------------------

static char state_of(const std::string& real)
{
    for (const WatchedTree& t : g_trees) {
        if (!path_is_within(real, t.real)) continue;
        switch (overlay_state(path_equal(real, t.real) ? t.path : path_join(t.path, path_below(real, t.real)))) {
        case OVERLAY_OK: return FINDER_OK;
        case OVERLAY_PENDING: return FINDER_PENDING;
        case OVERLAY_NONE: return FINDER_NONE;
        }
    }
    return FINDER_NONE;
}

static CFDataRef on_message(CFMessagePortRef, SInt32 what, CFDataRef data, void*)
{
    std::string reply;
    try {
        if (what == FINDER_TREES) {
            for (const WatchedTree& t : g_trees) reply.append(t.real.c_str(), t.real.size() + 1);
        } else if (what == FINDER_STATES && data) {
            const char* p = (const char*)CFDataGetBytePtr(data);
            const char* end = p + CFDataGetLength(data);
            while (p < end) {
                std::string path(p, strnlen(p, (size_t)(end - p)));
                p += path.size() + 1;
                reply += state_of(path);
            }
            LOGD("Finder: states of %zu files: %s", reply.size(), reply.substr(0, 100).c_str());
        }
    } catch (const std::exception& e) {
        LOGW("Finder request failed: %s", e.what());
        return nullptr;
    }
    return CFDataCreate(nullptr, (const UInt8*)reply.data(), (CFIndex)reply.size());
}

// ---------------------------------------------------------------------------------------

void finder_start()
{
    // Not the UI thread: a slow volume must not stop the window.
    g_queue = dispatch_queue_create("bup.finder", dispatch_queue_attr_make_with_qos_class(
                                                      DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
    dispatch_sync(g_queue, ^{
      overlay_set_listener(notify_soon);
      CFMessagePortContext ctx = {};
      g_port = CFMessagePortCreateLocal(nullptr, (__bridge CFStringRef)port_name(), on_message, &ctx, nullptr);
      if (!g_port) {
          LOGW("cannot create the message port for the Finder extension");
          return;
      }
      CFMessagePortSetDispatchQueue(g_port, g_queue);
    });
    if (!g_port) return;
    dispatch_async(g_queue, ^{
      g_seen = FSEventsGetCurrentEventId();  // before reading anything
      g_home_real = real_path(bup_home_dir());
      g_home_stamp = home_stamp();
      update_trees();
    });
}

void finder_stop()
{
    if (!g_port) return;
    CFMessagePortInvalidate(g_port);
    post_notification();  // the extension finds the port gone and removes the dots
}
