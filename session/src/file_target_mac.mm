// The app's side of the File Provider extension (fileprovider/): adds the
// domain, connects to the extension's service and translates between
// core's FileTarget (the clipboard's thread) and the extension (XPC).
#import <AppKit/AppKit.h>
#import <FileProvider/FileProvider.h>
#import <Foundation/Foundation.h>

#include <time.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <limits>
#include <map>
#include <mutex>
#include <utility>

#include "rdm_files_xpc.h"
#include "rdmachine/paste_book.h"
#include "rdmachine/session/file_progress.h"
#include "rdmachine/session/system_files.h"

namespace rdm {
class MacFileTarget;
}

namespace {

constexpr double kWaitSeconds = 5;

NSString* NS(const std::string& s) { return [[NSString alloc] initWithBytes:s.data() length:s.size() encoding:NSUTF8StringEncoding]; }
std::string Std(NSString* s) { return s.UTF8String ? std::string(s.UTF8String) : std::string(); }

void Log(const std::string& line) { NSLog(@"files: %@", NS(line)); }

bool HasExtension() {
  NSURL* plugins = NSBundle.mainBundle.builtInPlugInsURL;
  if (!plugins) return false;
  for (NSURL* u in [NSFileManager.defaultManager contentsOfDirectoryAtURL:plugins includingPropertiesForKeys:nil options:0 error:nil]) {
    NSDictionary* info = [NSBundle bundleWithURL:u].infoDictionary;
    if ([info[@"NSExtension"][@"NSExtensionPointIdentifier"] isEqual:@"com.apple.fileprovider-nonui"]) return true;
  }
  return false;
}

}  // namespace

// The process's end of the connection to the extension: what it asks goes into the book.
@interface RDMFilesHub : NSObject <RDMFilesHost>
+ (instancetype)shared;
@end

namespace rdm {

// One session's (one peer's) hold on the hub. What is pasted and in which state is in core's PasteBook, which
// the process's sessions share.
class MacFileTarget : public FileTarget {
 public:
  explicit MacFileTarget(std::string peer) : peer_(std::move(peer)) {}
  std::string Peer() const override { return peer_; }
  void SetRequester(FileRequester* requester) override;
  void DropRequester(FileRequester* requester) override;
  std::vector<PasteWork> TakeWork(FileRequester* requester) override;
  std::optional<std::vector<std::string>> Publish(uint64_t announce, const std::vector<FileEntry>& items,
                                                  const std::atomic<bool>& ending) override;
  void OnClipboard(uint64_t announce) override;
  bool Offered(uint64_t announce) override;
  void OnNamesPasted(size_t too_many) override;
  void OnList(uint64_t announce, uint32_t item, const std::vector<FileEntry>& entries, const std::string& error) override;
  void OnFileStarted(uint64_t announce, uint32_t item, const FileEntry& entry, const std::string& local_path) override;
  void OnProgress(uint64_t announce, uint32_t item, const std::string& path, uint64_t bytes) override;
  void OnFileReady(uint64_t announce, uint32_t item, const FileEntry& entry, const std::string& local_path) override;
  void OnItemDone(uint64_t announce, uint32_t item, const std::string& error) override;

 private:
  const std::string peer_;
};

}  // namespace rdm

