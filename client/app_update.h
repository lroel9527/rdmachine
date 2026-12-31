// This app was installed again while it runs: macOS goes on with the old
// program until it is opened again, and nothing says so. What finds out that
// another build lies on disk, and what opens the app again.
#pragma once
#import <Foundation/Foundation.h>

#include <sys/types.h>

#include <array>
#include <cstdint>
#include <optional>
#include <string>

namespace rdmclient {

struct AppBuild {
  std::string version;  // "7.6.2"
  int64_t build = 0;    // the commit count: tells two builds of a version apart
  bool operator==(const AppBuild&) const = default;
};

// The one that runs (NSBundle keeps what it read at the start); build 0 for a
// program outside an app bundle.
AppBuild RunningBuild();
// What `bundle` is now, from its Info.plist. None while there is none.
std::optional<AppBuild> BuildOnDisk(NSString* bundle);

class InstalledApp {
 public:
  // An installer writes for a while: what it wrote counts once it has been
  // left alone for this long.
  static constexpr int64_t kSettledMs = 5'000;

  InstalledApp(NSString* bundle, AppBuild running) : bundle_([bundle copy]), running_(std::move(running)) {}
  // The build on disk if it is another one than runs: newer, or older (the
  // user went back). Ask every few seconds; unless a file changed, that is two
  // stat calls.
  std::optional<AppBuild> Other(int64_t now_ms);

 private:
  using Stamp = std::array<int64_t, 6>;
  Stamp Look() const;

  NSString* bundle_;
  AppBuild running_;
  Stamp stamp_{};
  int64_t changed_ms_ = 0;
  bool read_ = false;  // since it changed last
  std::optional<AppBuild> other_;
};

// Opens `bundle` once process `pid` is gone, which has 20 seconds for it (else
// nothing opens: it goes on after all). `front`: as the application in front.
// No if that cannot be arranged. `opener`: for tests.
bool OpenWhenGone(pid_t pid, NSString* bundle, bool front, NSString* opener = @"/usr/bin/open");

// What the app is to do when it opens again.
struct Reopen {
  NSArray<NSString*>* targets;  // the computers to connect to, which may be none
  bool front;                   // it was in front
};
void SaveReopen(const Reopen& r);
// Taken once, and only within two minutes, as long as the servers keep the
// desktops. None: it was opened by the user, as ever.
std::optional<Reopen> TakeReopen();

// Whether to tell the user that this client is older than the server wants it
// (client_since of its hello): once for every version that it wants.
bool TellToUpdate(const std::string& running, const std::string& client_since);

}  // namespace rdmclient
