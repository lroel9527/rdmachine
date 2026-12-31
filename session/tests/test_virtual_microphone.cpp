// The microphone applications see (session/virtual_microphone.h), with a
// driver that is not there: when it comes and goes, and what the client is
// told.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "fake_microphone.h"

using namespace std::chrono_literals;
using rdm::MicrophoneState;
using rdm_test::FakeDriver;

namespace {

template <class F>
bool Until(F done, std::chrono::milliseconds at_most = 3s) {
  for (const auto end = std::chrono::steady_clock::now() + at_most; !done();) {
    if (std::chrono::steady_clock::now() > end) return false;
    std::this_thread::sleep_for(1ms);
  }
  return true;
}

// Everything ten times as fast.
constexpr rdm::VirtualMicrophoneTiming kQuick{100ms, 500ms, 100ms, 200ms, 20ms};

struct Rig {
  FakeDriver driver;
  std::mutex mu;
  std::vector<std::string> log;
  std::vector<MicrophoneState> told;
  bool connected = true;
  float voice = 0.5f;
  int old = 0;  // reads that still give what came before
  bool speaking = false;
  rdm::VirtualMicrophone mic{driver.Factory(), [this](const std::string& l) { std::lock_guard g(mu); log.push_back(l); }, kQuick};

  void Begin(std::optional<MicrophoneState> refused = {}) {
    {
      std::lock_guard g(mu);
      told.clear();
    }
    rdm::VirtualMicrophone::Session s;
    s.refused = refused;
    s.read = [this](float* p, size_t n) -> size_t {
      std::lock_guard g(mu);
      std::fill_n(p, n, old > 0 ? 0.9f : voice);
      return (old > 0 && old--) || speaking ? n : 0;
    };
    s.tell = [this](MicrophoneState st) {
      std::lock_guard g(mu);
      if (connected) told.push_back(st);
      return connected;
    };
    mic.Begin(std::move(s));
  }
  std::vector<MicrophoneState> Told() {
    std::lock_guard g(mu);
    return told;
  }
  bool Says(MicrophoneState s) {
    return Until([&] { const auto t = Told(); return !t.empty() && t.back() == s; });
  }
  bool Logged(const std::string& part) {
    return Until([&] {
      std::lock_guard g(mu);
      return std::any_of(log.begin(), log.end(), [&](const std::string& l) { return l.find(part) != std::string::npos; });
    });
  }
};

}  // namespace

TEST(VirtualMicrophone, ThereWhileOfferedAndOpenOnlyWhileSomebodyRecords) {
  Rig r;
  EXPECT_FALSE(r.mic.status().state);
  r.Begin();
  EXPECT_TRUE(r.Says(MicrophoneState::kAvailable));
  EXPECT_FALSE(r.driver.started);  // nothing before the client offers it
  r.mic.Offer({true, ""});
  EXPECT_TRUE(r.Says(MicrophoneState::kReady));
  EXPECT_TRUE(r.driver.started);
  EXPECT_FALSE(r.driver.sound);
  EXPECT_EQ(r.driver.Hear(4), std::vector<float>(4, 0.0f));  // it is fed with silence

  r.driver.Record(true);
  EXPECT_TRUE(r.Says(MicrophoneState::kRecording));
  EXPECT_TRUE(r.Logged("in use by Meeting"));
  EXPECT_EQ(r.mic.status().recorders, "Meeting");
  EXPECT_TRUE(Until([&] { return r.driver.sound.load(); }));
  EXPECT_EQ(r.driver.Hear(4), std::vector<float>(4, 0.5f));
  {
    std::lock_guard g(r.mu);
    r.speaking = true;
  }
  r.driver.Hear(4);
  EXPECT_TRUE(r.Logged("the client is heard, "));

  r.driver.Record(false);
  EXPECT_TRUE(r.Says(MicrophoneState::kReady));
  EXPECT_TRUE(Until([&] { return !r.driver.sound; }));
  EXPECT_TRUE(r.driver.started);  // still there to be recorded from
  r.mic.Offer({false, ""});
  EXPECT_TRUE(r.Says(MicrophoneState::kAvailable));
  EXPECT_TRUE(Until([&] { return !r.driver.started; }));
  using S = MicrophoneState;
  EXPECT_EQ(r.Told(), (std::vector<S>{S::kAvailable, S::kReady, S::kRecording, S::kReady, S::kAvailable}));  // each once
  r.mic.End(0ms);
  EXPECT_FALSE(r.mic.status().state);
}

