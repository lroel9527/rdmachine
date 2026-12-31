// The daemon and agents that are nothing but a connection to its socket:
// they answer what they are asked, slowly, or never (session/daemon.h). The
// limits are shorter than the real ones.
#include <gtest/gtest.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "rdmachine/agent_link.h"
#include "rdmachine/control_client.h"
#include "rdmachine/control_server.h"
#include "rdmachine/session/daemon.h"

using namespace rdm;
using namespace std::chrono_literals;
using Steady = std::chrono::steady_clock;

namespace {

template <class F>
bool WaitFor(F f, std::chrono::milliseconds limit = 10s) {
  const auto end = Steady::now() + limit;
  while (!f()) {
    if (Steady::now() > end) return false;
    std::this_thread::sleep_for(5ms);
  }
  return true;
}

// What a request of each type does to an agent.
struct Ways {
  std::map<std::string, std::chrono::milliseconds> takes;  // not named: no time at all
  std::set<std::string> hangs_in;                          // it never gets done with one of these
};

class FakeAgent {
 public:
  FakeAgent(const std::string& socket, const std::string& kind, uint16_t port, Ways ways)
      : port_(port), ways_(std::move(ways)) {
    std::string error;
    const int fd = UnixConnect(socket, &error);
    EXPECT_GE(fd, 0) << error;
    channel_ = std::make_unique<AgentChannel>(fd);
    // Its word about its process counts for nothing.
    channel_->Send({{"type", "hello"}, {"kind", kind}, {"version", kAgentLinkVersion}, {"pid", 1}});
    thread_ = std::thread([this] { Run(); });
  }
  ~FakeAgent() {
    stop_ = true;
    channel_->Shutdown();
    thread_.join();
  }
  // The requests it has come to, in order.
  std::vector<std::string> Asked() {
    std::lock_guard l(mu_);
    return asked_;
  }
  void SetWays(Ways w) {
    std::lock_guard l(mu_);
    ways_ = std::move(w);
  }

 private:
  void Run() {
    while (!stop_) {
      auto r = channel_->Receive(20);
      if (r.status == AgentChannel::Received::kTimeout) continue;
      if (r.status != AgentChannel::Received::kMessage) return;
      const std::string type = r.message.value("type", "");
      if (type == "welcome") continue;
      std::chrono::milliseconds takes{0};
      bool hangs;
      {
        std::lock_guard l(mu_);
        asked_.push_back(type);
        hangs = ways_.hangs_in.count(type) > 0;
        if (auto it = ways_.takes.find(type); it != ways_.takes.end()) takes = it->second;
      }
      const auto done = Steady::now() + takes;
      while (!stop_ && (hangs || Steady::now() < done)) std::this_thread::sleep_for(5ms);
      if (stop_) return;
      nlohmann::json reply = {{"reply_to", r.message["id"]}};
      if (type == "start_session") {
        SessionGrant g;
        g.port = port_;
        reply["type"] = "session_started";
        reply["grant"] = ToAgentJson(g);
      } else {
        reply["type"] = type == "end_session" ? "session_ended" : "desktop_released";
      }
      channel_->Send(reply);
    }
  }

