// The client's session against a server without a screen (fake_pictures.h):
// what the application is told and when, what goes along when the session
// moves to another agent, how long it waits for one, and how it ends.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "fake_clipboard.h"
#include "fake_pictures.h"
#include "rdmachine/audio_control.h"
#include "rdmachine/client_report.h"
#include "rdmachine/control_server.h"
#include "rdmachine/picture_mode.h"
#include "rdmachine/session/remote_session.h"
#include "rdmachine/session/shared_microphone.h"

using namespace rdm;
using namespace rdm::testing;
using namespace std::chrono_literals;

namespace {

constexpr uint32_t kSaid = RDA_MSG_USER_FIRST + 0x15;  // any message that is the application's

template <class F>
bool WaitFor(F f, std::chrono::milliseconds limit = 10s) {
  const auto end = std::chrono::steady_clock::now() + limit;
  while (!f()) {
    if (std::chrono::steady_clock::now() > end) return false;
    std::this_thread::sleep_for(5ms);
  }
  return true;
}

using Lines = std::vector<std::string>;

class RemoteSessionTest : public ::testing::Test {
 protected:
  void SetUp() override {
    std::string error;
    static const TlsIdentity id = *GenerateTlsIdentity("test", &error);
    ControlServerOptions co;
    co.bind_address = "127.0.0.1";
    co.port = 0;
    control_ = std::make_unique<ControlServer>(server_, id, co);
    ASSERT_TRUE(control_->Start(&error)) << error;
  }

  RemoteSession::Options Options() {
    RemoteSession::Options o;
    o.control.host = "127.0.0.1";
    o.control.port = control_->port();
    o.control.client_name = "test";
    o.control.auth.username = "alice";
    o.control.auth.password = "secret";
    o.control.trust_server = [](const std::string&) { return true; };
    rda_viewer_config_default(&o.viewer);
    o.viewer.user = this;
    o.viewer.on_message = [](void* u, uint32_t type, const uint8_t* payload, size_t n) {
      if (type == kSaid) {
        static_cast<RemoteSessionTest*>(u)->Tell(std::string(reinterpret_cast<const char*>(payload), n));
      }
    };
    o.on_moving = [this](const std::string&) { Tell("moving"); };
    o.on_moved = [this](const SessionReady&) { Tell("moved"); };
    o.on_stalled = [this](bool stalled) { Tell(stalled ? "stalled" : "heard again"); };
    o.on_ended = [this](const std::string& why) { Tell("ended: " + why); };
    return o;
  }
  std::unique_ptr<RemoteSession> Start(RemoteSession::Options o) {
    ConnectResult r;
    auto s = RemoteSession::Start(std::move(o), &r);
    EXPECT_TRUE(s) << r.error << ": " << r.detail;
    return s;
  }

  // What the application was told, in order.
  void Tell(const std::string& line) {
    std::lock_guard l(told_mu_);
    told_.push_back(line);
  }
  Lines Told() {
    std::lock_guard l(told_mu_);
    return told_;
  }
  bool WasTold(const std::string& line) {
    std::lock_guard l(told_mu_);
    return std::find(told_.begin(), told_.end(), line) != told_.end();
  }
  // The session goes on in the next place, all the way.
  void Move() {
    const auto before = Told().size();
    server_.Move("user_logged_in");
    ASSERT_TRUE(WaitFor([&] {
      const Lines t = Told();
      return std::find(t.begin() + static_cast<std::ptrdiff_t>(before), t.end(), "moved") != t.end();
    }));
  }

  std::mutex told_mu_;
  Lines told_;
  PictureServer server_;
  std::unique_ptr<ControlServer> control_;
};

ClipboardContent Picture(const std::string& png, const std::string& text) {
  ClipboardContent c;
  c.formats.push_back({std::string(kMimePng), png});
  c.formats.push_back({std::string(kMimeText), text});
  return c;
}

std::optional<std::string> Paste(FakeClipboard& at, std::string_view mime) {
  auto p = at.promise();
  return p ? p->FetchFormat(std::string(mime), nullptr, 5000) : std::nullopt;
}

}  // namespace