namespace {

// The prompt to turn RDMachine on comes at most this often.
constexpr double kPromptEverySeconds = 600;

// Seconds that this Mac was awake: whoever waits has had that long to be served.
double Now() { return static_cast<double>(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) / 1e9; }

id<RDMFilesExtension> Proxy(NSXPCConnection* c) {
  return [c remoteObjectProxyWithErrorHandler:^(NSError* e) { Log("the extension did not answer: " + Std(e.localizedDescription)); }];
}

// Shared by the process's sessions: the book of what is pasted, the domain and the connection to the
// extension. `mu` is held for work in memory only, never while an answer, a folder on disk or a long list is
// waited for: Finder's requests, the clipboards' threads and now and then a main thread take it.
struct Hub : rdm::PasteBook::Outlet {
  std::mutex mu;
  rdm::PasteBook book{this};
  NSXPCConnection* conn = nil;
  NSURL* root = nil;
  NSFileProviderDomain* domain = nil;
  std::map<std::string, NSData*> published;  // by copy, for an extension process that starts anew
  uint64_t counter = 0;
  // After a failed connection (RDMachine turned off in System Settings), no
  // new try for a while: each try may wait seconds on the clipboard's thread.
  double retry_after = 0;
  std::string last_error;
  double prompted = 0;
  // The next planned look at the book (one that was planned for later gives way).
  double check_at = std::numeric_limits<double>::infinity();
  // Left for after the lock: staged folders to remove; the system holds back from files that failed for want
  // of a connection until it is told that there is one again.
  std::vector<uint64_t> doomed;
  bool held_back = false;
  // One attempt to connect at a time; taken before `mu`, never by a main thread.
  std::timed_mutex connecting;
  // Tests bring a connection of their own (none is made) and say where fetched items are.
  bool tests = false;
  std::string staging;

  // PasteBook::Outlet: messages to the extension, which nobody waits for.
  bool FileHere(const std::string& item, const std::string& path) override {
    if (!conn) return true;  // its process has gone, and whoever waited with it
    NSFileHandle* fh = [NSFileHandle fileHandleForReadingAtPath:NS(path)];
    if (fh) [Proxy(conn) fileReady:NS(item) handle:fh];
    return fh != nil;
  }
  void FileGrowing(const std::string& item, const std::string& path, uint64_t bytes) override {
    NSFileHandle* fh = conn ? [NSFileHandle fileHandleForReadingAtPath:NS(path)] : nil;
    if (!fh) return;
    [Proxy(conn) fileGrowing:NS(item) handle:fh];
    if (bytes > 0) [Proxy(conn) progress:NS(item) bytes:bytes];
  }
  void FileProgress(const std::string& item, uint64_t bytes) override {
    if (conn) [Proxy(conn) progress:NS(item) bytes:bytes];
  }
  void FileFailed(const std::string& item, const std::string& why) override {
    held_back = true;
    if (conn) [Proxy(conn) itemFailed:NS(item) reason:NS(why)];
  }
  void TreeFailed(const std::string& top, const std::string& why) override {
    held_back = true;
    NSDictionary* d = @{@"item" : NS(top), @"error" : NS(why)};
    if (conn) [Proxy(conn) setTree:[NSJSONSerialization dataWithJSONObject:d options:0 error:nil]];
  }
  void CopyGone(const std::string& copy, uint64_t announce) override {
    if (conn) [Proxy(conn) withdrawCopy:NS(copy)];
    published.erase(copy);
    doomed.push_back(announce);
  }
};

Hub& TheHub() {
  static Hub* h = [] {
    Hub* made = new Hub;
    made->book.set_log([](const std::string& line) { Log(line); });
    return made;
  }();
  return *h;
}

// What a main thread wants to know: what the menu bar shows, and whether a copy can still be pasted. Apart,
// so that it never waits for the hub. Taken after the hub's lock, for a few words at a time.
struct Shown {
  std::mutex mu;
  rdm::PasteBook::Receiving now;
  std::map<uint64_t, double> offered;  // PasteBook::Offered
  bool posting = false;  // a notification is on its way
  uint64_t rate_bytes = 0;
  double rate_at = 0, rate = 0;
};
Shown& TheShown() {
  static Shown* s = new Shown;
  return *s;
}

// The hub, for one piece of work under its lock, and after it what must not be done under it.
class InHub {
 public:
  InHub() : lock_(TheHub().mu) {}
  ~InHub() {
    Hub& h = TheHub();
    Plan(h);
    Show(h.book.InProgress(), h.book.Offered());  // under the lock: what is shown last is what is so
    std::vector<uint64_t> doomed = std::exchange(h.doomed, {});
    const std::string staging = h.staging;
    lock_.unlock();
    if (doomed.empty()) return;
    // (A folder of many files takes seconds.)
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
      for (uint64_t a : doomed) rdm::RemoveStagedCopy(staging.empty() ? rdm::FileStagingDir() : staging, a);
    });
  }
  Hub* operator->() { return &TheHub(); }

 private:
  static void Plan(Hub& h) {
    const double at = h.book.NextCheck();
    if (at >= h.check_at) return;  // that look finds nothing to do and plans anew
    h.check_at = at;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(std::max(0.0, at - Now()) * NSEC_PER_SEC)),
                   dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                     InHub g;
                     if (g->check_at != at) return;
                     g->check_at = std::numeric_limits<double>::infinity();
                     g->book.Check(Now());
                   });
  }
  static void Show(const rdm::PasteBook::Receiving& now, std::map<uint64_t, double> offered) {
    Shown& s = TheShown();
    std::lock_guard lock(s.mu);
    s.offered.swap(offered);
    if (now.items == s.now.items && now.bytes == s.now.bytes && now.total == s.now.total) return;
    s.now = now;
    if (s.posting) return;
    s.posting = true;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.25 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
      {
        std::lock_guard l(TheShown().mu);
        TheShown().posting = false;
      }
      [NSNotificationCenter.defaultCenter postNotificationName:@(rdm::kFileReceiveChangedNotification) object:nil];
    });
  }
  std::unique_lock<std::mutex> lock_;
};

