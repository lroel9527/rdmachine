#include "rdmachine/session/remote_session.h"

#include <algorithm>
#include <chrono>
#include <utility>
#include <vector>

#include "rdmachine/audio_control.h"
#include "rdmachine/client_report.h"
#include "rdmachine/picture_mode.h"
#include "rdmachine/server_session.h"  // ExtraDisplaySecrets
#include "rdmachine/session/viewer.h"

namespace rdm {

std::function<bool(const std::string&)> TrustWithKnownHosts(
    KnownHosts* known_hosts, std::string key, std::function<bool(const std::string& fingerprint)> ask_first_time,
    std::shared_ptr<bool> changed,
    std::function<bool(const std::string& old_fingerprint, const std::string& new_fingerprint)> ask_changed) {
  return [known_hosts, key = std::move(key), ask = std::move(ask_first_time), changed,
          ask_changed = std::move(ask_changed)](const std::string& fp) {
    switch (known_hosts->Check(key, fp)) {
      case KnownHosts::Verdict::kTrusted:
        return true;
      case KnownHosts::Verdict::kChanged: {
        const std::string old = known_hosts->Lookup(key).value_or("");
        if (ask_changed && ask_changed(old, fp)) {
          std::string error;
          known_hosts->Remember(key, fp, &error);
          return true;
        }
        if (changed) *changed = true;
        return false;
      }
      case KnownHosts::Verdict::kUnknown:
        break;
    }
    if (!ask || !ask(fp)) return false;
    std::string error;
    known_hosts->Remember(key, fp, &error);  // still connect if saving fails
    return true;
  };
}

namespace {

// What came over the network for it, resends and parities included.
uint64_t ReceivedBy(const rda_viewer* v) {
  rda_viewer_stats st{};
  st.struct_size = sizeof(st);
  return v && rda_viewer_get_stats(v, &st) == RDA_OK ? st.wire_bytes_received : 0;
}

rda_status SendTo(rda_viewer* v, uint32_t type, const std::string& payload) {
  return rda_viewer_send_message(v, type, reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
}

long long MsSince(std::chrono::steady_clock::time_point t) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t).count();
}

}  // namespace

struct RemoteSession::Picture {
  explicit Picture(RemoteSession* s) : session(s) {}
  Picture(const Picture&) = delete;
  Picture& operator=(const Picture&) = delete;
  ~Picture() {
    if (listening) session->options_.microphone->Leave(this);  // before its viewer goes
    StopClipboard();
    for (rda_viewer* v : extras) {
      if (v) rda_viewer_destroy(v);
    }
    if (player) rda_audio_player_destroy(player);
    if (viewer) rda_viewer_destroy(viewer);  // no callback of it runs after this
  }

  // Its thread sends through the viewer, whose messages go on reaching it
  // until that is gone too.
  void StopClipboard() {
    if (clipboard) clipboard->Stop();
  }
  uint64_t BytesReceived() const {
    uint64_t n = ReceivedBy(viewer);
    for (const rda_viewer* v : extras) n += ReceivedBy(v);
    return n;
  }

  RemoteSession* const session;
  std::unique_ptr<ClipboardSync> clipboard;  // null: not shared
  rda_viewer* viewer = nullptr;
  rda_audio_player* player = nullptr;  // plays the viewer's sound
  std::vector<rda_viewer*> extras;     // by extra display; null: not connected
  // What the server was told on this connection (at first nothing is paused).
  bool sound_paused = false, picture_paused = false;
  MicrophoneOffer microphone_offered;
  // What it said of the microphone, and whether ours goes to it (both under
  // the session's mu_).
  std::optional<MicrophoneState> microphone;
  bool listening = false;
  std::chrono::steady_clock::time_point listening_since{};
  uint64_t voice_packets = 0;  // when it began
  std::atomic<bool> refused{false};  // the last of its sound was not taken (rda_viewer_submit_voice)
  // Its messages to the application: they go straight on once `open`, and
  // wait until then (under gate_mu_).
  std::atomic<bool> open{false};
  std::vector<std::pair<uint32_t, std::string>> waiting;
};