TEST(VirtualMicrophone, StoppingAndStartingAgainAtOnceIsOneRecording) {
  Rig r;
  r.Begin();
  r.mic.Offer({true, ""});
  ASSERT_TRUE(r.Says(MicrophoneState::kReady));
  r.driver.Record(true);
  ASSERT_TRUE(r.Says(MicrophoneState::kRecording));
  const size_t said = r.Told().size();
  for (int i = 0; i < 4; ++i) {
    r.driver.Record(false);
    std::this_thread::sleep_for(30ms);
    r.driver.Record(true);
    std::this_thread::sleep_for(30ms);
  }
  EXPECT_EQ(r.Told().size(), said);
}

TEST(VirtualMicrophone, WhatCameAfterTheLastRecordingIsNotHeardInTheNext) {
  Rig r;
  r.Begin();
  r.mic.Offer({true, ""});
  ASSERT_TRUE(r.Says(MicrophoneState::kReady));
  {
    std::lock_guard g(r.mu);
    r.old = 20;
  }
  r.driver.Record(true);
  ASSERT_TRUE(r.Says(MicrophoneState::kRecording));
  ASSERT_TRUE(Until([&] { return r.driver.sound.load(); }));
  EXPECT_EQ(r.driver.Hear(2), std::vector<float>(2, 0.5f));
}

TEST(VirtualMicrophone, ACutOffClientFindsItAgain) {
  Rig r;
  r.Begin();
  r.mic.Offer({true, ""});
  ASSERT_TRUE(r.Says(MicrophoneState::kReady));
  r.driver.Record(true);
  ASSERT_TRUE(r.Says(MicrophoneState::kRecording));
  r.mic.End(2s);
  EXPECT_TRUE(Until([&] { return !r.driver.sound; }));
  std::this_thread::sleep_for(300ms);
  EXPECT_TRUE(r.driver.started);  // the meeting still has its microphone: silent
  EXPECT_EQ(r.driver.Hear(3), std::vector<float>(3, 0.0f));
  r.Begin();
  r.mic.Offer({true, ""});
  EXPECT_TRUE(r.Says(MicrophoneState::kRecording));
  EXPECT_EQ(r.driver.start_count, 1);  // never gone
  // A client that is back and does not offer it: gone after a while.
  r.mic.End(2s);
  r.Begin();
  EXPECT_TRUE(Until([&] { return !r.driver.started; }, 1s));
  EXPECT_TRUE(r.Says(MicrophoneState::kAvailable));
}

TEST(VirtualMicrophone, GoesWithTheSession) {
  Rig r;
  auto there = [&] {
    r.Begin();
    r.mic.Offer({true, ""});
    return r.Says(MicrophoneState::kReady);
  };
  ASSERT_TRUE(there());
  r.mic.End(0ms);
  EXPECT_TRUE(Until([&] { return !r.driver.started; }, 300ms));
  ASSERT_TRUE(there());
  r.mic.End(200ms);  // nobody came back
  EXPECT_TRUE(r.driver.started);
  EXPECT_TRUE(Until([&] { return !r.driver.started; }, 1s));
  ASSERT_TRUE(there());
  r.mic.End(10s);
  r.mic.Release();  // someone here wants it back
  EXPECT_TRUE(Until([&] { return !r.driver.started; }, 300ms));
}

