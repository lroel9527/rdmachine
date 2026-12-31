#pragma once
// A server for RemoteSession's tests that needs no screen: each session it
// starts is an rdaccel host that captures nothing, on a free port of the
// loopback, with a clipboard of its own. What a session does around its
// pictures (moves, messages, pauses, the clipboard, how it ends) can be
// tried with it.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <rdaccel/rdaccel.h>

#include "fake_clipboard.h"
#include "rdmachine/clipboard_sync.h"
#include "rdmachine/server_session.h"

namespace rdm::testing {

// A UDP socket on a free port of the loopback (the caller's to close).
inline int LoopbackUdp(uint16_t* port) {
  const int fd = socket(AF_INET, SOCK_DGRAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t len = sizeof a;
  if (fd < 0 || bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 ||
      getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len) != 0) {
    if (fd >= 0) close(fd);
    return -1;
  }
  *port = ntohs(a.sin_port);
  return fd;
}

class PictureServer : public ServerDelegate {
 public:
  using Message = std::pair<uint32_t, std::string>;

  // One session's place on the server, as an agent of its own: the first is
  // where the session starts, the next ones where it moves to.
  struct Place {
    // Set by the test before the session comes:
    std::shared_ptr<FakeClipboard> clipboard;  // null: shares none (a login window)
    std::vector<Message> says;                 // at once, when the viewer is let in
    std::chrono::milliseconds start_takes{0};  // building a desktop, say
    bool audio = false;                        // session_ready.audio (nothing is ever sent)
    bool voice = true;                         // takes the client's microphone, as a server from 7.7.0 on
    bool silent = false;                       // its picture port answers nobody
    bool extra_display = false;                // it has one, which stays there when the session has left

    std::atomic<int> extra_inputs{0};  // that came for the extra display

    std::vector<Message> Heard() {
      std::lock_guard l(mu);
      return heard;
    }
    // What the client said last with `type`.
    std::optional<std::string> LastHeard(uint32_t type) {
      std::lock_guard l(mu);
      for (auto it = heard.rbegin(); it != heard.rend(); ++it) {
        if (it->first == type) return it->second;
      }
      return std::nullopt;
    }
    // Packets of the client's voice that came (counted as they are read).
    uint64_t VoicePackets() {
      std::lock_guard l(host_mu);
      float mono[480];
      if (host) rda_host_read_voice(host, mono, 480);
      rda_host_stats s{};
      s.struct_size = sizeof(s);
      return host && rda_host_get_stats(host, &s) == RDA_OK ? s.voice_packets : 0;
    }
    bool Say(uint32_t type, const std::string& payload) {
      std::lock_guard l(host_mu);
      return host && rda_host_send_message(host, type, reinterpret_cast<const uint8_t*>(payload.data()),
                                           payload.size()) == RDA_OK;
    }

   private:
    friend class PictureServer;
    std::mutex host_mu;  // host is there while it is held
    rda_host* host = nullptr;
    rda_host* extra = nullptr;
    int silent_fd = -1;
    std::unique_ptr<ClipboardSync> sync;
    std::array<uint8_t, kAuthTokenBytes> token{};
    std::mutex mu;
    std::vector<Message> heard;  // but the clipboard's
  };

  explicit PictureServer(size_t places = 3) {
    for (size_t i = 0; i < places; ++i) places_.push_back(std::make_unique<Place>());
  }
  ~PictureServer() override {
    EndSession(SessionEnd::kFinished);
    for (auto& p : places_) {
      if (p->extra) rda_host_destroy(p->extra);
    }
  }

  Place& place(size_t i) { return *places_.at(i); }
  int starts() const { return starts_; }
  std::optional<SessionEnd> LastEnd() {
    std::lock_guard l(mu_);
    return last_end_;
  }
  // The session goes on in the next place.
  void Move(const std::string& reason) {
    std::lock_guard l(mu_);
    move_ = reason;
  }