  const uint16_t port_;
  std::mutex mu_;
  Ways ways_;
  std::vector<std::string> asked_;
  std::unique_ptr<AgentChannel> channel_;
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

class DaemonTest : public ::testing::Test {
 protected:
  void SetUp() override {
    options_.server_name = "test";
    options_.socket_path = "/tmp/rdm-daemon-test-" + std::to_string(getpid()) + ".sock";
    options_.console = [this] {
      std::lock_guard l(mu_);
      return console_;
    };
    options_.check_password = [](const std::string&, const std::string&, std::string*) { return true; };
    options_.trust_agent = [](int, std::string* why) {
      why->clear();
      return true;
    };
    options_.check_agent_uid = false;
    options_.log = [this](const std::string& line) {
      std::lock_guard l(mu_);
      log_.push_back(line);
    };
    options_.end_agent = [this](int64_t pid) {
      std::function<void()> launchd;
      {
        std::lock_guard l(mu_);
        ended_.push_back(pid);
        ended_at_ = Steady::now();
        launchd = launchd_;
      }
      if (launchd) launchd();
    };
    options_.reply_timeout_ms = 1500;
    options_.end_timeout_ms = 300;
    options_.hang_grace_ms = 700;
  }
  void TearDown() override {
    std::vector<std::thread> starting;
    {
      std::lock_guard l(mu_);
      launchd_ = nullptr;
      starting.swap(starting_);
    }
    if (server_) server_->Stop();
    for (std::thread& t : starting) t.join();
    if (daemon_) daemon_->Stop();
    agents_.clear();
  }
  void StartDaemon() {
    daemon_ = std::make_unique<Daemon>(options_);
    std::string error;
    ASSERT_TRUE(daemon_->Start(&error)) << error;
  }
  void StartServer() {
    std::string error;
    static const TlsIdentity id = *GenerateTlsIdentity("test", &error);
    ControlServerOptions co;
    co.bind_address = "127.0.0.1";
    co.port = 0;
    server_ = std::make_unique<ControlServer>(*daemon_, id, co);
    ASSERT_TRUE(server_->Start(&error)) << error;
  }
  FakeAgent& AddAgent(uint16_t port, Ways ways = {}, const std::string& kind = "aqua") {
    const int before = daemon_->agent_count();
    std::unique_ptr<FakeAgent> agent = std::make_unique<FakeAgent>(options_.socket_path, kind, port, std::move(ways));
    FakeAgent& a = *agent;
    {
      std::lock_guard l(mu_);
      agents_.push_back(std::move(agent));
    }
    EXPECT_TRUE(WaitFor([&] { return daemon_->agent_count() > before; }));
    return a;
  }
  // What launchd does: a while after an agent was ended there is another.
  void RestartWith(uint16_t port, std::chrono::milliseconds after = 300ms) {
    std::lock_guard l(mu_);
    launchd_ = [this, port, after] {
      std::lock_guard l(mu_);
      starting_.emplace_back([this, port, after] {
        std::this_thread::sleep_for(after);
        AddAgent(port);
      });
    };
  }
  void SetConsole(uint32_t uid, const std::string& user) {
    std::lock_guard l(mu_);
    console_ = {uid, user};
  }
  std::optional<SessionGrant> StartSession(std::string* error) {
    SessionOrigin from;
    from.username = from.account = "alice";
    error->clear();
    return daemon_->StartSession({}, {}, from, error);
  }
  ConnectResult Connect() {
    ClientOptions o;
    o.host = "127.0.0.1";
    o.port = server_->port();
    o.auth.username = "alice";
    o.auth.password = "secret";
    o.trust_server = [](const std::string&) { return true; };
    return ConnectAndStartSession(o);
  }
  std::vector<int64_t> Ended() {
    std::lock_guard l(mu_);
    return ended_;
  }
  bool Logged(const std::string& part) {
    std::lock_guard l(mu_);
    return std::any_of(log_.begin(), log_.end(), [&](const auto& l) { return l.find(part) != std::string::npos; });
  }
  FakeAgent& agent(size_t i) {
    // (One that launchd starts may have a session before it is noted here.)
    EXPECT_TRUE(WaitFor([&] {
      std::lock_guard l(mu_);
      return agents_.size() > i;
    }));
    std::lock_guard l(mu_);
    return *agents_.at(i);
  }