RemoteSession::RemoteSession() = default;

// The picture goes to the address the control connection reached, not to a
// new lookup of the host name: a name with several addresses (IPv4 and IPv6,
// or a computer on several networks) could resolve to another one, from
// which the server's packets would not come.
std::string RemoteSession::MediaHostAddress() const {
  const std::string ip = control_ ? control_->peer_ip() : std::string();
  return ip.empty() ? options_.control.host : ip;
}

rda_viewer_config RemoteSession::ViewerConfig(Picture* picture) const {
  const rda_viewer_config& app = options_.viewer;
  rda_viewer_config c = app;
  c.user = picture;
  c.on_stream_info = app.on_stream_info ? &RemoteSession::OnStreamInfo : nullptr;
  c.on_frame = app.on_frame ? &RemoteSession::OnFrame : nullptr;
  c.on_cursor = app.on_cursor ? &RemoteSession::OnCursor : nullptr;
  c.on_state = app.on_state ? &RemoteSession::OnState : nullptr;
  c.on_message = &RemoteSession::OnMessage;
  return c;
}

void RemoteSession::OnStreamInfo(void* user, int32_t width, int32_t height) {
  const auto& app = static_cast<Picture*>(user)->session->options_.viewer;
  app.on_stream_info(app.user, width, height);
}

void RemoteSession::OnFrame(void* user, const rda_image* bgra, const rda_rect* changed, size_t changed_count,
                            const rda_frame_info* info) {
  const auto& app = static_cast<Picture*>(user)->session->options_.viewer;
  app.on_frame(app.user, bgra, changed, changed_count, info);
}

void RemoteSession::OnCursor(void* user, const rda_cursor_state* state) {
  const auto& app = static_cast<Picture*>(user)->session->options_.viewer;
  app.on_cursor(app.user, state);
}

void RemoteSession::OnState(void* user, rda_state state, rda_status reason) {
  const auto& app = static_cast<Picture*>(user)->session->options_.viewer;
  app.on_state(app.user, state, reason);
}

void RemoteSession::OnMessage(void* user, uint32_t type, const uint8_t* payload, size_t n) {
  auto* p = static_cast<Picture*>(user);
  if (ClipboardSync::IsClipboardMessage(type) && p->clipboard) {
    p->clipboard->OnMessage(type, payload, n);
    return;
  }
  if (type == kMicrophoneStateMessageType) {
    if (const auto state = DecodeMicrophoneState(std::string(reinterpret_cast<const char*>(payload), n))) {
      RemoteSession* const s = p->session;
      std::lock_guard lock(s->mu_);
      p->microphone = state;
      if (p == s->picture_.get()) s->FollowMicrophone();
    }
    return;
  }
  const auto& app = p->session->options_.viewer;
  if (!app.on_message) return;
  if (!p->open) {
    std::lock_guard gate(p->session->gate_mu_);
    if (!p->open) {
      p->waiting.emplace_back(type, std::string(reinterpret_cast<const char*>(payload), n));
      return;
    }
  }
  app.on_message(app.user, type, payload, n);
}

