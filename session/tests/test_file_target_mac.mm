// Copied files on their whole way in one process: two ClipboardSync with their threads, the app's side of the File
// Provider (file_target_mac.mm), NSXPC and the extension's own source. The path between the two Macs, the system and
// Finder are stand-ins. A pasteboard of the test's own; no File Provider domain is added, no window opens.
#import <AppKit/AppKit.h>
#import <FileProvider/FileProvider.h>
#include <gtest/gtest.h>
#include <sys/stat.h>

#include <atomic>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <thread>

#include "fake_clipboard.h"
#include "rdmachine/clipboard_sync.h"
#include "rdmachine/session/file_progress.h"
#include "rdmachine/session/system_clipboard.h"
#include "rdmachine/session/system_files.h"

// The parts of the extension (fileprovider/files_extension.m) the stand-in for the system uses.
@interface RDMServiceSource : NSObject
- (NSXPCListenerEndpoint*)makeListenerEndpointAndReturnError:(NSError**)error;
@end
@interface RDMItem : NSObject
@property(readonly) NSString *identifier, *parent, *name;
@end
@interface RDMModel : NSObject
+ (instancetype)shared;
@property NSURL* temporaryFolder;
@property(readonly) NSMutableDictionary<NSString*, RDMItem*>* items;
@property(readonly) dispatch_queue_t queue;
@end
@interface FilesExtension : NSObject
- (instancetype)initWithDomain:(id)domain;
- (id<NSFileProviderEnumerator>)enumeratorForContainerItemIdentifier:(NSString*)identifier
                                                             request:(id)request
                                                               error:(NSError**)error;
- (NSProgress*)fetchContentsForItemWithIdentifier:(NSString*)identifier
                                          version:(id)version
                                          request:(id)request
                                completionHandler:(void (^)(NSURL*, id, NSError*))handler;
@end

// Takes an enumeration, piece by piece.
@interface RDMTestObserver : NSObject
@property NSUInteger total, biggest;
@property NSData* next;
@property BOOL done;
@end
@implementation RDMTestObserver
- (void)didEnumerateItems:(NSArray*)items {
  self.total += items.count;
  self.biggest = MAX(self.biggest, items.count);
}
- (void)finishEnumeratingUpToPage:(NSData*)page {
  self.next = page;
  self.done = YES;
}
- (void)finishEnumeratingWithError:(NSError*)error {
  self.next = nil;
  self.done = YES;
}
@end

using namespace rdm;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

double Seconds() { return static_cast<double>(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) / 1e9; }

// Runs the main run loop until `f` is true.
bool Until(const std::function<bool()>& f, double seconds = 10) {
  const double end = Seconds() + seconds;
  while (!f()) {
    if (Seconds() > end) return false;
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
  }
  return true;
}

std::string Noise(size_t n, uint64_t x) {
  std::string s(n, '\0');
  for (size_t i = 0; i < n; ++i) {
    x = x * 6364136223846793005ull + 1442695040888963407ull;
    s[i] = static_cast<char>(x >> 56);
  }
  return s;
}

struct Fetch {
  std::atomic<bool> done{false};
  std::string data;
  NSInteger error = 0;
  NSProgress* progress = nil;
};

// The File Provider's side, once for the process (as the extension and the app's hub are).
struct System {
  System() {
    std::string tmpl = (fs::temp_directory_path() / "rdm-files-XXXXXX").string();
    dir = mkdtemp(tmpl.data());
    for (const char* d : {"root", "system", "staging"}) fs::create_directory(dir / d);
    RDMModel.shared.temporaryFolder = [NSURL fileURLWithPath:@((dir / "system").c_str())];
    extension = [[FilesExtension alloc] initWithDomain:nil];
    service = [[RDMServiceSource alloc] init];
    NSXPCConnection* c =
        [[NSXPCConnection alloc] initWithListenerEndpoint:[service makeListenerEndpointAndReturnError:nil]];
    UseFilesExtensionForTests((__bridge void*)c, dir / "root", dir / "staging");
    placeholders = std::thread([this] {
      while (!quit) {
        ShowPlaceholders();
        std::this_thread::sleep_for(20ms);
      }
    });
  }
  ~System() {
    quit = true;
    placeholders.join();
    std::error_code ec;
    fs::remove_all(dir, ec);
  }