// ---- what the application is told ------------------------------------------

TEST_F(RemoteSessionTest, MessagesWaitUntilTheApplicationHasTheSession) {
  // The server's first words come while Start() still waits for the picture:
  // the window that is to have the session cannot do anything with them yet.
  server_.place(0).says = {{kSaid, "a"}, {kSaid, "b"}, {kSaid, "c"}};
  auto s = Start(Options());
  ASSERT_TRUE(s);
  std::this_thread::sleep_for(300ms);
  EXPECT_EQ(Told(), Lines{});
  s->DeliverMessages();
  EXPECT_EQ(Told(), (Lines{"a", "b", "c"}));
  ASSERT_TRUE(server_.place(0).Say(kSaid, "d"));
  EXPECT_TRUE(WaitFor([&] { return Told() == Lines{"a", "b", "c", "d"}; }));
}

TEST_F(RemoteSessionTest, TheApplicationHearsOfAMoveBeforeTheNewServersMessages) {
  server_.place(1).says = {{kSaid, "a"}, {kSaid, "b"}, {kSaid, "c"}};
  auto s = Start(Options());
  ASSERT_TRUE(s);
  s->DeliverMessages();
  Move();
  EXPECT_TRUE(WaitFor([&] { return Told().size() == 5; }));
  EXPECT_EQ(Told(), (Lines{"moving", "moved", "a", "b", "c"}));
  ASSERT_TRUE(server_.place(1).Say(kSaid, "d"));
  EXPECT_TRUE(WaitFor([&] { return Told().back() == "d"; }));
}

TEST_F(RemoteSessionTest, AMoveBeforeTheApplicationHasTheSession) {
  // What the first server said is of no use any more; the second one's words
  // wait like the first one's would have.
  server_.place(0).says = {{kSaid, "old"}};
  server_.place(1).says = {{kSaid, "a"}, {kSaid, "b"}};
  auto s = Start(Options());
  ASSERT_TRUE(s);
  Move();
  std::this_thread::sleep_for(300ms);
  EXPECT_EQ(Told(), (Lines{"moving", "moved"}));
  s->DeliverMessages();
  EXPECT_EQ(Told(), (Lines{"moving", "moved", "a", "b"}));
}

// ---- what goes along when it moves -----------------------------------------

TEST_F(RemoteSessionTest, TheClipboardWorksOnAfterAMove) {
  server_.place(0).clipboard = std::make_shared<FakeClipboard>();
  server_.place(1).clipboard = std::make_shared<FakeClipboard>();
  auto here = std::make_shared<FakeClipboard>();
  auto o = Options();
  o.clipboard = here;
  auto s = Start(std::move(o));
  ASSERT_TRUE(s);
  s->DeliverMessages();
  server_.place(0).clipboard->CopyContent(Picture("png before", "text before"));
  ASSERT_TRUE(WaitFor([&] { return here->promise() != nullptr; }));
  EXPECT_EQ(Paste(*here, kMimePng), "png before");
  Move();

  // From the new agent, all of it, and only once it is pasted here.
  auto old = here->promise();
  server_.place(1).clipboard->CopyContent(Picture("png after", "text after"));
  ASSERT_TRUE(WaitFor([&] { return here->promise() != old || here->text(); }));
  EXPECT_FALSE(here->text()) << "the text came unasked: the server takes this client for one before 2.2";
  EXPECT_EQ(Paste(*here, kMimePng), "png after");
  EXPECT_EQ(Paste(*here, kMimeText), "text after");
  // And to it.
  here->CopyContent(Picture("png from here", "text from here"));
  ASSERT_TRUE(WaitFor([&] { return server_.place(1).clipboard->promise() != nullptr; }));
  EXPECT_EQ(Paste(*server_.place(1).clipboard, kMimePng), "png from here");
}

