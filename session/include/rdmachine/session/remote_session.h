#pragma once
// Client side of a whole session: control connection (with the known-hosts
// check), the rdaccel viewer, and keeping the control
// connection alive until either side ends the session.
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include <rdaccel/rdaccel.h>

#include "rdmachine/clipboard_sync.h"
#include "rdmachine/control_client.h"
#include "rdmachine/microphone_wire.h"
#include "rdmachine/session/known_hosts.h"
#include "rdmachine/session/shared_microphone.h"

namespace rdm {

// A trust_server callback backed by known_hosts: a pinned fingerprint must
// match; an unknown one is passed to `ask_first_time`, and remembered if it
// returns true. A changed one is reported through *changed and refused,
// unless `ask_changed` (old, new) accepts it: then the new one replaces the
// old (the user trusts the server's new identity, e.g. after a reinstall).
std::function<bool(const std::string&)> TrustWithKnownHosts(
    KnownHosts* known_hosts, std::string key, std::function<bool(const std::string& fingerprint)> ask_first_time,
    std::shared_ptr<bool> changed,
    std::function<bool(const std::string& old_fingerprint, const std::string& new_fingerprint)> ask_changed = {});

class RemoteSession {
 public:
  struct Options {
    ClientOptions control;
    // The application's callbacks (rda_viewer_config_default first), for each
    // picture connection of the session in turn. on_message: see
    // DeliverMessages().
    rda_viewer_config viewer;
    // Clipboard shared with the server (docs/protocol.md, "剪贴板"); null =
    // not shared. Only copies made after connecting are offered, and only
    // fetched when pasted over there. Clipboard messages are then not passed
    // to viewer.on_message.
    std::shared_ptr<Clipboard> clipboard;
    ClipboardMode clipboard_mode = ClipboardMode::kBoth;
    // Fetch what the server copies right away instead of when it is pasted
    // (a process with no main run loop, such as the command-line client).
    bool clipboard_fetch_on_announce = false;
    // Where files the server copied appear when pasted here (null: as their
    // names), and where they are written on the way (docs/file-paste.md).
    std::shared_ptr<FileTarget> file_target;
    std::string file_staging_dir;
    std::function<void(const std::string&)> log;  // may be empty
    // Sound (docs/audio.md): ask for the server's sound (session_request.
    // audio); when the session has it (session_ready.audio), the main
    // picture's viewer takes it and a player plays it on this computer's
    // default output device, or on none at all with audio_null_device (the
    // command-line client, tests: read and thrown away).
    bool audio = false;
    bool audio_null_device = false;
    // Whether this computer's output is muted or at volume 0 (1), audible (0)
    // or not known (-1): checked about once a second; while it is muted the
    // sound is paused (nobody hears it; docs/audio.md, 5.6). Empty: the
    // player's own read-only check (rda_audio_player_output_muted). Tests
    // set it.
    std::function<int()> output_muted;
    // This computer's microphone, for the applications over there
    // (docs/microphone.md): opened when the server says that one records, and
    // only then. microphone_offer: whether it may, at first
    // (SetMicrophone). Null: the server never hears of one.
    std::shared_ptr<SharedMicrophone> microphone;
    MicrophoneOffer microphone_offer;
    // The session ended from the other side or the network: "server_closed",
    // "connection_lost", "media_lost", or the server's bye reason. Runs on
    // the session's own thread: do not destroy the session from it.
    std::function<void(const std::string& reason)> on_ended;
    // The server moved the session to another graphical session of that
    // computer (docs/protocol.md, "会话迁移"): there is a new picture
    // connection, and what the application told the old one (desktop size,
    // input source, picture mode) has to be said again. The new one's
    // messages come after this. Runs on the session's own thread.
    std::function<void(const SessionReady& session)> on_moved;
    // The server said the session is moving (session_moving, with its
    // reason): there is no picture connection until on_moved, or on_ended,
    // follows. Session thread.
    std::function<void(const std::string& reason)> on_moving;
    // true: nothing heard from the server for kStallAfter (the network or
    // the server may be gone; on_ended follows if it stays silent); false:
    // heard again. Session thread.
    std::function<void(bool stalled)> on_stalled;
  };

  static constexpr std::chrono::seconds kStallAfter{4};

  // Connects and waits until the picture's connection is up. On failure
  // returns null with *result describing why (result->error).
  static std::unique_ptr<RemoteSession> Start(Options options, ConnectResult* result);

  ~RemoteSession();  // Close()

  // The application has the session now, and hears what the server says
  // (viewer.on_message): first what came since Start(), then the rest as it
  // comes, in order. Until then all of it waits here. Call it once, from any
  // thread but a callback's.
  void DeliverMessages();