// Waits for an asynchronous call (a clipboard's thread, with no lock of the hub's but `connecting`); not longer
// than needed when the session ends meanwhile. False: there is no answer, and it may still come: what the call
// writes its answer to must not be looked at.
bool Wait(const std::atomic<bool>& ending, void (^start)(dispatch_semaphore_t)) {
  dispatch_semaphore_t sem = dispatch_semaphore_create(0);
  start(sem);
  for (int i = 0; i < kWaitSeconds * 20; ++i) {
    if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(NSEC_PER_SEC / 20))) == 0) return true;
    if (ending) return false;
  }
  return false;
}

// ---- the prompt ---------------------------------------------------------------------

void Prompt(NSString* title, NSString* text, bool settings) {
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    CFOptionFlags response = 0;
    CFUserNotificationDisplayAlert(0, kCFUserNotificationNoteAlertLevel, nullptr, nullptr, nullptr, (__bridge CFStringRef)title,
                                   (__bridge CFStringRef)text, settings ? CFSTR("打开设置") : CFSTR("好"),
                                   settings ? CFSTR("以后再说") : nullptr, nullptr, &response);
    if (!settings || (response & 0x3) != kCFUserNotificationDefaultResponse) return;
    InHub()->retry_after = 0;  // try again at the next copy, not after the usual back-off
    NSURL* u = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.LoginItems-Settings.extension"];
    dispatch_async(dispatch_get_main_queue(), ^{ [NSWorkspace.sharedWorkspace openURL:u]; });
  });
}

// ---- the extension ------------------------------------------------------------------

NSXPCConnection* Connect(const std::atomic<bool>& ending, std::string* error);

// Takes a connection to the extension's service into use.
void Use(NSXPCConnection* conn) {
  conn.remoteObjectInterface = [NSXPCInterface interfaceWithProtocol:@protocol(RDMFilesExtension)];
  conn.exportedInterface = [NSXPCInterface interfaceWithProtocol:@protocol(RDMFilesHost)];
  conn.exportedObject = [RDMFilesHub shared];
  __weak NSXPCConnection* weak = conn;
  auto lost = ^{
    {
      InHub h;
      if (h->conn != weak) return;
      h->conn = nil;
      h->book.NobodyWaits();
      if (h->published.empty()) return;
    }
    // The copies are shown again by a new process of the extension, not only when the peer copies next.
    Log("the extension has gone; connecting again");
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
      static const std::atomic<bool> never{false};
      std::string error;
      Connect(never, &error);
    });
  };
  conn.invalidationHandler = lost;
  conn.interruptionHandler = lost;
  [conn resume];
}

