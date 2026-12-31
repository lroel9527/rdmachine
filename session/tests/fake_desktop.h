#pragma once
// Desktops for the end-to-end tests that rearrange no display, and a client
// that loses its connection.
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "rdmachine/channel.h"
#include "rdmachine/session/virtual_desktop.h"
#include "rdmachine/tls.h"

namespace rdm::testing {

// A desktop that only records what was asked of it: the real display stays
// as it is, so the picture keeps its size (the real one: test_virtual_desktop_mac.mm).
struct FakeDesktops {
  std::mutex mu;
  bool fail = false;
  int built = 0, removed = 0;
  std::vector<DesktopSpec> sizes;  // built at, then each Resize()

  int Built() { std::lock_guard l(mu); return built; }
  int Removed() { std::lock_guard l(mu); return removed; }
  std::vector<DesktopSpec> Sizes() { std::lock_guard l(mu); return sizes; }
};

class FakeDesktop : public VirtualDesktop {
 public:
  FakeDesktop(std::shared_ptr<FakeDesktops> all, const DesktopSpec& d) : all_(std::move(all)), spec_(d) {}
  ~FakeDesktop() override {
    std::lock_guard l(all_->mu);
    ++all_->removed;
  }
  DesktopSpec spec() const override { return spec_; }
  bool Resize(const DesktopSpec& d, std::string*) override {
    std::lock_guard l(all_->mu);
    all_->sizes.push_back(d);
    spec_ = d;
    return true;
  }

 private:
  std::shared_ptr<FakeDesktops> all_;
  DesktopSpec spec_;
};

inline VirtualDesktopFactory BuildsInto(std::shared_ptr<FakeDesktops> all) {
  return [all = std::move(all)](const DesktopSpec& d, std::string* error) -> std::unique_ptr<VirtualDesktop> {
    std::lock_guard l(all->mu);
    if (all->fail) {
      *error = "no virtual display today";
      return nullptr;
    }
    ++all->built;
    all->sizes.push_back(d);
    return std::make_unique<FakeDesktop>(all, d);
  };
}

// alice logs in on the control connection, starts a session on a desktop of
// that size, and is gone without a bye. False with *error if it did not start.
inline bool StartAndVanish(uint16_t port, const DesktopSpec& desktop, std::string* error) {
  auto conn = TlsConnect("127.0.0.1", port, 5000, error);
  if (!conn) return false;
  MessageChannel ch(*conn);
  Auth a;
  a.username = "alice";
  a.password = "secret";
  SessionRequest want;
  want.desktop = desktop;
  ch.Send(ClientHello{});
  ch.Send(a);
  ch.Send(want);
  for (;;) {
    auto m = ch.Receive(15000);
    if (m.status != MessageChannel::Received::kMessage) {
      *error = "no session_ready";
      return false;
    }
    if (auto* e = std::get_if<Error>(&*m.message)) {
      *error = e->code + ": " + e->message;
      return false;
    }
    if (std::holds_alternative<SessionReady>(*m.message)) break;
  }
  conn->Shutdown();
  return true;
}

}  // namespace rdm::testing