void RemoteSession::DeliverWaiting() {
  if (!has_session_ || !told_ || told_->open) return;
  const auto& app = options_.viewer;
  for (const auto& [type, payload] : told_->waiting) {
    app.on_message(app.user, type, reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
  }
  told_->waiting.clear();
  told_->open = true;
}

void RemoteSession::DeliverMessages() {
  std::lock_guard gate(gate_mu_);
  has_session_ = true;
  DeliverWaiting();
}

void RemoteSession::Told(Picture* picture) {
  std::lock_guard gate(gate_mu_);
  told_ = picture;
  DeliverWaiting();
}

// Waits until the viewer connects or gives up, as long as a picture
// connection gets, or until the session is closed.
rda_state RemoteSession::WaitConnected(rda_viewer* v) const {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(media_wait_ms_);
  for (;;) {
    const rda_state s = rda_viewer_get_state(v);
    if (s != RDA_STATE_CONNECTING || stop_ || std::chrono::steady_clock::now() >= deadline) return s;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
}

std::unique_ptr<RemoteSession::Picture> RemoteSession::Connect(const SessionReady& ready, std::string* error) {
  auto p = std::make_unique<Picture>(this);
  // Before the viewer: the server's messages may come at once.
  if (options_.clipboard && options_.clipboard_mode != ClipboardMode::kOff) {
    Picture* raw = p.get();
    ClipboardSync::Options so;
    so.mode = options_.clipboard_mode;
    so.fetch_on_announce = options_.clipboard_fetch_on_announce;
    so.log = options_.log;
    so.file_target = options_.file_target;
    so.file_staging_dir = options_.file_staging_dir;
    so.send_bulk = [raw](uint32_t type, std::string_view payload) {
      return rda_viewer_send_bulk_message(raw->viewer, type, reinterpret_cast<const uint8_t*>(payload.data()),
                                          payload.size()) == RDA_OK;
    };
    so.bulk_queued = [raw] { return rda_viewer_bulk_queued_bytes(raw->viewer); };
    p->clipboard = std::make_unique<ClipboardSync>(
        options_.clipboard,
        [raw](uint32_t type, std::string_view payload) {
          return rda_viewer_send_message(raw->viewer, type, reinterpret_cast<const uint8_t*>(payload.data()),
                                         payload.size()) == RDA_OK;
        },
        std::move(so));
  }

  rda_viewer_config vc = ViewerConfig(p.get());
  vc.audio = ready.audio ? 1 : 0;  // the main picture only
  vc.voice = options_.microphone ? 1 : 0;
  if (CreateSessionViewer(MediaHostAddress(), ready, vc, &p->viewer, error) != RDA_OK) return nullptr;
  const rda_state st = WaitConnected(p->viewer);
  if (st != RDA_STATE_CONNECTED) {
    *error = st == RDA_STATE_DISCONNECTED ? "the picture connection was refused"
                                          : "the picture connection timed out (UDP blocked?)";
    return nullptr;
  }

  if (ready.audio) {
    rda_audio_player_config pc;
    rda_audio_player_config_default(&pc);
    pc.null_device = options_.audio_null_device ? 1 : 0;
    std::string how = options_.audio_null_device ? "sound: on (null device)" : "sound: on";
    if (rda_audio_player_create(p->viewer, &pc, &p->player) != RDA_OK) {
      p->player = nullptr;
      how = std::string("sound: no player: ") + rda_last_error();
    }
    if (options_.log) options_.log(how);
  }
  if (p->clipboard) p->clipboard->Start();
  return p;
}

void RemoteSession::Use(std::unique_ptr<Picture> picture, const SessionReady& ready) {
  {
    std::lock_guard lock(mu_);
    picture_ = std::move(picture);
    session_ = ready;
    SetVoiceBitrate();
    SayPauses();
    FollowMicrophone();  // (its word may have come already)
  }
  if (ready.audio) CheckOutputMuted();
}

void RemoteSession::TakeDown() {
  std::unique_ptr<Picture> old;
  {
    std::lock_guard lock(mu_);
    old = std::move(picture_);
    if (old) retired_bytes_ += old->BytesReceived();
  }
  if (!old) return;
  {
    // What it still had for the application goes with it.
    std::lock_guard gate(gate_mu_);
    if (told_ == old.get()) told_ = nullptr;
  }
}

std::unique_ptr<RemoteSession> RemoteSession::Start(Options options, ConnectResult* result) {
  const auto connect_start = std::chrono::steady_clock::now();
  options.control.request.audio = options.audio;
  *result = ConnectAndStartSession(options.control);
  if (!result->error.empty()) return nullptr;
  const long long connect_took = MsSince(connect_start);

  std::unique_ptr<RemoteSession> s(new RemoteSession());
  s->options_ = std::move(options);
  s->microphone_offer_ = s->options_.microphone_offer;
  s->text_mode_ = s->options_.control.request.text_mode;
  // How long the picture's connection gets: on a far link (a 500 ms round
  // trip) its handshake alone takes seconds, so it grows with what logging
  // in took (a few round trips), up to 15 s.
  s->media_wait_ms_ = static_cast<int>(std::clamp<long long>(
      2 * connect_took, s->options_.control.timeout_ms, std::max(s->options_.control.timeout_ms, 15000)));
  s->control_ = std::move(result->connection);
  s->revision_ = result->revision;
  std::unique_ptr<Picture> picture = s->Connect(result->session, &result->detail);
  if (!picture) {
    result->error = "media_failed";
    // The bye says so (Close): the server keeps the desktop, perhaps the one
    // it has kept since the connection before, for the next try.
    s->lost_ = "media_lost";
    return nullptr;
  }
  Picture* const first = picture.get();
  s->Use(std::move(picture), result->session);
  s->Told(first);  // by having the session (DeliverMessages)
  if (s->options_.log) {
    s->options_.log("connected in " + std::to_string(MsSince(connect_start)) + " ms, " + std::to_string(connect_took) +
                    " of them until the session was ready");
  }
  s->thread_ = std::thread([raw = s.get()] { raw->KeepAlive(); });
  return s;
}

rda_status RemoteSession::SendInput(const rda_input_event& ev) {
  std::lock_guard lock(mu_);
  return picture_ ? rda_viewer_send_input(picture_->viewer, &ev) : RDA_ERR_CLOSED;
}

rda_status RemoteSession::SendMessage(uint32_t type, const uint8_t* payload, size_t n) {
  std::lock_guard lock(mu_);
  if (type == kPictureModeMessageType) {
    // The data saver's voice goes with it, as the server's sound does.
    if (const auto m = DecodePictureMode(std::string(reinterpret_cast<const char*>(payload), n))) text_mode_ = m->text_mode;
    SetVoiceBitrate();
  }
  return picture_ ? rda_viewer_send_message(picture_->viewer, type, payload, n) : RDA_ERR_CLOSED;
}

rda_status RemoteSession::SendInputMessage(uint32_t type, const uint8_t* payload, size_t n) {
  std::lock_guard lock(mu_);
  return picture_ ? rda_viewer_send_input_message(picture_->viewer, type, payload, n) : RDA_ERR_CLOSED;
}

uint64_t RemoteSession::BytesReceived() const {
  std::lock_guard lock(mu_);
  return retired_bytes_ + (picture_ ? picture_->BytesReceived() : 0);
}

rda_status RemoteSession::ViewerStats(rda_viewer_stats* out) const {
  std::lock_guard lock(mu_);
  return picture_ ? rda_viewer_get_stats(picture_->viewer, out) : RDA_ERR_CLOSED;
}

rda_viewer* RemoteSession::viewer() const {
  std::lock_guard lock(mu_);
  return picture_ ? picture_->viewer : nullptr;
}

SessionReady RemoteSession::session() const {
  std::lock_guard lock(mu_);
  return session_;
}

// Both reasons to pause the sound, and the hidden picture, are the session's;
// what the server knows of them is its picture connection's. Under one lock,
// so that a change while the session moves is neither lost nor undone.
void RemoteSession::SayPauses() {
  if (!picture_) return;  // moving: the next one hears it (Use)
  const bool sound = audio_paused_ || output_muted_;
  if (sound != picture_->sound_paused &&
      SendTo(picture_->viewer, kAudioControlMessageType, EncodeAudioControl({sound})) == RDA_OK) {
    picture_->sound_paused = sound;
  }
  if (picture_paused_ != picture_->picture_paused &&
      SendTo(picture_->viewer, kPictureControlMessageType, EncodePictureControl({picture_paused_})) == RDA_OK) {
    picture_->picture_paused = picture_paused_;
  }
  if (const MicrophoneOffer offer = OfferLocked();
      offer != picture_->microphone_offered &&
      SendTo(picture_->viewer, kMicrophoneOfferMessageType, EncodeMicrophoneOffer(offer)) == RDA_OK) {
    picture_->microphone_offered = offer;
  }
}

MicrophoneOffer RemoteSession::OfferLocked() const {
  if (!options_.microphone || !microphone_offer_.on) return {};
  return {true, microphone_offer_.problem.empty() ? microphone_fault_ : microphone_offer_.problem};
}

void RemoteSession::SetMicrophone(const MicrophoneOffer& offer) {
  std::lock_guard lock(mu_);
  microphone_offer_ = offer;
  SayPauses();
  FollowMicrophone();
}

std::optional<MicrophoneState> RemoteSession::microphone_state() const {
  std::lock_guard lock(mu_);
  return picture_ ? picture_->microphone : std::nullopt;
}

std::string RemoteSession::microphone_problem() const {
  std::lock_guard lock(mu_);
  return OfferLocked().problem;
}

void RemoteSession::SetVoiceBitrate() {
  if (picture_) rda_viewer_set_voice_bitrate(picture_->viewer, text_mode_ ? 24'000 : 32'000);
}

void RemoteSession::FollowMicrophone() {
  if (!picture_ || !options_.microphone) return;
  Picture& p = *picture_;
  const bool wanted = microphone_offer_.on && microphone_offer_.problem.empty() && p.microphone == MicrophoneState::kRecording;
  if (wanted == p.listening) return;
  p.listening = wanted;
  rda_viewer_stats st{};
  st.struct_size = sizeof(st);
  if (rda_viewer_get_stats(p.viewer, &st) != RDA_OK) st = rda_viewer_stats{};
  if (wanted) {
    p.listening_since = std::chrono::steady_clock::now();
    p.voice_packets = st.voice_packets;
    p.refused = false;
    options_.microphone->Listen(&p, [&p](const float* mono, size_t frames, uint64_t t) {
      p.refused = rda_viewer_submit_voice(p.viewer, mono, frames, t) != RDA_OK;
    });
    return;
  }
  const rda_microphone_status m = options_.microphone->status();  // while it is still open
  options_.microphone->Leave(&p);
  rda_viewer_end_voice(p.viewer);
  // How it went, for the server's log: nobody looks at the one here.
  ClientReport r;
  ClientReport::Microphone& how = r.microphone.emplace();
  how.seconds = static_cast<double>(MsSince(p.listening_since)) / 1000.0;
  how.packets = st.voice_packets - p.voice_packets;
  how.problem = p.refused ? "not_taken" : OfferLocked().problem;
  how.start_ms = m.state ? m.start_ms : -1;
  how.cancel_ms = m.cancels_echo ? m.cancel_start_ms : -1;
  how.first_db = m.first_level_db;
  how.after_db = m.level_db;
  SendTo(p.viewer, kClientReportMessageType, EncodeClientReport(r));
}

// Whether it gives anything, about once a second while it is open.
void RemoteSession::CheckMicrophone() {
  const rda_microphone_status m = options_.microphone->status();
  std::lock_guard lock(mu_);
  if (!picture_ || !picture_->listening || m.state == 0) return;
  const char* fault = m.state == RDA_MICROPHONE_NO_DEVICE ? "no_device"
                      : m.state == RDA_MICROPHONE_FAILED  ? "failed"
                      : picture_->refused                 ? "not_taken"
                                                          : "";
  if (microphone_fault_ == fault) return;
  microphone_fault_ = fault;
  SayPauses();
}

void RemoteSession::SetAudioPaused(bool paused) {
  std::lock_guard lock(mu_);
  audio_paused_ = paused;
  SayPauses();
}

bool RemoteSession::audio_paused() const {
  std::lock_guard lock(mu_);
  return audio_paused_ || output_muted_;
}

void RemoteSession::SetPicturePaused(bool paused) {
  std::lock_guard lock(mu_);
  picture_paused_ = paused;
  SayPauses();
}

void RemoteSession::SetExtraPicturePaused(size_t i, bool paused) {
  std::lock_guard lock(mu_);
  if (!picture_ || i >= picture_->extras.size() || !picture_->extras[i]) return;
  SendTo(picture_->extras[i], kPictureControlMessageType, EncodePictureControl({paused}));
}

void RemoteSession::CheckOutputMuted() {
  // Not under mu_: Core Audio may take its time, and every key would wait.
  int muted = -1;
  if (options_.output_muted) {
    muted = options_.output_muted();
  } else if (picture_ && picture_->player) {
    muted = rda_audio_player_output_muted(picture_->player);
  }
  const bool now = muted == 1;  // not known: as audible
  {
    std::lock_guard lock(mu_);
    if (output_muted_ == now) return;
    output_muted_ = now;
    SayPauses();
  }
  if (options_.log) {
    options_.log(now ? "sound: paused, this Mac's output is muted" : "sound: this Mac's output is audible again");
  }
}

bool RemoteSession::audio_playing() const {
  std::lock_guard lock(mu_);
  return picture_ && picture_->player;
}

bool RemoteSession::FollowMove(const SessionReady& ready) {
  TakeDown();  // (gone already if the server said that it was moving, as it does)
  std::string error;
  std::unique_ptr<Picture> picture = Connect(ready, &error);
  if (!picture) {
    if (options_.log && !stop_) options_.log("moved session: " + error);
    return false;
  }
  Picture* const next = picture.get();
  Use(std::move(picture), ready);
  if (options_.log) options_.log("session moved: new picture connection");
  if (options_.on_moved) options_.on_moved(ready);
  Told(next);
  return true;
}

void RemoteSession::KeepAlive() {
  using Clock = std::chrono::steady_clock;
  // Pings often enough that a server which vanished without a word (power
  // off, network gone) is noticed in seconds: the user sees "interrupted"
  // after kStallAfter and the session ends after kSilenceLimit.
  constexpr auto kPingEvery = std::chrono::seconds(2);
  constexpr auto kSilenceLimit = std::chrono::seconds(12);
  // But not while it moves: the server starts the session over there then,
  // and says nothing until that is done, as when connecting.
  const Clock::duration start_limit = std::chrono::milliseconds(options_.control.session_timeout_ms);
  bool stalled = false;
  // The server gives a move 60 seconds (ServerSession::kMoveTimeout).
  constexpr auto kMoveLimit = std::chrono::seconds(75);
  MessageChannel& ch = control_->channel();
  auto last_sent = Clock::now(), last_heard = Clock::now();
  int64_t next_ping = 1;
  bool moving = false;
  Clock::time_point moving_since{};
  // The picture can drop a moment before the reason arrives on the control
  // connection (bye, session_moving): wait a little before calling it lost.
  constexpr auto kMediaGrace = std::chrono::milliseconds(1500);
  std::optional<Clock::time_point> media_down_since;
  std::string ended;
  auto next_mute_check = Clock::now();
  while (ended.empty()) {
    auto r = ch.Receive(250);
    if (stop_) return;  // Close() woke this: it is not the connection that ended
    const auto now = Clock::now();
    // Nobody hears it while this Mac's output is muted: pause the sound.
    if (now >= next_mute_check) {
      next_mute_check = now + std::chrono::seconds(1);
      if (session().audio && !moving) CheckOutputMuted();
      if (options_.microphone) CheckMicrophone();
    }
    switch (r.status) {
      case MessageChannel::Received::kMessage:
        last_heard = now;
        if (stalled) {
          stalled = false;
          if (options_.on_stalled) options_.on_stalled(false);
        }
        if (auto* ping = std::get_if<Ping>(&*r.message)) {
          ch.Send(Pong{ping->id});
          last_sent = now;
        } else if (auto* bye = std::get_if<Bye>(&*r.message)) {
          ended = bye->reason.empty() ? "server_closed" : bye->reason;
        } else if (auto* err = std::get_if<Error>(&*r.message)) {
          ended = err->code.empty() ? "server_closed" : err->code;
        } else if (auto* mv = std::get_if<SessionMoving>(&*r.message)) {
          if (options_.log) options_.log("session moving: " + mv->reason);
          if (options_.on_moving) options_.on_moving(mv->reason);
          moving = true;
          moving_since = now;
          // The agent it leaves is ending it: what belongs to that goes now,
          // so that a copy made here from now on is for the next one.
          TakeDown();
        } else if (auto* ready = std::get_if<SessionReady>(&*r.message)) {
          const bool followed = FollowMove(*ready);
          // That took seconds during which nothing was read here: the
          // server's messages are waiting, it has not gone silent.
          last_heard = Clock::now();
          if (followed) {
            moving = false;
            media_down_since.reset();
          } else {
            ended = "media_lost";
          }
        }
        break;
      case MessageChannel::Received::kTimeout:
        break;
      case MessageChannel::Received::kClosed:
      case MessageChannel::Received::kProtocolError:
        ended = "connection_lost";
        break;
    }
    if (!ended.empty() || stop_) break;
    const Clock::duration silent = now - last_heard;
    if (last_heard > now) {
      // Just back from following a move: judge the silence on the next round.
    } else if (silent >= (moving ? std::max<Clock::duration>(start_limit, kSilenceLimit) : kSilenceLimit)) {
      ended = "connection_lost";
    } else if (!moving && !stalled && silent >= kStallAfter) {
      stalled = true;
      if (options_.on_stalled) options_.on_stalled(true);
    } else if (moving && now - moving_since >= kMoveLimit) {
      ended = "media_lost";
    } else if (!moving && rda_viewer_get_state(viewer()) == RDA_STATE_DISCONNECTED) {
      if (!media_down_since) media_down_since = now;
      if (now - *media_down_since >= kMediaGrace) ended = "media_lost";
    } else if (now - last_sent >= kPingEvery) {
      ch.Send(Ping{next_ping++});
      last_sent = now;
    }
  }
  if (stop_) return;
  // For the bye, if it still gets through (Close): the server keeps the
  // desktop for a client that lost it.
  if (ended == "connection_lost" || ended == "media_lost") lost_ = ended;
  if (options_.on_ended) options_.on_ended(ended);
}

bool RemoteSession::ConnectExtra(size_t i, rda_viewer_config config, std::string* error) {
  SessionReady main;
  {
    std::lock_guard lock(mu_);
    if (i >= session_.extra_displays.size()) {
      *error = "no such extra display";
      return false;
    }
    main = session_;
  }
  const ExtraDisplay& x = main.extra_displays[i];
  const SessionSecrets own = ExtraDisplaySecrets({main.key, main.auth_token}, i);
  SessionReady ready = main;
  ready.port = x.port;
  ready.key = own.key;
  ready.auth_token = own.auth_token;
  ready.desktop = x.desktop;
  rda_viewer* v = nullptr;
  if (CreateSessionViewer(MediaHostAddress(), ready, config, &v, error) != RDA_OK) return false;
  if (WaitConnected(v) != RDA_STATE_CONNECTED) {
    rda_viewer_destroy(v);
    *error = "the extra display's picture did not connect";
    return false;
  }
  rda_viewer* old = v;
  {
    std::lock_guard lock(mu_);
    // Not if the session has moved on (or ended) since: this display is not one of its any more.
    if (picture_ && session_.key == main.key) {
      if (picture_->extras.size() <= i) picture_->extras.resize(i + 1, nullptr);
      old = std::exchange(picture_->extras[i], v);
    }
    retired_bytes_ += ReceivedBy(old);
  }
  if (old) rda_viewer_destroy(old);
  if (old == v) {
    *error = "the session moved or ended meanwhile";
    return false;
  }
  if (options_.log) options_.log("extra display " + std::to_string(i + 2) + " connected");
  return true;
}

rda_status RemoteSession::SendExtraInput(size_t i, const rda_input_event& ev) {
  std::lock_guard lock(mu_);
  return picture_ && i < picture_->extras.size() && picture_->extras[i]
             ? rda_viewer_send_input(picture_->extras[i], &ev)
             : RDA_ERR_CLOSED;
}

void RemoteSession::Close(bool coming_back) {
  stop_ = true;
  if (control_) control_->StopReceiving();  // where thread_ is but for moments
  if (thread_.joinable()) thread_.join();
  if (coming_back && lost_.empty()) lost_ = "connection_lost";  // (a server of any version from 7.4 on knows that one)
  TakeDown();
  if (control_) {
    control_->Close(lost_.empty() ? "user_closed" : lost_);  // (thread_, which sets it, has ended)
    control_.reset();
  }
}

RemoteSession::~RemoteSession() { Close(); }

}  // namespace rdm