// Adds the domain and connects to the extension.
NSXPCConnection* ConnectOnce(const std::atomic<bool>& ending, NSFileProviderDomain* __strong* domain, NSURL* __strong* root,
                             std::string* error) {
  __block NSError* err = nil;
  if (!*domain) {
    NSFileProviderDomain* d = [[NSFileProviderDomain alloc] initWithIdentifier:@"files" displayName:@"RDMachine"];
    if (!Wait(ending, ^(dispatch_semaphore_t sem) {
          [NSFileProviderManager addDomain:d
                         completionHandler:^(NSError* e) {
                           err = e;
                           dispatch_semaphore_signal(sem);
                         }];
        })) {
      *error = "adding the File Provider domain timed out";
      return nil;
    }
    if (err) {
      *error = "cannot add the File Provider domain: " + Std(err.localizedDescription);
      return nil;
    }
    *domain = d;
  }
  if (!*root) {
    __block NSURL* found = nil;
    NSFileProviderManager* m = [NSFileProviderManager managerForDomain:*domain];  // (captured below)
    const bool answered = Wait(ending, ^(dispatch_semaphore_t sem) {
      [m getUserVisibleURLForItemIdentifier:NSFileProviderRootContainerItemIdentifier
                          completionHandler:^(NSURL* u, NSError* e) {
                            found = u;
                            err = e;
                            dispatch_semaphore_signal(sem);
                          }];
    });
    if (!answered || !found) {
      *error = "the RDMachine location is not available (turn it on in System Settings > General > Login Items & "
               "Extensions)" + (answered && err ? ": " + Std(err.localizedDescription) : std::string());
      return nil;
    }
    *root = found;
  }
  __block NSFileProviderService* service = nil;
  NSURL* root_url = *root;
  bool answered = Wait(ending, ^(dispatch_semaphore_t sem) {
    [NSFileManager.defaultManager
        getFileProviderServicesForItemAtURL:root_url
                          completionHandler:^(NSDictionary<NSFileProviderServiceName, NSFileProviderService*>* s, NSError* e) {
                            service = s[RDMFilesServiceName];
                            err = e;
                            dispatch_semaphore_signal(sem);
                          }];
  });
  if (!answered || !service) {
    *error = "the RDMachine location is turned off or not ready" +
             (answered && err ? ": " + Std(err.localizedDescription) : std::string());
    return nil;
  }
  __block NSXPCConnection* conn = nil;
  answered = Wait(ending, ^(dispatch_semaphore_t sem) {
    [service getFileProviderConnectionWithCompletionHandler:^(NSXPCConnection* c, NSError* e) {
      conn = c;
      err = e;
      dispatch_semaphore_signal(sem);
    }];
  });
  if (!answered || !conn) {
    *error = "cannot connect to the extension" + (answered && err ? ": " + Std(err.localizedDescription) : std::string());
    return nil;
  }
  Use(conn);
  return conn;
}

