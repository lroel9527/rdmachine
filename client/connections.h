// Connections being made: what each needs and when it is over, and what the
// list and the menu bar icon say of them and of those there are.
#pragma once
#include "client_support.h"

@class RemoteWindowController;

// One connection being made. Several can be under way at once (a window
// connecting again after a drop while the user connects to another
// computer); each carries what it needs, nothing is read back from the form.
@interface ConnectAttempt : NSObject {
 @public
  std::string key, user, password;  // remembered once it works, if they are new (loginIsNew)
}
// To the computer at `target`, into the window of `remote`: closing that
// window gives it up.
- (instancetype)initTo:(NSString*)target into:(RemoteWindowController*)remote;
@property(nonatomic, readonly, copy) NSString* target;
@property(nonatomic, readonly) RemoteWindowController* remote;
@property(nonatomic, readonly) NSDate* since;
@property(nonatomic) BOOL reused;     // into a window that is already open (a reconnect)
@property(nonatomic) BOOL automatic;  // with a saved login rather than from the form

// Gives it up: whatever comes back is dropped, and it no longer logs in if it
// has not yet. Main thread, as all but the function `trusting:` gives.
- (void)cancel;
@property(nonatomic, readonly) BOOL cancelled;

// ClientOptions::trust_server for this attempt: `trust`, unless it is given up
// by then. That is asked before the login, on the thread that connects; a no
// ends the connection, so that one given up does not take the session over
// from the one the user made instead.
- (std::function<bool(const std::string&)>)trusting:(std::function<bool(const std::string&)>)trust;

// Whether its login is to be saved now that it has worked: one typed into the
// form. One from the keychain is there; to save it again would be to delete it
// first, and to lose it should the keychain then not take it back.
- (BOOL)loginIsNew;
@end

namespace rdmclient {

// The one under way to that computer, or into that window, if there is one;
// one that was given up does not count.
ConnectAttempt* AttemptTo(NSArray<ConnectAttempt*>* attempts, NSString* target);
ConnectAttempt* AttemptInto(NSArray<ConnectAttempt*>* attempts, RemoteWindowController* remote);

// What a row of the list says of a computer.
struct MachineRow {
  NSString* status;  // empty: not known
  NSColor* tint;     // nil: neutral
  NSString* detail;
  NSString* action;  // the button
};
// `remote`: its window; `attempt`: the connection being made to it; `online`:
// whether it answered lately. Each may be nil.
MachineRow DescribeMachine(NSDictionary* machine, RemoteWindowController* remote, ConnectAttempt* attempt,
                           NSNumber* online);

// How many computers are connected, being connected to, and being connected to
// again after a drop.
struct ConnectionCounts {
  int live = 0, connecting = 0, retrying = 0;
};
// For the list's last line and the icon's tooltip; empty if there are none.
NSArray<NSString*>* DescribeCounts(const ConnectionCounts& c);
// The menu bar icon.
NSString* StatusSymbol(const ConnectionCounts& c);

}  // namespace rdmclient