TEST(VirtualMicrophone, NothingOfASessionRunsAfterItsEnd) {
  Rig r;
  for (int i = 0; i < 50; ++i) {
    auto alive = std::make_shared<std::atomic<bool>>(true);
    std::atomic<int> late{0};
    rdm::VirtualMicrophone::Session s;
    s.read = [alive, &late](float* p, size_t n) -> size_t { late += !*alive; std::fill_n(p, n, 0.0f); return 0; };
    s.tell = [alive, &late](MicrophoneState) { std::this_thread::sleep_for(200us); late += !*alive; return true; };
    r.mic.Begin(std::move(s));
    r.mic.Offer({true, ""});
    r.driver.Record(i % 2 == 0);
    std::thread device([&] { for (int k = 0; k < 20; ++k) r.driver.Hear(16); });
    std::this_thread::sleep_for(std::chrono::microseconds(i * 100));
    r.mic.End(i % 3 ? 1s : 0ms);
    *alive = false;
    device.join();
    r.driver.Changed();
    EXPECT_EQ(late, 0);
  }
}

TEST(VirtualMicrophone, SaysWhyThereIsNone) {
  Rig r;
  for (auto refused : {MicrophoneState::kOff, MicrophoneState::kLoginWindow}) {
    r.Begin(refused);
    EXPECT_TRUE(r.Says(refused));
    r.mic.Offer({true, ""});
    std::this_thread::sleep_for(50ms);
    EXPECT_FALSE(r.driver.started);
    EXPECT_EQ(r.Told().size(), 1u);
    r.mic.End(0ms);
  }
  r.driver.installed = false;
  r.Begin();
  EXPECT_TRUE(r.Says(MicrophoneState::kNoDriver));
  r.mic.Offer({true, ""});
  EXPECT_TRUE(r.Logged("driver is not installed"));
  r.driver.installed = true;  // installed while the session runs
  r.driver.Changed();
  EXPECT_TRUE(r.Says(MicrophoneState::kReady));

  // Without a driver to ask (the login window).
  std::vector<MicrophoneState> told;
  std::mutex mu;
  rdm::VirtualMicrophone none({}, nullptr, kQuick);
  rdm::VirtualMicrophone::Session s;
  s.tell = [&](MicrophoneState st) { std::lock_guard g(mu); told.push_back(st); return true; };
  none.Begin(std::move(s));
  EXPECT_TRUE(Until([&] { std::lock_guard g(mu); return told == std::vector<MicrophoneState>{MicrophoneState::kNoDriver}; }));
}

TEST(VirtualMicrophone, TellsAClientOnceItIsConnected) {
  Rig r;
  r.connected = false;
  r.Begin();
  std::this_thread::sleep_for(100ms);
  EXPECT_TRUE(r.Told().empty());
  {
    std::lock_guard g(r.mu);
    r.connected = true;
  }
  EXPECT_TRUE(r.Says(MicrophoneState::kAvailable));
  std::this_thread::sleep_for(150ms);
  EXPECT_EQ(r.Told().size(), 1u);
}

TEST(VirtualMicrophone, StartsAgainWhenMacOSLetsGoOfIt) {
  Rig r;
  r.driver.starts = false;
  r.Begin();
  r.mic.Offer({true, ""});
  EXPECT_TRUE(r.Logged("does not start: a test"));
  EXPECT_TRUE(r.Says(MicrophoneState::kNoDriver));
  r.driver.starts = true;
  EXPECT_TRUE(r.Says(MicrophoneState::kReady));
  const int before = r.driver.start_count;
  r.driver.lost = true;  // the sound service restarted
  r.driver.Changed();
  EXPECT_TRUE(Until([&] { return r.driver.start_count == before + 1 && r.driver.started; }));
  std::lock_guard g(r.mu);
  EXPECT_EQ(std::count_if(r.log.begin(), r.log.end(), [](const std::string& l) { return l.find("a test") != std::string::npos; }), 1);
}