// The connection to the extension, made if there is none. Waits (never under the hub's lock).
NSXPCConnection* Connect(const std::atomic<bool>& ending, std::string* error) {
  Hub& h = TheHub();
  std::unique_lock one(h.connecting, std::defer_lock);
  while (!one.try_lock_for(std::chrono::milliseconds(50))) {
    if (!ending) continue;
    *error = "the session ends";
    return nil;
  }
  NSFileProviderDomain* domain = nil;
  NSURL* root = nil;
  {
    InHub g;
    if (h.conn) return h.conn;
    if (h.tests) return nil;
    if (Now() < h.retry_after) {
      *error = h.last_error;
      return nil;
    }
    domain = h.domain;
    root = h.root;
  }
  NSXPCConnection* conn = ConnectOnce(ending, &domain, &root, error);
  InHub g;
  h.domain = domain;
  h.root = root;
  if (!conn) {
    h.last_error = *error;
    if (!ending) h.retry_after = Now() + 30;
    return nil;
  }
  h.conn = conn;
  h.last_error.clear();
  Log("connected to the extension");
  // A new extension process knows nothing: show the copies again.
  for (const auto& [id, json] : h.published) [Proxy(conn) publish:json reply:^(NSString*){}];
  return conn;
}

}  // namespace

@implementation RDMFilesHub
+ (instancetype)shared {
  static RDMFilesHub* hub;
  static dispatch_once_t once;
  dispatch_once(&once, ^{ hub = [[RDMFilesHub alloc] init]; });
  return hub;
}
- (void)listItem:(NSString*)topItemID { InHub()->book.AskTree(Std(topItemID), Now()); }
- (void)fetchItem:(NSString*)itemID { InHub()->book.Ask(Std(itemID), Now()); }
- (void)cancelItem:(NSString*)itemID { InHub()->book.Cancel(Std(itemID), Now()); }
@end

namespace rdm {

void MacFileTarget::SetRequester(FileRequester* r) {
  NSFileProviderDomain* domain = nil;
  {
    InHub h;
    h->book.Connected(r, peer_, Now());
    if (std::exchange(h->held_back, false)) domain = h->domain;
  }
  if (!domain) return;
  NSError* e = [NSError errorWithDomain:NSFileProviderErrorDomain code:NSFileProviderErrorServerUnreachable userInfo:nil];
  [[NSFileProviderManager managerForDomain:domain] signalErrorResolved:e completionHandler:^(NSError*){}];
}

void MacFileTarget::DropRequester(FileRequester* r) { InHub()->book.Gone(r, Now()); }

std::vector<PasteWork> MacFileTarget::TakeWork(FileRequester* r) { return InHub()->book.TakeWork(r); }

void MacFileTarget::OnClipboard(uint64_t announce) { InHub()->book.OnClipboard(announce, Now()); }

bool MacFileTarget::Offered(uint64_t announce) {
  Shown& s = TheShown();
  std::lock_guard lock(s.mu);
  auto it = s.offered.find(announce);
  return it != s.offered.end() && Now() < it->second;
}

std::optional<std::vector<std::string>> MacFileTarget::Publish(uint64_t announce, const std::vector<FileEntry>& items,
                                                               const std::atomic<bool>& ending) {
  @autoreleasepool {
    std::string error, copy, root;
    NSXPCConnection* conn = Connect(ending, &error);
    if (!conn) {
      Log("copied files are pasted as names: " + error);
      return std::nullopt;
    }
    NSFileProviderDomain* domain = nil;
    bool known = false;
    {
      InHub h;
      root = Std(h->root.path);
      domain = h->domain;
      if (const std::string* id = h->book.IdOf(announce)) {
        copy = *id;
        known = true;
      } else {
        // Unique across runs: the system remembers items by identifier, and an
        // earlier run's "c1/0" (a failed fetch, in back-off) would stand in for
        // this one's.
        copy = "c" + std::to_string(static_cast<long long>(time(nullptr))) + "-" + std::to_string(++h->counter);
        h->book.Add(copy, announce, peer_, items, Now());
      }
    }
    std::vector<std::string> paths;
    for (const auto& e : items) paths.push_back(root + "/" + copy + "/" + e.path);
    if (known) return paths;
    NSData* entries = [NS(EncodeFileEntries(items)) dataUsingEncoding:NSUTF8StringEncoding];
    NSDictionary* d = @{
      @"copy" : NS(copy),
      @"items" : [NSJSONSerialization JSONObjectWithData:entries options:0 error:nil] ?: @[],
      @"cancel" : @YES
    };
    NSData* json = [NSJSONSerialization dataWithJSONObject:d options:0 error:nil];
    InHub()->published[copy] = json;
    __block NSString* failed = nil;
    const bool answered = Wait(ending, ^(dispatch_semaphore_t sem) {
      [[conn remoteObjectProxyWithErrorHandler:^(NSError* e) {
        failed = e.localizedDescription;
        dispatch_semaphore_signal(sem);
      }] publish:json
           reply:^(NSString* err) {
             failed = err;
             dispatch_semaphore_signal(sem);
           }];
    });
    if (!answered || failed) {
      Log("the extension did not take the copy: " + (answered ? Std(failed) : std::string("no answer")));
      return std::nullopt;  // (what the book has of it goes in a minute)
    }
    if (!domain) return paths;  // tests
    // The copy's folder shows its items on disk only once it is populated
    // (until then they wait for their parent). Listing it does that from a
    // Terminal, but not from the server running as a launchd agent: without
    // Full Disk Access the system will not populate a folder in
    // ~/Library/CloudStorage for it, and the paste then gets a file URL that
    // does not exist (Finder pastes the names as a text clipping). Asking the
    // File Provider to download the folder populates it whoever asks.
    NSString* folder = NS(root + "/" + copy);
    NSString* folder_id = NS(copy);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
      [[NSFileProviderManager managerForDomain:domain]
          requestDownloadForItemWithIdentifier:folder_id
                                requestedRange:NSMakeRange(NSNotFound, 0)
                             completionHandler:^(NSError* e) {
                               if (e) Log("populating the copy's folder: " + Std(e.localizedDescription));
                             }];
      for (int i = 0; i < 50; ++i) {
        NSArray* names = [NSFileManager.defaultManager contentsOfDirectoryAtPath:folder error:nil];
        if (names.count > 0) return;
        usleep(100000);
      }
      Log("the copy's items did not appear on disk within 5 s");
    });
    return paths;
  }
}

