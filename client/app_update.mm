#include "app_update.h"

#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>

#include "rdmachine/protocol.h"

extern char** environ;

namespace rdmclient {
namespace {

NSString* const kReopenKey = @"reopenAfterUpdate";
NSString* const kToldKey = @"toldToUpdateTo";
constexpr NSTimeInterval kReopenFor = 120;

AppBuild FromInfo(NSDictionary* info) {
  NSString* version = info[@"CFBundleShortVersionString"];
  NSString* build = info[@"CFBundleVersion"];
  AppBuild b;
  if ([version isKindOfClass:NSString.class]) b.version = version.UTF8String;
  if ([build isKindOfClass:NSString.class]) b.build = build.longLongValue;
  return b;
}

NSString* InfoPath(NSString* bundle) { return [bundle stringByAppendingPathComponent:@"Contents/Info.plist"]; }

}  // namespace

AppBuild RunningBuild() { return FromInfo(NSBundle.mainBundle.infoDictionary); }

std::optional<AppBuild> BuildOnDisk(NSString* bundle) {
  NSDictionary* info = [NSDictionary dictionaryWithContentsOfFile:InfoPath(bundle)];
  const AppBuild b = FromInfo(info);
  if (b.build <= 0 || b.version.empty()) return std::nullopt;
  return b;
}

InstalledApp::Stamp InstalledApp::Look() const {
  Stamp s{};
  size_t i = 0;
  for (NSString* path in @[ InfoPath(bundle_), [bundle_ stringByAppendingPathComponent:@"Contents/MacOS"] ]) {
    struct stat st{};
    if (stat(path.fileSystemRepresentation, &st) == 0) {
      s[i] = static_cast<int64_t>(st.st_ino);
      s[i + 1] = st.st_mtimespec.tv_sec * 1'000'000'000LL + st.st_mtimespec.tv_nsec;
      s[i + 2] = st.st_ctimespec.tv_sec * 1'000'000'000LL + st.st_ctimespec.tv_nsec;
    }
    i += 3;
  }
  return s;
}

std::optional<AppBuild> InstalledApp::Other(int64_t now_ms) {
  if (running_.build <= 0) return std::nullopt;  // no app bundle: a build being worked on
  const Stamp stamp = Look();
  if (stamp != stamp_) {
    stamp_ = stamp;
    changed_ms_ = now_ms;
    read_ = false;
    other_.reset();
  }
  if (!read_ && now_ms - changed_ms_ >= kSettledMs) {
    read_ = true;
    other_ = BuildOnDisk(bundle_);
    if (other_ == running_) other_.reset();
  }
  return other_;
}

bool OpenWhenGone(pid_t pid, NSString* bundle, bool front, NSString* opener) {
  // A shell of its own session, or it would go with the app it waits for.
  const char* script =
      "i=0; while kill -0 \"$1\" 2>/dev/null; do i=$((i+1)); [ $i -gt 200 ] && exit 1; sleep 0.1; done; "
      // (right after an installer macOS may not know the new app yet)
      "n=0; while [ $n -lt 5 ]; do if [ \"$4\" = front ]; then \"$2\" \"$3\"; else \"$2\" -g \"$3\"; fi && exit 0; "
      "n=$((n+1)); sleep 1; done; exit 1";
  const std::string id = std::to_string(pid);
  const std::string open = opener.fileSystemRepresentation, app = bundle.fileSystemRepresentation;
  const char* argv[] = {"/bin/sh", "-c", script, "sh", id.c_str(), open.c_str(), app.c_str(), front ? "front" : "", nullptr};
  posix_spawnattr_t attr;
  posix_spawn_file_actions_t files;
  if (posix_spawnattr_init(&attr) != 0) return false;
  if (posix_spawn_file_actions_init(&files) != 0) {
    posix_spawnattr_destroy(&attr);
    return false;
  }
  posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID | POSIX_SPAWN_CLOEXEC_DEFAULT);
  posix_spawn_file_actions_addopen(&files, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_addopen(&files, 1, "/dev/null", O_WRONLY, 0);
  posix_spawn_file_actions_addopen(&files, 2, "/dev/null", O_WRONLY, 0);
  pid_t child = 0;
  const int failed = posix_spawn(&child, argv[0], &files, &attr, const_cast<char* const*>(argv), environ);
  posix_spawn_file_actions_destroy(&files);
  posix_spawnattr_destroy(&attr);
  return failed == 0;
}

void SaveReopen(const Reopen& r) {
  [NSUserDefaults.standardUserDefaults
      setObject:@{@"targets" : r.targets, @"front" : @(r.front), @"at" : @(NSDate.date.timeIntervalSince1970)}
         forKey:kReopenKey];
  [NSUserDefaults.standardUserDefaults synchronize];  // this process is about to go
}

std::optional<Reopen> TakeReopen() {
  NSDictionary* saved = [NSUserDefaults.standardUserDefaults dictionaryForKey:kReopenKey];
  if (!saved) return std::nullopt;
  [NSUserDefaults.standardUserDefaults removeObjectForKey:kReopenKey];
  NSArray* targets = saved[@"targets"];
  NSNumber* at = saved[@"at"];
  NSNumber* front = saved[@"front"];
  if (![targets isKindOfClass:NSArray.class] || ![at isKindOfClass:NSNumber.class]) return std::nullopt;
  const NSTimeInterval ago = NSDate.date.timeIntervalSince1970 - at.doubleValue;
  if (ago < 0 || ago > kReopenFor) return std::nullopt;
  NSMutableArray<NSString*>* out = [NSMutableArray array];
  for (id t in targets) {
    if ([t isKindOfClass:NSString.class] && ![out containsObject:t]) [out addObject:t];
  }
  return Reopen{out, [front isKindOfClass:NSNumber.class] && front.boolValue};
}

bool TellToUpdate(const std::string& running, const std::string& client_since) {
  if (!rdm::OlderVersion(running, client_since)) return false;
  NSString* wanted = @(client_since.c_str());
  if ([[NSUserDefaults.standardUserDefaults stringForKey:kToldKey] isEqualToString:wanted]) return false;
  [NSUserDefaults.standardUserDefaults setObject:wanted forKey:kToldKey];
  return true;
}

}  // namespace rdmclient
