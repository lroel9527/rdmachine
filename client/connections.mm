#include "connections.h"

#include "remote_window.h"

using namespace rdmclient;

@implementation ConnectAttempt {
  std::shared_ptr<std::atomic<bool>> _over;  // shared with the thread that connects
}

- (instancetype)initTo:(NSString*)target into:(RemoteWindowController*)remote {
  if (!(self = [super init])) return nil;
  _target = [target copy];
  _remote = remote;
  _since = NSDate.date;
  _over = std::make_shared<std::atomic<bool>>(false);
  [NSNotificationCenter.defaultCenter addObserver:self
                                         selector:@selector(cancel)
                                             name:NSWindowWillCloseNotification
                                           object:remote.window];
  return self;
}

- (void)dealloc {
  std::fill(password.begin(), password.end(), '\0');
}

- (void)cancel {
  *_over = true;
}

- (BOOL)cancelled {
  return *_over;
}

- (std::function<bool(const std::string&)>)trusting:(std::function<bool(const std::string&)>)trust {
  return [over = _over, trust = std::move(trust)](const std::string& fingerprint) {
    return !*over && trust(fingerprint) && !*over;  // (it may ask the user, who may take a while)
  };
}

- (BOOL)loginIsNew {
  return !self.automatic && !password.empty();
}

@end

namespace rdmclient {

ConnectAttempt* AttemptTo(NSArray<ConnectAttempt*>* attempts, NSString* target) {
  const std::string key = MachineKey(target);
  for (ConnectAttempt* a in attempts) {
    if (!a.cancelled && !key.empty() && MachineKey(a.target) == key) return a;
  }
  return nil;
}

ConnectAttempt* AttemptInto(NSArray<ConnectAttempt*>* attempts, RemoteWindowController* remote) {
  for (ConnectAttempt* a in attempts) {
    if (!a.cancelled && a.remote == remote) return a;
  }
  return nil;
}

MachineRow DescribeMachine(NSDictionary* m, RemoteWindowController* remote, ConnectAttempt* attempt, NSNumber* online) {
  NSString* target = m[@"target"];
  NSString* who = [NSString stringWithFormat:@"%@ · %@", target, [m[@"user"] length] ? m[@"user"] : @"–"];
  const auto since = [](NSDate* t) { return DurationText(t ? static_cast<int64_t>(-t.timeIntervalSinceNow) : 0); };
  if (remote.isLive) {
    return {@"已连接", NSColor.systemGreenColor, [NSString stringWithFormat:@"%@ · %@", who, [remote liveDetail]], @"显示窗口"};
  }
  if (remote) {
    return {@"正在重连…", NSColor.systemOrangeColor,
            [NSString stringWithFormat:@"%@ · 断开 %@，最多重试 2 分钟", who, since(remote.reconnectingSince)], @"显示窗口"};
  }
  if (attempt) {
    return {@"正在连接…", NSColor.systemOrangeColor, [NSString stringWithFormat:@"%@ · 已等 %@", who, since(attempt.since)],
            @"取消"};
  }
  NSString* when = @"";
  if ([m[@"last"] isKindOfClass:NSDate.class]) {
    NSRelativeDateTimeFormatter* f = [[NSRelativeDateTimeFormatter alloc] init];
    f.locale = [NSLocale localeWithLocaleIdentifier:@"zh_CN"];
    NSDate* last = m[@"last"];
    when = -last.timeIntervalSinceNow < 60
               ? @" · 上次 刚刚"
               : [@" · 上次 " stringByAppendingString:[f localizedStringForDate:last relativeToDate:NSDate.date]];
  }
  return {!online ? @"" : online.boolValue ? @"在线" : @"离线", online.boolValue ? NSColor.systemBlueColor : nil,
          [NSString stringWithFormat:@"%@%@ · %@", who, when, HasSavedLogin(target) ? @"已保存密码" : @"需要密码"], @"连接"};
}

NSArray<NSString*>* DescribeCounts(const ConnectionCounts& c) {
  NSMutableArray* parts = [NSMutableArray array];
  if (c.live) [parts addObject:[NSString stringWithFormat:@"已连接 %d 台", c.live]];
  if (c.connecting) [parts addObject:[NSString stringWithFormat:@"正在连接 %d 台", c.connecting]];
  if (c.retrying) [parts addObject:[NSString stringWithFormat:@"正在重连 %d 台", c.retrying]];
  return parts;
}

// A window; two for one that shows another Mac; a dashed one while that is on
// its way.
NSString* StatusSymbol(const ConnectionCounts& c) {
  return c.live ? @"macwindow.on.rectangle" : c.connecting || c.retrying ? @"rectangle.dashed" : @"macwindow";
}

}  // namespace rdmclient