void MacFileTarget::OnNamesPasted(size_t too_many) {
  if (too_many > 0) {
    Prompt([NSString stringWithFormat:@"复制了 %zu 个文件，一次最多能粘贴 %zu 个", too_many, kMaxCopiedFiles],
           @"所以只粘贴了文件名。把它们放进一个文件夹再复制这个文件夹，就能一次粘贴过来。", false);
    return;
  }
  {
    InHub h;
    if (h->conn || h->last_error.empty()) return;  // not because RDMachine is off
    if (h->prompted != 0 && Now() - h->prompted < kPromptEverySeconds) return;
    h->prompted = Now();
  }
  Log("files were pasted as names; asking to turn RDMachine on");
  Prompt(@"要粘贴文件，请先打开 RDMachine",
         @"另一台 Mac 复制的是文件，这台 Mac 上还不能粘贴文件，所以只粘贴了文件名。\n\n"
         @"在“系统设置 → 通用 → 登录项与扩展”里打开 RDMachine（在“文件提供程序”下面），"
         @"之后在另一台 Mac 上重新复制一次，就能粘贴文件了。只需要打开一次。",
         true);
}

void MacFileTarget::OnList(uint64_t announce, uint32_t item, const std::vector<FileEntry>& entries,
                           const std::string& error) {
  if (!error.empty()) {
    InHub()->book.TreeError(announce, item, error);
    return;
  }
  @autoreleasepool {
    // Made before the hub is entered: a big folder's takes a while.
    uint64_t bytes = 0;
    for (const auto& e : entries) bytes += e.kind == FileKind::kFile ? e.size : 0;
    NSString* list = NS(EncodeFileEntries(entries));
    InHub h;
    const std::string* copy = h->book.TreeHere(announce, item, bytes);
    if (!copy || !h->conn) return;
    NSString* top = NS(*copy + "/" + std::to_string(item));
    NSString* json = [NSString stringWithFormat:@"{\"item\":\"%@\",\"entries\":%@}", top, list];
    [Proxy(h->conn) setTree:[json dataUsingEncoding:NSUTF8StringEncoding]];
  }
}