  // A copy's items appear on disk a moment after they were published.
  void ShowPlaceholders() {
    @autoreleasepool {
      __block std::vector<fs::path> paths;
      dispatch_sync(RDMModel.shared.queue, ^{
        for (RDMItem* i in RDMModel.shared.items.allValues) {
          if ([i.identifier componentsSeparatedByString:@"/"].count == 2) {
            paths.push_back(dir / "root" / i.parent.UTF8String / i.name.UTF8String);
          }
        }
      });
      for (const fs::path& p : paths) {
        fs::create_directories(p.parent_path());
        if (!fs::exists(p)) std::ofstream(p).put('\0');
      }
    }
  }
  // The item that the file URL on a clipboard stands for.
  NSString* ItemAt(NSURL* url) {
    __block NSString* found = nil;
    dispatch_sync(RDMModel.shared.queue, ^{
      for (RDMItem* i in RDMModel.shared.items.allValues) {
        if ([i.parent isEqualToString:url.URLByDeletingLastPathComponent.lastPathComponent] &&
            [i.name isEqualToString:url.lastPathComponent]) {
          found = i.identifier;
        }
      }
    });
    return found;
  }
  // Finder copies the item.
  std::shared_ptr<Fetch> Copy(NSString* item) {
    auto f = std::make_shared<Fetch>();
    f->progress = [extension fetchContentsForItemWithIdentifier:item
                                                        version:nil
                                                        request:nil
                                              completionHandler:^(NSURL* url, id, NSError* error) {
                                                if (url) {
                                                  std::ifstream in(url.path.UTF8String, std::ios::binary);
                                                  std::stringstream s;
                                                  s << in.rdbuf();
                                                  f->data = s.str();
                                                }
                                                f->error = error.code;
                                                f->done = true;
                                              }];
    return f;
  }
  // How many items a folder has, and the most that came at once.
  std::pair<NSUInteger, NSUInteger> List(NSString* folder) {
    RDMTestObserver* seen = [[RDMTestObserver alloc] init];
    id<NSFileProviderEnumerator> e = [extension enumeratorForContainerItemIdentifier:folder request:nil error:nil];
    seen.next = NSFileProviderInitialPageSortedByName;
    while (seen.next) {
      seen.done = NO;
      NSData* page = seen.next;
      [e enumerateItemsForObserver:(id)seen startingAtPage:page];
      if (!Until([&] { return seen.done == YES; })) break;
    }
    return {seen.total, seen.biggest};
  }

  fs::path dir;
  FilesExtension* extension = nil;
  RDMServiceSource* service = nil;
  std::atomic<bool> quit{false};
  std::thread placeholders;
};

class FilesOnThisMac : public ::testing::Test {
 protected:
  static void SetUpTestSuite() { system_ = new System; }
  static void TearDownTestSuite() {
    delete system_;
    system_ = nullptr;
  }
  void SetUp() override {
    pb_ = [NSPasteboard pasteboardWithUniqueName];
    here_ = SystemClipboard(pb_.name.UTF8String);
    target_ = SystemFileTarget("peer");
    ASSERT_TRUE(target_);
    source_ = system_->dir / ("source-" + std::to_string(++sources_));
    fs::create_directory(source_);
    // The bulk channel, 40 MB/s.
    path_ = std::thread([this] {
      while (!quit_) {
        std::pair<uint32_t, std::string> m;
        {
          std::lock_guard lock(mu_);
          if (!bulk_.empty()) {
            m = std::move(bulk_.front());
            bulk_.pop_front();
          }
        }
        if (m.second.empty()) {
          std::this_thread::sleep_for(1ms);
          continue;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(m.second.size() / 40));
        std::lock_guard lock(mu_);
        if (!up_) continue;
        queued_ -= static_cast<int64_t>(m.second.size());
        crossed_ += m.second.size();
        Give(*b_, m.first, m.second);
      }
    });
    Connect();
  }
  void TearDown() override {
    Drop();
    quit_ = true;
    path_.join();
    [pb_ releaseGlobally];
  }