TEST_F(RemoteSessionTest, WhatWasCopiedAtTheLoginWindowIsThereOnTheDesktop) {
  // The login window shares no clipboard: nobody has heard of the copy yet.
  server_.place(1).clipboard = std::make_shared<FakeClipboard>();
  auto here = std::make_shared<FakeClipboard>();
  auto o = Options();
  o.clipboard = here;
  auto s = Start(std::move(o));
  ASSERT_TRUE(s);
  s->DeliverMessages();
  here->Copy("copied at the login window");
  std::this_thread::sleep_for(2500ms);  // long seen, and given up on this server's clipboard
  Move();
  ASSERT_TRUE(WaitFor([&] { return server_.place(1).clipboard->promise() != nullptr; }));
  EXPECT_EQ(Paste(*server_.place(1).clipboard, kMimeText), "copied at the login window");
}

TEST_F(RemoteSessionTest, WhatWasCopiedBeforeTheSessionStaysHereWhenItMoves) {
  server_.place(1).clipboard = std::make_shared<FakeClipboard>();
  auto here = std::make_shared<FakeClipboard>();
  here->Copy("from before the session");
  auto o = Options();
  o.clipboard = here;
  auto s = Start(std::move(o));
  ASSERT_TRUE(s);
  s->DeliverMessages();
  Move();
  std::this_thread::sleep_for(800ms);
  EXPECT_FALSE(server_.place(1).clipboard->promise());
}

TEST_F(RemoteSessionTest, WhatIsCopiedHereWhileItMovesIsNotLost) {
  server_.place(0).clipboard = std::make_shared<FakeClipboard>();
  server_.place(1).clipboard = std::make_shared<FakeClipboard>();
  server_.place(1).start_takes = 1500ms;
  auto here = std::make_shared<FakeClipboard>();
  auto o = Options();
  o.clipboard = here;
  auto s = Start(std::move(o));
  ASSERT_TRUE(s);
  s->DeliverMessages();
  server_.Move("user_logged_in");
  ASSERT_TRUE(WaitFor([&] { return server_.starts() == 2; }));
  here->Copy("copied while it moved");
  ASSERT_TRUE(WaitFor([&] { return WasTold("moved"); }));
  ASSERT_TRUE(WaitFor([&] { return server_.place(1).clipboard->promise() != nullptr; }));
  EXPECT_EQ(Paste(*server_.place(1).clipboard, kMimeText), "copied while it moved");
}

TEST_F(RemoteSessionTest, WhatTheLastAgentCopiedIsNotOfferedToTheNextOne) {
  server_.place(0).clipboard = std::make_shared<FakeClipboard>();
  server_.place(1).clipboard = std::make_shared<FakeClipboard>();
  auto here = std::make_shared<FakeClipboard>();
  auto o = Options();
  o.clipboard = here;
  auto s = Start(std::move(o));
  ASSERT_TRUE(s);
  s->DeliverMessages();
  here->Copy("copied here first");
  ASSERT_TRUE(WaitFor([&] { return server_.place(0).clipboard->promise() != nullptr; }));
  server_.place(0).clipboard->Copy("then over there");
  ASSERT_TRUE(WaitFor([&] { return here->promise() != nullptr; }));
  Move();
  std::this_thread::sleep_for(600ms);
  EXPECT_FALSE(server_.place(1).clipboard->promise());
  EXPECT_FALSE(server_.place(1).clipboard->text());
}

TEST_F(RemoteSessionTest, TheNextAgentIsToldWhatIsPaused) {
  auto s = Start(Options());
  ASSERT_TRUE(s);
  s->DeliverMessages();
  s->SetPicturePaused(true);
  s->SetAudioPaused(true);
  const std::string picture = EncodePictureControl({true}), sound = EncodeAudioControl({true});
  ASSERT_TRUE(WaitFor([&] {
    return server_.place(0).LastHeard(kPictureControlMessageType) == picture &&
           server_.place(0).LastHeard(kAudioControlMessageType) == sound;
  }));
  Move();
  EXPECT_TRUE(WaitFor([&] {
    return server_.place(1).LastHeard(kPictureControlMessageType) == picture &&
           server_.place(1).LastHeard(kAudioControlMessageType) == sound;
  }));
  s->SetPicturePaused(false);
  s->SetAudioPaused(false);
  EXPECT_TRUE(WaitFor([&] {
    return server_.place(1).LastHeard(kPictureControlMessageType) == EncodePictureControl({false}) &&
           server_.place(1).LastHeard(kAudioControlMessageType) == EncodeAudioControl({false});
  }));
  // Nothing is paused: nothing is said.
  Move();
  std::this_thread::sleep_for(300ms);
  EXPECT_TRUE(server_.place(2).Heard().empty());
}