void MacFileTarget::OnFileStarted(uint64_t announce, uint32_t item, const FileEntry& e, const std::string& local_path) {
  @autoreleasepool { InHub()->book.FileStarted(announce, item, e.path, local_path, e.offset); }
}

void MacFileTarget::OnProgress(uint64_t announce, uint32_t item, const std::string& path, uint64_t bytes) {
  InHub()->book.FileProgress(announce, item, path, bytes);
}

void MacFileTarget::OnFileReady(uint64_t announce, uint32_t item, const FileEntry& e, const std::string& local_path) {
  if (e.kind != FileKind::kFile) return;  // folders and links are metadata only
  @autoreleasepool { InHub()->book.FileReady(announce, item, e.path, local_path, e.size); }
}

void MacFileTarget::OnItemDone(uint64_t announce, uint32_t item, const std::string& error) {
  InHub()->book.ItemDone(announce, item, error, Now());
}

FileReceiveProgress CurrentFileReceive() {
  Shown& s = TheShown();
  std::lock_guard lock(s.mu);
  FileReceiveProgress p;
  p.active = s.now.items > 0;
  p.name = s.now.name;
  p.items = s.now.items;
  p.bytes = s.now.bytes;
  p.total = s.now.total_known ? s.now.total : 0;
  const double now = Now();
  if (!p.active) {
    s.rate = s.rate_at = 0;
  } else if (s.rate_at == 0 || p.bytes < s.rate_bytes) {
    s.rate_at = now;
    s.rate_bytes = p.bytes;
  } else if (now - s.rate_at >= 0.5) {
    const double inst = static_cast<double>(p.bytes - s.rate_bytes) / (now - s.rate_at);
    s.rate = s.rate > 0 ? 0.7 * s.rate + 0.3 * inst : inst;
    s.rate_at = now;
    s.rate_bytes = p.bytes;
  }
  p.bytes_per_second = s.rate;
  return p;
}

void UseFilesExtensionForTests(void* xpc_connection, const std::string& root, const std::string& staging_dir) {
  NSXPCConnection* conn = (__bridge NSXPCConnection*)xpc_connection;
  Use(conn);
  InHub h;
  h->conn = conn;
  h->root = [NSURL fileURLWithPath:NS(root)];
  h->staging = staging_dir;
  h->tests = true;
}

std::string DescribeFileReceive(const FileReceiveProgress& p) {
  if (!p.active) return {};
  auto mb = [](double b) {
    char s[32];
    snprintf(s, sizeof s, b >= 100e6 ? "%.0f" : "%.1f", b / 1e6);
    return std::string(s);
  };
  std::string out = "正在接收“" + p.name + "”";
  if (p.items > 1) out += " 等 " + std::to_string(p.items) + " 项";
  out += " " + mb(static_cast<double>(p.bytes));
  out += p.total > 0 ? " / " + mb(static_cast<double>(p.total)) + " MB" : " MB";
  if (p.bytes_per_second > 1000) {
    char s[64];
    snprintf(s, sizeof s, " · %.1f MB/秒", p.bytes_per_second / 1e6);
    out += s;
    if (p.total > p.bytes) {
      const double left = static_cast<double>(p.total - p.bytes) / p.bytes_per_second;
      if (left < 60) {
        snprintf(s, sizeof s, " · 约 %.0f 秒", std::max(1.0, left));
      } else {
        snprintf(s, sizeof s, " · 约 %.0f 分钟", std::ceil(left / 60));
      }
      out += s;
    }
  }
  return out;
}