  DaemonOptions options_;
  std::mutex mu_;
  ConsoleOwner console_{getuid(), "alice"};
  std::vector<std::string> log_;
  std::vector<int64_t> ended_;
  Steady::time_point ended_at_{};
  std::function<void()> launchd_;
  std::vector<std::thread> starting_;
  std::vector<std::unique_ptr<FakeAgent>> agents_;
  std::unique_ptr<Daemon> daemon_;
  std::unique_ptr<ControlServer> server_;
};

}  // namespace

TEST_F(DaemonTest, AnAgentThatHangsInTheEndOfASessionIsEnded) {
  StartDaemon();
  AddAgent(1, {{}, {"end_session"}});
  std::string error;
  ASSERT_TRUE(StartSession(&error)) << error;
  const auto t0 = Steady::now();
  daemon_->EndSession(SessionEnd::kFinished);
  EXPECT_LT(Steady::now() - t0, 800ms);  // nobody is held up until it is ended
  EXPECT_TRUE(Ended().empty());
  ASSERT_TRUE(WaitFor([&] { return !Ended().empty(); }));
  // The process at the other end of the socket: this one. (It says it is 1.)
  EXPECT_EQ(Ended(), std::vector<int64_t>{getpid()});
  EXPECT_GE(ended_at_ - t0, 1000ms);  // its limit and the grace
  EXPECT_TRUE(Logged("hangs: no answer to end_session"));
  EXPECT_TRUE(WaitFor([&] { return daemon_->agent_count() == 0; }));
}

TEST_F(DaemonTest, AClientThatComesMeanwhileGetsItsSessionFromTheNextAgent) {
  options_.reply_timeout_ms = 8000;
  StartDaemon();
  RestartWith(2);
  AddAgent(1, {{}, {"end_session"}});
  std::string error;
  ASSERT_TRUE(StartSession(&error)) << error;
  daemon_->EndSession(SessionEnd::kFinished);
  // It comes while the first agent is still taken for a slow one.
  ASSERT_TRUE(Ended().empty());
  const auto grant = StartSession(&error);
  ASSERT_TRUE(grant) << error;
  EXPECT_EQ(grant->port, 2);
  EXPECT_EQ(Ended().size(), 1u);
  EXPECT_LT(Steady::now() - ended_at_, 2s);  // as soon as it was there
  EXPECT_EQ(agent(1).Asked(), std::vector<std::string>{"start_session"});
  // And that one ends its sessions.
  daemon_->EndSession(SessionEnd::kFinished);
  EXPECT_EQ(agent(1).Asked(), (std::vector<std::string>{"start_session", "end_session"}));
  EXPECT_EQ(Ended().size(), 1u);
}

TEST_F(DaemonTest, OneThatComesWhileTheNextAgentIsBeingStartedWaitsForIt) {
  options_.reply_timeout_ms = 5000;
  StartDaemon();
  RestartWith(2, 1000ms);
  AddAgent(1, {{}, {"end_session"}});
  std::string error;
  ASSERT_TRUE(StartSession(&error)) << error;
  daemon_->EndSession(SessionEnd::kFinished);
  ASSERT_TRUE(WaitFor([&] { return daemon_->agent_count() == 0; }));
  const auto grant = StartSession(&error);
  ASSERT_TRUE(grant) << error;
  EXPECT_EQ(grant->port, 2);
}

TEST_F(DaemonTest, AnAgentThatHangsInAStartIsEndedToo) {
  options_.reply_timeout_ms = 2500;
  StartDaemon();
  RestartWith(2);
  AddAgent(1, {{}, {"start_session"}});
  std::string error;
  EXPECT_FALSE(StartSession(&error));  // as long as a start may take
  EXPECT_EQ(error, "unavailable");
  EXPECT_TRUE(Ended().empty());
  const auto grant = StartSession(&error);  // the client's next try
  ASSERT_TRUE(grant) << error;
  EXPECT_EQ(grant->port, 2);
  EXPECT_TRUE(Logged("no answer to start_session"));
}

TEST_F(DaemonTest, AnAgentThatHangsWithADesktopItKeptIsEnded) {
  StartDaemon();
  AddAgent(1, {{}, {"release_desktop"}}, "loginwindow");
  AddAgent(2);
  SetConsole(0, "");
  std::string error;
  ASSERT_TRUE(StartSession(&error)) << error;
  daemon_->EndSession(SessionEnd::kCutOff);
  SetConsole(getuid(), "alice");
  // The session starts at the other agent without it, after a while.
  const auto grant = StartSession(&error);
  ASSERT_TRUE(grant) << error;
  EXPECT_EQ(grant->port, 2);
  EXPECT_TRUE(Ended().empty());
  ASSERT_TRUE(WaitFor([&] { return !Ended().empty(); }));
  EXPECT_TRUE(Logged("agent loginwindow hangs: no answer to release_desktop"));
  EXPECT_TRUE(WaitFor([&] { return daemon_->agent_count() == 1; }));
  EXPECT_TRUE(daemon_->has_active_agent());
}

TEST_F(DaemonTest, ASlowAgentIsLeftAlone) {
  // Longer than the end of a session is waited for, but not that much longer;
  // and the next start has to wait for that.
  StartDaemon();
  AddAgent(1, {{{"start_session", 700ms}, {"end_session", 750ms}}, {}});
  std::string error;
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(StartSession(&error)) << error;
    daemon_->EndSession(SessionEnd::kFinished);
  }
  std::this_thread::sleep_for(1500ms);
  EXPECT_TRUE(Ended().empty());
  EXPECT_EQ(daemon_->agent_count(), 1);
}

TEST_F(DaemonTest, WhatItHasStillToDoDoesNotCountAgainstIt) {
  // It is not done with the start when the client is told that it takes too
  // long, and only then comes to the end of it that was asked for meanwhile:
  // that has its own time, from then on.
  StartDaemon();
  FakeAgent& a = AddAgent(1, {{{"start_session", 2000ms}, {"end_session", 800ms}}, {}});
  std::string error;
  EXPECT_FALSE(StartSession(&error));
  EXPECT_EQ(error, "unavailable");
  ASSERT_TRUE(WaitFor([&] { return a.Asked().size() == 2; }));
  std::this_thread::sleep_for(1500ms);
  EXPECT_TRUE(Ended().empty());
  a.SetWays({});
  EXPECT_TRUE(StartSession(&error)) << error;
  EXPECT_EQ(a.Asked(), (std::vector<std::string>{"start_session", "end_session", "start_session"}));
}