  static void Give(ClipboardSync& to, uint32_t type, std::string_view p) {
    to.OnMessage(type, reinterpret_cast<const uint8_t*>(p.data()), p.size());
  }
  void Connect() {
    ClipboardSync::Options oa, ob;
    oa.poll_ms = ob.poll_ms = 20;
    ob.file_target = target_;
    ob.file_staging_dir = system_->dir / "staging";
    oa.send_bulk = [this](uint32_t type, std::string_view p) {
      std::lock_guard lock(mu_);
      if (!up_) return false;
      queued_ += static_cast<int64_t>(p.size());
      bulk_.emplace_back(type, std::string(p));
      return true;
    };
    oa.bulk_queued = [this] { return queued_.load(); };
    auto send = [this](std::unique_ptr<ClipboardSync>& to) {
      return [this, &to](uint32_t type, std::string_view p) {
        std::lock_guard lock(mu_);
        if (up_) Give(*to, type, p);
        return up_;
      };
    };
    a_ = std::make_unique<ClipboardSync>(there_, send(b_), oa);
    b_ = std::make_unique<ClipboardSync>(here_, send(a_), ob);
    {
      std::lock_guard lock(mu_);
      up_ = true;
    }
    a_->Start();
    b_->Start();
  }
  void Drop() {
    {
      std::lock_guard lock(mu_);
      up_ = false;
      bulk_.clear();
      queued_ = 0;
    }
    b_->Stop();
    a_->Stop();
  }

  fs::path Write(const std::string& name, const std::string& data) {
    std::ofstream(source_ / name, std::ios::binary) << data;
    return source_ / name;
  }
  // Copied on the other Mac, and on the clipboard here.
  void Copy(const std::vector<fs::path>& paths) {
    ClipboardContent c = ClipboardContent::Text("the names");
    for (const auto& p : paths) c.files.push_back(p);
    const NSInteger before = pb_.changeCount;
    there_->CopyContent(c);
    ASSERT_TRUE(Arrived(before, paths.size()));
  }
  bool Arrived(NSInteger before, size_t files) {
    return Until([&] { return pb_.changeCount != before && pb_.pasteboardItems.count == files; });
  }
  // Finder pastes: the items its file URLs stand for.
  NSArray<NSString*>* Items() {
    NSMutableArray* items = [NSMutableArray array];
    for (NSPasteboardItem* i in pb_.pasteboardItems) {
      NSString* url = [i stringForType:NSPasteboardTypeFileURL];
      NSString* item = url ? system_->ItemAt([NSURL URLWithString:url]) : nil;
      if (item) [items addObject:item];
    }
    return items;
  }

  static inline System* system_ = nullptr;
  static inline int sources_ = 0;
  NSPasteboard* pb_ = nil;
  std::shared_ptr<FakeClipboard> there_ = std::make_shared<FakeClipboard>();
  std::shared_ptr<Clipboard> here_;
  std::shared_ptr<FileTarget> target_;
  fs::path source_;
  std::mutex mu_;  // the path
  bool up_ = false;
  std::deque<std::pair<uint32_t, std::string>> bulk_;
  std::atomic<int64_t> queued_{0};
  std::atomic<uint64_t> crossed_{0};
  std::unique_ptr<ClipboardSync> a_, b_;
  std::atomic<bool> quit_{false};
  std::thread path_;
};

}  // namespace

TEST_F(FilesOnThisMac, FilesAndFoldersAreCopiedByFinder) {
  fs::create_directories(source_ / "folder/sub");
  Copy({Write("a.txt", "hello"), source_ / "folder"});
  Write("folder/sub/x.txt", "in a folder");
  NSArray<NSString*>* items = Items();
  ASSERT_EQ(items.count, 2u);
  auto f = system_->Copy(items[0]);
  EXPECT_TRUE(Until([&] { return f->done.load(); }));
  EXPECT_EQ(f->data, "hello");
  EXPECT_EQ(system_->List(items[1]).first, 1u);
  EXPECT_EQ(system_->List([items[1] stringByAppendingString:@"/sub"]).first, 1u);
  f = system_->Copy([items[1] stringByAppendingString:@"/sub/x.txt"]);
  EXPECT_TRUE(Until([&] { return f->done.load(); }));
  EXPECT_EQ(f->data, "in a folder");
}