  std::string ServerName() override { return "test"; }
  bool CheckPassword(const std::string&, const std::string&, std::string*) override { return true; }
  std::optional<SessionGrant> StartSession(const SessionRequest&, const SessionSecrets& secrets, const SessionOrigin&,
                                           std::string* error) override {
    if (now_ >= 0) {
      *error = "busy";
      return std::nullopt;
    }
    if (static_cast<size_t>(starts_.load()) >= places_.size()) {
      *error = "unavailable";
      return std::nullopt;
    }
    const int i = starts_++;
    Place& p = *places_[static_cast<size_t>(i)];
    std::this_thread::sleep_for(p.start_takes);
    SessionGrant g;
    g.audio = p.audio;
    g.displays.push_back(DisplayInfo{0, "none", 640, 480, 1.0});
    const int fd = LoopbackUdp(&g.port);
    now_ = i;
    if (p.silent) {
      p.silent_fd = fd;
      return g;
    }
    p.token = secrets.auth_token;
    if (p.clipboard) {
      ClipboardSync::Options so;
      so.push_text_to_older_peers = true;  // as the real server
      p.sync = std::make_unique<ClipboardSync>(
          p.clipboard, [&p](uint32_t type, std::string_view s) { return p.Say(type, std::string(s)); }, so);
    }
    rda_host_config c;
    rda_host_config_default(&c);
    c.encryption_key = secrets.key.data();
    c.keep_serving = 0;
    c.voice = p.voice ? 1 : 0;
    c.user = &p;
    c.on_auth = [](void* u, const uint8_t* token, size_t n) {
      return n == kAuthTokenBytes && std::memcmp(token, static_cast<Place*>(u)->token.data(), n) == 0 ? 1 : 0;
    };
    c.on_state = [](void* u, rda_state s, rda_status) {
      if (s != RDA_STATE_CONNECTED) return;
      auto* p = static_cast<Place*>(u);
      for (const Message& m : p->says) p->Say(m.first, m.second);
    };
    c.on_message = [](void* u, uint32_t type, const uint8_t* b, size_t n) {
      auto* p = static_cast<Place*>(u);
      if (ClipboardSync::IsClipboardMessage(type)) {
        if (p->sync) p->sync->OnMessage(type, b, n);
        return;
      }
      std::lock_guard l(p->mu);
      p->heard.emplace_back(type, std::string(reinterpret_cast<const char*>(b), n));
    };
    rda_transport* t = nullptr;
    std::lock_guard l(p.host_mu);
    if (rda_udp_from_fd(fd, 0, &t) != RDA_OK || rda_host_create(t, &c, &p.host) != RDA_OK) {
      *error = "internal";
      return std::nullopt;
    }
    // One picture before the client comes, as a real server on a real network
    // has: what the host says at the start then goes out in that order.
    const std::vector<uint8_t> grey(320 * 200 * 4, 0x80);
    const rda_image img{grey.data(), 320, 200, 320 * 4};
    rda_host_submit_frame(p.host, &img, rda_now_us(), nullptr, 0);
    if (p.sync) p.sync->Start();
    if (p.extra_display) {
      const SessionSecrets own = ExtraDisplaySecrets(secrets, 0);
      ExtraDisplay x;
      rda_host_config ec;
      rda_host_config_default(&ec);
      ec.encryption_key = own.key.data();
      ec.keep_serving = 0;
      ec.user = &p;
      ec.on_input = [](void* u, const rda_input_event*) { ++static_cast<Place*>(u)->extra_inputs; };
      const int efd = LoopbackUdp(&x.port);
      if (rda_udp_from_fd(efd, 0, &t) != RDA_OK || rda_host_create(t, &ec, &p.extra) != RDA_OK) {
        *error = "internal";
        return std::nullopt;
      }
      x.desktop = DesktopSpec{640, 480, 1.0};
      g.extra_displays.push_back(x);
    }
    return g;
  }
  void EndSession(SessionEnd how) override {
    if (now_ < 0) return;
    Place& p = *places_[static_cast<size_t>(now_.load())];
    if (p.sync) p.sync->Stop();
    rda_host* host;
    {
      std::lock_guard l(p.host_mu);
      host = std::exchange(p.host, nullptr);
    }
    if (host) rda_host_destroy(host);
    p.sync.reset();
    if (p.silent_fd >= 0) close(std::exchange(p.silent_fd, -1));
    now_ = -1;
    std::lock_guard l(mu_);
    last_end_ = how;
  }
  SessionCheck CheckSession(const SessionOrigin&) override {
    std::lock_guard l(mu_);
    if (!move_) return {};
    return {SessionCheck::Action::kMove, *std::exchange(move_, std::nullopt)};
  }

 private:
  std::vector<std::unique_ptr<Place>> places_;
  std::atomic<int> starts_{0};
  std::atomic<int> now_{-1};  // the place a session runs in
  std::mutex mu_;
  std::optional<std::string> move_;
  std::optional<SessionEnd> last_end_;
};

}  // namespace rdm::testing