TEST_F(DaemonTest, OnlyAnAgentThatIsExpectedBackIsWaitedFor) {
  options_.reply_timeout_ms = 3000;
  StartDaemon();
  std::string error;
  auto t0 = Steady::now();
  EXPECT_FALSE(StartSession(&error));
  EXPECT_EQ(error, "unavailable");
  EXPECT_LT(Steady::now() - t0, 500ms);  // nobody there: said at once
  // It hung and does not come back: as long as a start may take.
  AddAgent(1, {{}, {"end_session"}});
  ASSERT_TRUE(StartSession(&error)) << error;
  daemon_->EndSession(SessionEnd::kFinished);
  ASSERT_TRUE(WaitFor([&] { return !Ended().empty(); }));
  t0 = Steady::now();
  EXPECT_FALSE(StartSession(&error));
  EXPECT_EQ(error, "unavailable");
  EXPECT_GE(Steady::now() - t0, 2500ms);
}

TEST_F(DaemonTest, TheProcessAtTheOtherEndIsKilled) {
  options_.end_agent = nullptr;  // as it is outside of a test
  StartDaemon();
  // A process of its own that says hello and never reads what it is asked.
  // (Between fork and its end only calls that are safe in a copy of a
  // process with threads.)
  const auto hello = *EncodeFrame(
      nlohmann::json{{"type", "hello"}, {"kind", "aqua"}, {"version", kAgentLinkVersion}, {"pid", 1}}.dump());
  sockaddr_un to{};
  to.sun_family = AF_UNIX;
  std::memcpy(to.sun_path, options_.socket_path.c_str(), options_.socket_path.size() + 1);
  const pid_t child = fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (connect(fd, reinterpret_cast<const sockaddr*>(&to), sizeof to) != 0) _exit(1);
    if (write(fd, hello.data(), hello.size()) < 0) _exit(1);
    for (;;) pause();
  }
  EXPECT_TRUE(WaitFor([&] { return daemon_->agent_count() == 1; }));
  options_.reply_timeout_ms = 1500;
  std::string error;
  EXPECT_FALSE(StartSession(&error));
  int status = 0;
  pid_t done = 0;
  EXPECT_TRUE(WaitFor([&] { return (done = waitpid(child, &status, WNOHANG)) != 0; }));
  if (done != child) {
    kill(child, SIGKILL);
    waitpid(child, &status, 0);
    FAIL() << "it was not ended";
  }
  EXPECT_TRUE(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL) << status;
  EXPECT_TRUE(WaitFor([&] { return daemon_->agent_count() == 0; }));
}

// ---- with clients ------------------------------------------------------------

TEST_F(DaemonTest, AClientThatTakesOverASessionWhoseEndHangsGetsOne) {
  // As it was on 2026-12-31, with the real limit for the end: the client is
  // back while its old connection still has the session.
  options_.reply_timeout_ms = 30000;
  options_.end_timeout_ms = 5000;
  options_.hang_grace_ms = 500;
  StartDaemon();
  StartServer();
  RestartWith(2);
  AddAgent(1, {{}, {"end_session"}});
  ConnectResult first = Connect();
  ASSERT_EQ(first.error, "") << first.detail;
  ConnectResult again = Connect();
  ASSERT_EQ(again.error, "") << again.detail;
  EXPECT_EQ(again.session.port, 2);
  EXPECT_EQ(Ended().size(), 1u);
}

TEST_F(DaemonTest, OfTwoClientsThatWaitTheNewerOneGetsTheSession) {
  options_.reply_timeout_ms = 8000;
  StartDaemon();
  StartServer();
  RestartWith(2);
  AddAgent(1, {{}, {"end_session"}});
  std::string error;
  ASSERT_TRUE(StartSession(&error)) << error;
  daemon_->EndSession(SessionEnd::kFinished);  // hangs: both clients find it so
  ConnectResult older, newer;
  std::thread first([&] { older = Connect(); });
  std::this_thread::sleep_for(200ms);
  newer = Connect();
  first.join();
  EXPECT_EQ(older.error, "unavailable") << older.detail;
  ASSERT_EQ(newer.error, "") << newer.detail;
  EXPECT_EQ(newer.session.port, 2);
  EXPECT_EQ(agent(1).Asked(), std::vector<std::string>{"start_session"});
}