TEST_F(RemoteSessionTest, ExtraDisplaysStayBehindWhenItMoves) {
  server_.place(0).extra_display = server_.place(1).extra_display = true;
  server_.place(1).start_takes = 1s;
  auto s = Start(Options());
  ASSERT_TRUE(s);
  s->DeliverMessages();
  rda_viewer_config c;
  rda_viewer_config_default(&c);
  std::string error;
  rda_input_event ev;
  rda_input_event_default(&ev);
  ev.kind = RDA_INPUT_KEY_DOWN;
  ev.code = 4;
  EXPECT_EQ(s->SendExtraInput(0, ev), RDA_ERR_CLOSED);
  EXPECT_FALSE(s->ConnectExtra(1, c, &error));  // there is only one
  ASSERT_TRUE(s->ConnectExtra(0, c, &error)) << error;
  EXPECT_EQ(s->SendExtraInput(0, ev), RDA_OK);
  EXPECT_TRUE(WaitFor([&] { return server_.place(0).extra_inputs == 1; }));

  server_.Move("user_logged_in");
  ASSERT_TRUE(WaitFor([&] { return s->viewer() == nullptr; }));
  EXPECT_EQ(s->SendExtraInput(0, ev), RDA_ERR_CLOSED);
  // A window that connects it only now, to the display it knows: that is not
  // one of the session's any more, though it answers.
  EXPECT_FALSE(s->ConnectExtra(0, c, &error));
  ASSERT_TRUE(WaitFor([&] { return WasTold("moved"); }));
  EXPECT_EQ(s->SendExtraInput(0, ev), RDA_ERR_CLOSED);
  ASSERT_TRUE(s->ConnectExtra(0, c, &error)) << error;
  EXPECT_EQ(s->SendExtraInput(0, ev), RDA_OK);
  EXPECT_TRUE(WaitFor([&] { return server_.place(1).extra_inputs == 1; }));
  EXPECT_EQ(server_.place(0).extra_inputs, 1);
}