TEST_F(FilesOnThisMac, FindersCancelStopsItOnBothSides) {
  Copy({Write("big.bin", Noise(60'000'000, 1)), Write("small.txt", "small")});
  NSArray<NSString*>* items = Items();
  ASSERT_EQ(items.count, 2u);
  auto f = system_->Copy(items[0]);
  EXPECT_TRUE(Until([&] { return CurrentFileReceive().bytes > 5'000'000; }));
  [f->progress cancel];
  EXPECT_TRUE(Until([&] { return f->done.load(); }));
  EXPECT_EQ(f->error, NSUserCancelledError);
  std::this_thread::sleep_for(150ms);
  const uint64_t then = crossed_;
  std::this_thread::sleep_for(300ms);
  EXPECT_EQ(crossed_, then);
  EXPECT_LT(then, 30'000'000u);
  EXPECT_TRUE(Until([&] { return !CurrentFileReceive().active; }));
  // The next paste does not wait for anything of this one.
  f = system_->Copy(items[1]);
  EXPECT_TRUE(Until([&] { return f->done.load(); }, 1));
  EXPECT_EQ(f->data, "small");
}

TEST_F(FilesOnThisMac, ADropIsBridged) {
  const std::string big = Noise(30'000'000, 2);
  Copy({Write("big.bin", big)});
  auto f = system_->Copy(Items().firstObject);
  EXPECT_TRUE(Until([&] { return crossed_ > 10'000'000; }));
  Drop();
  std::this_thread::sleep_for(200ms);
  EXPECT_FALSE(f->done);  // Finder is kept waiting
  // A text paste is not: it gets nothing, at once.
  const double asked = Seconds();
  EXPECT_FALSE([pb_ stringForType:NSPasteboardTypeString]);
  EXPECT_LT(Seconds() - asked, 0.5);
  const NSInteger before = pb_.changeCount;
  Connect();
  EXPECT_TRUE(Until([&] { return f->done.load(); }));
  EXPECT_TRUE(f->data == big);
  EXPECT_LT(crossed_, big.size() + 5'000'000);
  // What was copied before the drop can be pasted after it.
  EXPECT_TRUE(Arrived(before, 1));
  EXPECT_EQ(Items().count, 1u);
  EXPECT_TRUE([[pb_ stringForType:NSPasteboardTypeString] isEqualToString:@"the names"]);
}

TEST_F(FilesOnThisMac, ALargeFolderIsHandedToTheSystemInPieces) {
  // (The system ends an extension that hands over more than 20,000 items at once.)
  fs::create_directory(source_ / "folder");
  for (int i = 0; i < 12'000; ++i) Write("folder/" + std::to_string(i), "");
  Copy({source_ / "folder"});
  const auto [total, biggest] = system_->List(Items().firstObject);
  EXPECT_EQ(total, 12'000u);
  EXPECT_LE(biggest, 5'000u);
}

TEST_F(FilesOnThisMac, TheMainThreadDoesNotWaitForTheExtension) {
  dispatch_async(RDMModel.shared.queue, ^{
    std::this_thread::sleep_for(2s);
  });
  ClipboardContent c = ClipboardContent::Text("late.txt");
  c.files = {Write("late.txt", "late")};
  there_->CopyContent(c);
  std::this_thread::sleep_for(300ms);  // the clipboard's thread is waiting for the extension's answer
  double longest = 0;
  for (int i = 0; i < 20; ++i) {
    const double t = Seconds();
    CurrentFileReceive();
    target_->Offered(1);
    longest = std::max(longest, Seconds() - t);
    std::this_thread::sleep_for(2ms);
  }
  EXPECT_LT(longest, 0.05);
  const double closing = Seconds();
  Drop();
  EXPECT_LT(Seconds() - closing, 0.5);
  dispatch_sync(RDMModel.shared.queue, ^{
                });
  // The copy was not taken for good, nor for names only: it is offered on the next connection.
  const NSInteger before = pb_.changeCount;
  Connect();
  EXPECT_TRUE(Arrived(before, 1));
  EXPECT_EQ(Items().count, 1u);
}