  // Sends through the current picture connection (RDA_ERR_CLOSED while the
  // session moves). Thread-safe.
  rda_status SendInput(const rda_input_event& ev);
  rda_status SendMessage(uint32_t type, const uint8_t* payload, size_t n);
  // In order with SendInput (rda_viewer_send_input_message): the client's
  // input method (docs/ime.md).
  rda_status SendInputMessage(uint32_t type, const uint8_t* payload, size_t n);
  // Sound: pause it (the user turned it off in the menu): the server sends
  // nothing meanwhile (kAudioControlMessageType). Said again after a move.
  // The sound is also paused while this computer's output is muted (see
  // Options::output_muted). Thread-safe.
  void SetAudioPaused(bool paused);
  // Paused now, for whichever reason.
  bool audio_paused() const;
  // Nobody can see the main picture (its window is hidden): the server sends
  // none until it is seen again (kPictureControlMessageType; an older server
  // goes on sending). Said again after a move. Thread-safe.
  void SetPicturePaused(bool paused);
  // Whether the applications over there may use this computer's microphone:
  // the user's choice, and why it would give nothing as far as the
  // application knows ("no_permission": it is then not opened). Said again
  // after a move. Thread-safe.
  void SetMicrophone(const MicrophoneOffer& offer);
  // What the server said of it last (none: nothing yet, or it is older than
  // 7.7.0), and why this side gives no sound (MicrophoneOffer::problem).
  std::optional<MicrophoneState> microphone_state() const;
  std::string microphone_problem() const;
  // Whether the current session plays sound (a player is running).
  bool audio_playing() const;
  // Whether this session asked for sound (Options::audio), and the protocol
  // revision both sides speak (protocol.h; sound needs 3).
  bool audio_requested() const { return options_.audio; }
  int revision() const { return revision_; }
  // What this session received so far, over all its picture connections
  // (the main one, extra displays, those a move replaced), sound included:
  // rdaccel's payload bytes, without packet headers and resends. Still
  // valid after Close(). Thread-safe.
  uint64_t BytesReceived() const;
  // The statistics of the current picture connection. Thread-safe.
  rda_status ViewerStats(rda_viewer_stats* out) const;
  // The current viewer, for tests: a move destroys it (null until on_moved).
  rda_viewer* viewer() const;
  SessionReady session() const;
  // Extended desktop (docs/protocol.md, "扩展桌面"): connects the picture
  // of session().extra_displays[i] with `config` (the application's
  // callbacks for that display's window) and waits until it is up. Blocks
  // up to a few seconds: not on the main thread, nor from a callback. A
  // move drops the extra pictures; connect them again from the new session(),
  // after on_moved.
  bool ConnectExtra(size_t i, rda_viewer_config config, std::string* error);
  // Input for extra display i (its coordinates are its own picture's).
  rda_status SendExtraInput(size_t i, const rda_input_event& ev);
  // SetPicturePaused for extra display i.
  void SetExtraPicturePaused(size_t i, bool paused);
  // Sends bye and tears everything down. Not from on_ended or a viewer
  // callback. `coming_back`: the user goes on in a moment (the application
  // starts again as another version): the server keeps the desktop, as it does
  // for a connection that was lost.
  void Close(bool coming_back = false);

 private:
  // One picture connection and all that belongs to it. A move ends it and
  // makes another, which knows nothing of what was said on this one.
  struct Picture;

  RemoteSession();
  // Makes the picture connection for `ready` and waits until it is up; null
  // with *error if it does not come. Then it is the session's (Use).
  std::unique_ptr<Picture> Connect(const SessionReady& ready, std::string* error);
  void Use(std::unique_ptr<Picture> picture, const SessionReady& ready);
  // Ends the current picture connection, if there is one.
  void TakeDown();
  // The application knows of `picture` now: its messages may go to it.
  void Told(Picture* picture);
  void DeliverWaiting();  // gate_mu_ held

  void KeepAlive();
  // A session_ready while the session runs: the session moved. Makes the new
  // picture connection; false if it cannot.
  bool FollowMove(const SessionReady& ready);
  // Tells the server what is paused, and whether there is a microphone for it,
  // where it does not know it yet (mu_ held).
  void SayPauses();
  MicrophoneOffer OfferLocked() const;
  // Opens or closes this side's microphone after what the server said and
  // what the user wants (mu_ held).
  void FollowMicrophone();
  void CheckMicrophone();
  void SetVoiceBitrate();  // (mu_ held)
  void CheckOutputMuted();

  std::string MediaHostAddress() const;
  rda_state WaitConnected(rda_viewer* v) const;
  // The viewer's callbacks go through these (user = its Picture), so that the
  // session can take the clipboard's messages and hold the others back; the
  // rest are passed on to options_.viewer.
  rda_viewer_config ViewerConfig(Picture* picture) const;
  static void OnStreamInfo(void* user, int32_t width, int32_t height);
  static void OnFrame(void* user, const rda_image* bgra, const rda_rect* changed, size_t changed_count,
                      const rda_frame_info* info);
  static void OnCursor(void* user, const rda_cursor_state* state);
  static void OnState(void* user, rda_state state, rda_status reason);
  static void OnMessage(void* user, uint32_t type, const uint8_t* payload, size_t n);

  Options options_;
  std::unique_ptr<ClientConnection> control_;
  int revision_ = 0;       // negotiated at the hello
  int media_wait_ms_ = 0;  // how long a picture connection gets; longer on a far link (Start)

  // Every key and mouse move takes it: nothing slow is done under it.
  // Guards what follows, but for one thing: only thread_ (before it runs:
  // Start(); after: Close()) replaces picture_, and may read it without.
  mutable std::mutex mu_;
  std::unique_ptr<Picture> picture_;  // null while the session moves, and at the end
  SessionReady session_;
  uint64_t retired_bytes_ = 0;   // what picture connections that are gone received
  bool audio_paused_ = false;    // what the user asked for (SetAudioPaused)
  bool output_muted_ = false;    // this computer's output is muted (thread_ checks)
  bool picture_paused_ = false;  // nobody sees the main picture (SetPicturePaused)
  MicrophoneOffer microphone_offer_;  // SetMicrophone
  std::string microphone_fault_;      // what is wrong with it once it is open (thread_ checks)
  bool text_mode_ = false;            // the data saver: less for the voice too

  // The application's messages wait until it has the session, and until it
  // knows of the picture connection they come from. Taken before mu_ (the
  // application may send something when it gets one).
  std::mutex gate_mu_;
  bool has_session_ = false;
  Picture* told_ = nullptr;

  std::atomic<bool> stop_{false};
  std::string lost_;  // why the session ended, if it was lost: the bye says so. thread_'s until it is joined
  std::thread thread_;
};

}  // namespace rdm