bool RegisterFileDomain(std::string* error) {
  if (!HasExtension()) {
    *error = "this app has no File Provider extension";
    return false;
  }
  NSFileProviderDomain* d = [[NSFileProviderDomain alloc] initWithIdentifier:@"files" displayName:@"RDMachine"];
  __block NSError* err = nil;
  static const std::atomic<bool> never{false};
  if (!Wait(never, ^(dispatch_semaphore_t sem) {
        [NSFileProviderManager addDomain:d
                       completionHandler:^(NSError* e) {
                         err = e;
                         dispatch_semaphore_signal(sem);
                       }];
      })) {
    *error = "timed out";
    return false;
  }
  if (err) {
    *error = Std(err.localizedDescription);
    return false;
  }
  return true;
}

std::shared_ptr<FileTarget> SystemFileTarget(const std::string& peer) {
  static const bool has = HasExtension();
  if (!has && !InHub()->tests) return nullptr;
  return std::make_shared<MacFileTarget>(peer);
}

std::string FileStagingDir() {
  static const std::string dir = [] {
    NSURL* caches = [NSFileManager.defaultManager URLsForDirectory:NSCachesDirectory inDomains:NSUserDomainMask].firstObject;
    NSString* bundle = NSBundle.mainBundle.bundleIdentifier ?: @"org.rdmachine";
    NSString* path = [[caches URLByAppendingPathComponent:bundle] URLByAppendingPathComponent:@"files"].path;
    // What an earlier run left (it ended without cleaning up).
    [NSFileManager.defaultManager removeItemAtPath:path error:nil];
    return Std(path);
  }();
  return dir;
}

}  // namespace rdm

NSImage* RDMFileProgressRing(double fraction) {
  const NSSize size = NSMakeSize(18, 18);
  NSImage* img = [NSImage imageWithSize:size
                                flipped:NO
                         drawingHandler:^BOOL(NSRect rect) {
                           const NSPoint c = NSMakePoint(NSMidX(rect), NSMidY(rect));
                           const CGFloat r = 6.5, w = 2.2;
                           // The track, faint (a template image keeps only alpha).
                           NSBezierPath* track = [NSBezierPath bezierPath];
                           [track appendBezierPathWithArcWithCenter:c radius:r startAngle:0 endAngle:360];
                           track.lineWidth = w;
                           [[NSColor colorWithWhite:0 alpha:0.3] setStroke];
                           [track stroke];
                           // What has arrived, clockwise from the top.
                           const double f = fraction < 0 ? 0.15 : std::clamp(fraction, 0.0, 1.0);
                           if (f > 0) {
                             NSBezierPath* arc = [NSBezierPath bezierPath];
                             [arc appendBezierPathWithArcWithCenter:c radius:r startAngle:90 endAngle:90 - 360 * f clockwise:YES];
                             arc.lineWidth = w;
                             arc.lineCapStyle = NSLineCapStyleRound;
                             [[NSColor blackColor] setStroke];
                             [arc stroke];
                           }
                           // A small arrow in the middle: something is coming in.
                           NSBezierPath* arrow = [NSBezierPath bezierPath];
                           [arrow moveToPoint:NSMakePoint(c.x, c.y + 2.6)];
                           [arrow lineToPoint:NSMakePoint(c.x, c.y - 2.4)];
                           [arrow moveToPoint:NSMakePoint(c.x - 2.2, c.y - 0.4)];
                           [arrow lineToPoint:NSMakePoint(c.x, c.y - 2.6)];
                           [arrow lineToPoint:NSMakePoint(c.x + 2.2, c.y - 0.4)];
                           arrow.lineWidth = 1.4;
                           arrow.lineCapStyle = NSLineCapStyleRound;
                           arrow.lineJoinStyle = NSLineJoinStyleRound;
                           [[NSColor blackColor] setStroke];
                           [arrow stroke];
                           return YES;
                         }];
  [img setTemplate:YES];
  return img;
}