TEST_F(RemoteSessionTest, TheTrafficOfAllItsPicturesCounts) {
  server_.place(0).says = {{kSaid, std::string(100'000, 'a')}};
  auto s = Start(Options());
  ASSERT_TRUE(s);
  s->DeliverMessages();
  ASSERT_TRUE(WaitFor([&] { return !Told().empty(); }));
  const uint64_t first = s->BytesReceived();
  Move();
  EXPECT_GE(s->BytesReceived(), first);
  const uint64_t both = s->BytesReceived();
  s->Close();
  EXPECT_GE(s->BytesReceived(), both);
}

// ---- how long it waits ------------------------------------------------------

TEST_F(RemoteSessionTest, AMoveMayTakeAsLongAsConnecting) {
  // The server builds a desktop for the new place and says nothing meanwhile:
  // no lost connection after 12 s, nor one to worry about after 4.
  server_.place(1).start_takes = 13s;
  auto s = Start(Options());
  ASSERT_TRUE(s);
  s->DeliverMessages();
  server_.Move("user_logged_in");
  ASSERT_TRUE(WaitFor([&] { return Told().size() >= 2; }, 25s));
  EXPECT_EQ(Told(), (Lines{"moving", "moved"}));
}

// ---- how it ends -------------------------------------------------------------

TEST_F(RemoteSessionTest, ASessionWhosePictureDoesNotComeUpIsLostNotFinished) {
  // The client is about to try again: the server keeps the desktop for it.
  server_.place(0).silent = true;
  auto o = Options();
  o.control.timeout_ms = 1500;
  ConnectResult r;
  EXPECT_FALSE(RemoteSession::Start(std::move(o), &r));
  EXPECT_EQ(r.error, "media_failed");
  ASSERT_TRUE(WaitFor([&] { return server_.LastEnd().has_value(); }));
  EXPECT_EQ(server_.LastEnd(), SessionEnd::kCutOff);
}

TEST_F(RemoteSessionTest, ClosedToComeBackInAMomentTheDesktopStays) {
  // The client starts again as the version that was just installed: its user
  // is to find the windows over there where they were.
  auto s = Start(Options());
  ASSERT_TRUE(s);
  s->DeliverMessages();
  s->Close(/*coming_back=*/true);
  ASSERT_TRUE(WaitFor([&] { return server_.LastEnd().has_value(); }));
  EXPECT_EQ(server_.LastEnd(), SessionEnd::kCutOff);
  EXPECT_EQ(Told(), Lines{});  // it is the application's own doing
}

TEST_F(RemoteSessionTest, ClosingItIsNotALostConnectionAndDoesNotWait) {
  // Close() wakes the thread that listens to the server. What that thread
  // hears then is its own doing, not the end of the connection.
  std::chrono::steady_clock::duration took{};
  constexpr int kTimes = 3;
  for (int i = 0; i < kTimes; ++i) {
    auto s = Start(Options());
    ASSERT_TRUE(s);
    s->DeliverMessages();
    std::this_thread::sleep_for(20ms);
    const auto t0 = std::chrono::steady_clock::now();
    s->Close();
    took += std::chrono::steady_clock::now() - t0;
    ASSERT_TRUE(WaitFor([&] { return server_.LastEnd().has_value(); }));
    EXPECT_EQ(server_.LastEnd(), SessionEnd::kFinished);
  }
  EXPECT_EQ(Told(), Lines{});
  RecordProperty("close_ms", static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(took).count() / kTimes));
  // It used to be up to 250 ms each, for a thread asleep in its 250 ms wait.
  EXPECT_LT(took / kTimes, 150ms);
}

TEST_F(RemoteSessionTest, KeysDoNotWaitForTheMuteCheck) {
  // Core Audio may take its time to say whether this Mac's output is muted.
  server_.place(0).audio = true;
  auto o = Options();
  o.audio = true;
  o.audio_null_device = true;  // no device is opened
  std::atomic<bool> slow{false}, asking{false};
  o.output_muted = [&] {
    if (slow) {
      asking = true;
      std::this_thread::sleep_for(800ms);
      asking = false;
    }
    return 0;
  };
  auto s = Start(std::move(o));
  ASSERT_TRUE(s);
  s->DeliverMessages();
  slow = true;
  ASSERT_TRUE(WaitFor([&] { return asking.load(); }));
  rda_input_event ev;
  rda_input_event_default(&ev);
  ev.kind = RDA_INPUT_KEY_DOWN;
  ev.code = 4;
  const auto t0 = std::chrono::steady_clock::now();
  s->SendInput(ev);
  EXPECT_LT(std::chrono::steady_clock::now() - t0, 300ms);
  EXPECT_TRUE(asking);
  slow = false;
}

// ---- the microphone ------------------------------------------------------------
// (docs/microphone.md, 6; a computed signal: no test opens the real one)

namespace {

constexpr auto kOffer = kMicrophoneOfferMessageType;
constexpr auto kState = kMicrophoneStateMessageType;
std::string Is(MicrophoneState s) { return EncodeMicrophoneState(s); }

}  // namespace

TEST_F(RemoteSessionTest, TheMicrophoneIsOpenOnlyWhileAnApplicationOverThereRecords) {
  auto& at = server_.place(0);
  at.says = {{kState, Is(MicrophoneState::kAvailable)}};
  auto o = Options();
  auto mic = o.microphone = std::make_shared<SharedMicrophone>(nullptr, true);
  o.microphone_offer = {true, ""};
  auto s = Start(std::move(o));
  ASSERT_TRUE(s);
  ASSERT_TRUE(WaitFor([&] { return at.LastHeard(kOffer) == R"({"on":true})"; }));
  ASSERT_TRUE(at.Say(kState, Is(MicrophoneState::kReady)));
  ASSERT_TRUE(WaitFor([&] { return s->microphone_state() == MicrophoneState::kReady; }));
  std::this_thread::sleep_for(200ms);
  EXPECT_EQ(mic->status().state, 0);  // closed: nobody records
  EXPECT_EQ(at.VoicePackets(), 0u);

  for (int i = 0; i < 2; ++i) {
    const uint64_t before = at.VoicePackets();
    ASSERT_TRUE(at.Say(kState, Is(MicrophoneState::kRecording)));
    EXPECT_TRUE(WaitFor([&] { return at.VoicePackets() >= before + 10; }, 2s));
    EXPECT_EQ(mic->status().state, RDA_MICROPHONE_RUNNING);
    ASSERT_TRUE(at.Say(kState, Is(MicrophoneState::kReady)));
    EXPECT_TRUE(WaitFor([&] { return mic->status().state == 0; }, 1s));
    std::this_thread::sleep_for(60ms);
    const uint64_t after = at.VoicePackets();
    std::this_thread::sleep_for(150ms);
    EXPECT_EQ(at.VoicePackets(), after);
  }
  // How it went is in the server's log, in numbers.
  ASSERT_TRUE(WaitFor([&] { return at.LastHeard(kClientReportMessageType).has_value(); }));
  const auto r = DecodeClientReport(*at.LastHeard(kClientReportMessageType));
  ASSERT_TRUE(r && r->microphone);
  EXPECT_GE(r->microphone->packets, 10u);
  EXPECT_GE(r->microphone->start_ms, 0);
  EXPECT_NEAR(r->microphone->first_db, -23, 1);  // the test signal, 0.1 at its peak
  EXPECT_TRUE(Told().empty());  // it is the session's own business
}

TEST_F(RemoteSessionTest, TheUserDecidesWhetherThereIsAMicrophone) {
  auto& at = server_.place(0);
  at.says = {{kState, Is(MicrophoneState::kAvailable)}};
  auto o = Options();
  auto mic = o.microphone = std::make_shared<SharedMicrophone>(nullptr, true);
  auto s = Start(std::move(o));
  ASSERT_TRUE(s);
  std::this_thread::sleep_for(150ms);
  EXPECT_FALSE(at.LastHeard(kOffer));  // off, and the server hears nothing of it
  ASSERT_TRUE(at.Say(kState, Is(MicrophoneState::kRecording)));  // whatever it says
  std::this_thread::sleep_for(150ms);
  EXPECT_EQ(mic->status().state, 0);

  s->SetMicrophone({true, "no_permission"});  // macOS would give silence
  EXPECT_TRUE(WaitFor([&] { return at.LastHeard(kOffer) == R"({"on":true,"problem":"no_permission"})"; }));
  std::this_thread::sleep_for(150ms);
  EXPECT_EQ(mic->status().state, 0);
  s->SetMicrophone({true, ""});
  EXPECT_TRUE(WaitFor([&] { return at.VoicePackets() > 5; }));
  s->SetMicrophone({false, ""});
  EXPECT_TRUE(WaitFor([&] { return at.LastHeard(kOffer) == R"({"on":false})"; }));
  EXPECT_TRUE(WaitFor([&] { return mic->status().state == 0; }));
}

TEST_F(RemoteSessionTest, TheMicrophoneMovesWithTheSession) {
  server_.place(0).says = {{kState, Is(MicrophoneState::kRecording)}};
  server_.place(1).says = {{kState, Is(MicrophoneState::kAvailable)}};
  auto o = Options();
  auto mic = o.microphone = std::make_shared<SharedMicrophone>(nullptr, true);
  o.microphone_offer = {true, ""};
  auto s = Start(std::move(o));
  ASSERT_TRUE(s);
  s->DeliverMessages();
  ASSERT_TRUE(WaitFor([&] { return server_.place(0).VoicePackets() > 5; }));
  Move();
  EXPECT_TRUE(WaitFor([&] { return mic->status().state == 0; }));
  EXPECT_TRUE(WaitFor([&] { return server_.place(1).LastHeard(kOffer) == R"({"on":true})"; }));
  EXPECT_EQ(s->microphone_state(), MicrophoneState::kAvailable);
  ASSERT_TRUE(server_.place(1).Say(kState, Is(MicrophoneState::kRecording)));
  EXPECT_TRUE(WaitFor([&] { return server_.place(1).VoicePackets() > 5; }));
  s->Close();
  EXPECT_TRUE(WaitFor([&] { return mic->status().state == 0; }));
}

TEST_F(RemoteSessionTest, AnOlderServerIsToldAndNothingComesOfIt) {
  server_.place(0).voice = false;
  auto o = Options();
  auto mic = o.microphone = std::make_shared<SharedMicrophone>(nullptr, true);
  o.microphone_offer = {true, ""};
  auto s = Start(std::move(o));
  ASSERT_TRUE(s);
  std::this_thread::sleep_for(200ms);
  EXPECT_FALSE(s->microphone_state());
  EXPECT_EQ(mic->status().state, 0);
}

TEST_F(RemoteSessionTest, SoundThatIsNotTakenIsSaid) {
  // (as a client before 7.7.0's build 220 with a server that had a picture
  // before it came: it heard its microphone, sent nothing, and nobody knew)
  auto& at = server_.place(0);
  at.voice = false;
  at.says = {{kState, Is(MicrophoneState::kRecording)}};
  auto o = Options();
  auto mic = o.microphone = std::make_shared<SharedMicrophone>(nullptr, true);
  o.microphone_offer = {true, ""};
  auto s = Start(std::move(o));
  ASSERT_TRUE(s);
  EXPECT_TRUE(WaitFor([&] { return at.LastHeard(kOffer) == R"({"on":true,"problem":"not_taken"})"; }));
  EXPECT_EQ(s->microphone_problem(), "not_taken");
  ASSERT_TRUE(at.Say(kState, Is(MicrophoneState::kReady)));
  ASSERT_TRUE(WaitFor([&] { return at.LastHeard(kClientReportMessageType).has_value(); }));
  EXPECT_EQ(DecodeClientReport(*at.LastHeard(kClientReportMessageType))->microphone->problem, "not_taken");
}

TEST(SharedMicrophone, OneForAllAndClosedAfterTheLast) {
  std::vector<std::string> log;
  std::mutex mu;
  std::atomic<int> a{0}, b{0};
  auto count = [](std::atomic<int>& n) { return [&n](const float*, size_t frames, uint64_t) { n += static_cast<int>(frames); }; };
  {
    SharedMicrophone m([&](const std::string& l) { std::lock_guard g(mu); log.push_back(l); }, true);
    EXPECT_EQ(m.status().state, 0);
    m.Listen(&a, count(a));
    m.Listen(&b, count(b));
    EXPECT_TRUE(WaitFor([&] { return a > 4800 && b > 4800; }));
    m.Leave(&a);
    const int last = a;
    std::this_thread::sleep_for(100ms);
    EXPECT_EQ(a, last);  // not once more after Leave()
    EXPECT_EQ(m.status().state, RDA_MICROPHONE_RUNNING);
    m.SetCancelEcho(false);  // opened anew, and heard on
    const int then = b;
    EXPECT_TRUE(WaitFor([&] { return b > then + 9600; }));
    m.Leave(&b);
    EXPECT_TRUE(WaitFor([&] { return m.status().state == 0; }));
    for (int i = 0; i < 30; ++i) {  // on and off at any pace
      m.Listen(&a, count(a));
      std::this_thread::sleep_for(std::chrono::milliseconds(i % 7));
      m.Leave(&a);
    }
    m.Listen(&a, count(a));  // and it goes with whoever listens
  }
  std::lock_guard g(mu);
  EXPECT_EQ(log.front(), "microphone: open, an application over there records");
  EXPECT_NE(log[1].find("first sound after"), std::string::npos) << log[1];
}
