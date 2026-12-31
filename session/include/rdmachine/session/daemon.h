#pragma once
// The rdmachine daemon (docs/decisions.md, "守护进程和 agent"): runs as root
// from startup, owns the control port and the server identity, logs users in,
// and hands each session to the agent of the graphical session that owns the
// console (the login window when no one is logged in, else that user's). When
// the console changes hands (someone logs in at the login window, logs out,
// switches users), the session moves to the new owner's agent on the same
// control connection, or ends if the new owner is someone else.
//
// It also looks after its agents. An agent works through what it is asked on
// one thread, so one that hangs in the end of a session answers nothing ever
// again, and nobody could connect any more. One that is that far behind with
// an answer is ended; launchd starts it again.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "rdmachine/agent_link.h"
#include "rdmachine/server_session.h"

namespace rdm {

// Who owns the console: uid 0 is the login window (no one logged in).
struct ConsoleOwner {
  uint32_t uid = 0;
  std::string user;
  bool login_window() const { return uid == 0; }
};
// The owner of /dev/console.
ConsoleOwner CurrentConsoleOwner();

// Whether the process on the other end of an agent socket runs code signed
// like this one (macOS; elsewhere: true). An unsigned daemon (a development
// build) accepts any agent and says so in *why.
bool PeerSignedLikeUs(int fd, std::string* why);

struct DaemonOptions {
  std::string server_name;
  std::string socket_path = DefaultAgentSocketPath();
  std::string pam_service;  // empty = DefaultPamService()
  std::function<void(const std::string&)> log;
  // For tests: who owns the console, password checks, which agents to trust.
  std::function<ConsoleOwner()> console;
  std::function<bool(const std::string& user, const std::string& password, std::string* error)> check_password;
  std::function<bool(int fd, std::string* why)> trust_agent;
  // A login window agent must run as root and a user's agent as that user.
  // Tests run every agent as themselves.
  bool check_agent_uid = true;
  // What agents may ask of the control server (set by whoever runs it):
  std::function<void()> close_connections;                  // the menu's Disconnect
  // The console user's agent sent its settings (the port).
  std::function<void(uint16_t port)> settings_changed;
  std::function<std::string()> fingerprint;                 // for the agents' menus
  std::function<uint16_t()> port;
  // An agent starting a session takes a while: building a desktop, and when
  // that fails, putting the displays back (virtual_desktop_mac.mm)
  // before sharing them as they are. The client waits a little longer
  // (control_client.h).
  int reply_timeout_ms = 30000;
  // Ending one takes a few seconds: its desktop goes, and the displays are
  // put back.
  int end_timeout_ms = 5000;
  // An agent that has still not answered this long after nobody waits for
  // the answer any more is not slow, it hangs: it is ended. (The end of a
  // session was seen to take 2 to 4 seconds. A client that comes back in the
  // meantime waits 35, and gets its session from the next agent by then.)
  int hang_grace_ms = 15000;
  // Ends the process at the other end of an agent's socket. Empty: SIGKILL.
  std::function<void(int64_t pid)> end_agent;
};

class Daemon : public ServerDelegate {
 public:
  explicit Daemon(DaemonOptions options);
  ~Daemon() override;  // Stop()

  // Listens for agents. False with *error if the socket cannot be made.
  bool Start(std::string* error);
  void Stop();

  std::string ServerName() override;
  bool CheckPassword(const std::string& username, const std::string& password, std::string* error) override;
  std::optional<SessionGrant> StartSession(const SessionRequest& request, const SessionSecrets& secrets,
                                           const SessionOrigin& origin, std::string* error) override;
  void EndSession(SessionEnd how) override;
  SessionCheck CheckSession(const SessionOrigin& origin) override;

  // For status and tests.
  int agent_count();
  bool has_active_agent();

 private:
  // Something an agent was asked. Its reply is guarded by mu_.
  struct Asked {
    int64_t id = 0;
    std::string what;   // the request's type
    int limit_ms = 0;   // how long the answer is waited for
    std::optional<nlohmann::json> reply;
  };
  struct Agent {
    int64_t id = 0;
    std::string kind;  // "aqua" or "loginwindow"
    uint32_t uid = 0;
    std::string user;
    std::unique_ptr<AgentChannel> channel;
    std::thread reader;
    std::atomic<bool> gone{false};
    std::atomic<bool> leaving{false};  // said it is quitting (not a crash)
    std::chrono::steady_clock::time_point gone_at{};  // guarded by mu_
    // What it was asked and has not answered yet, in order; it is at the
    // first of these, since busy_since_ms (AwakeMs). Guarded by mu_, as is:
    std::deque<std::shared_ptr<Asked>> asked;
    int64_t busy_since_ms = 0;
    bool hung = false;  // it was ended for that
  };
  void AcceptLoop();
  void ReadLoop(std::shared_ptr<Agent> agent);
  void Handle(const std::shared_ptr<Agent>& agent, const nlohmann::json& m);
  // The agent of the console's owner (newest first); null if none.
  std::shared_ptr<Agent> ActiveAgentLocked(const ConsoleOwner& console);
  // The same for a session that starts now: when that agent has just been
  // ended because it hung, waits until launchd has started it again.
  std::shared_ptr<Agent> AgentForStart(std::chrono::steady_clock::time_point until);
  ConsoleOwner Console();
  // Sends a request, which should be answered within limit_ms.
  std::shared_ptr<Asked> Ask(const std::shared_ptr<Agent>& agent, nlohmann::json m, int limit_ms);
  std::shared_ptr<Asked> AskToEnd(const std::shared_ptr<Agent>& agent, SessionEnd how);
  // Waits for the answer until `until`. None when the agent goes, or
  // (`start`) when the start of a session is to be given up.
  std::optional<nlohmann::json> Answer(const std::shared_ptr<Agent>& agent, const std::shared_ptr<Asked>& asked,
                                       std::chrono::steady_clock::time_point until, bool start = false);
  // Reader thread, when there is nothing to read: ends the agent if it is
  // that far behind with an answer that it must hang.
  bool EndIfHung(const std::shared_ptr<Agent>& agent);
  void Log(const std::string& line);

  const DaemonOptions options_;
  int listen_fd_ = -1;
  std::atomic<bool> stop_{false};
  std::thread accept_thread_;

  std::mutex mu_;
  std::condition_variable cv_;
  std::map<int64_t, std::shared_ptr<Agent>> agents_;
  int64_t next_agent_id_ = 1;
  int64_t next_request_id_ = 1;
  std::shared_ptr<Agent> session_agent_;       // where the running session is
  std::shared_ptr<Agent> kept_agent_;          // where the last one was, if it was cut off: it may keep its desktop
  std::shared_ptr<Agent> hung_agent_;          // the last one that was ended because it hung, until it is back
  bool starting_ = false;  // a session is being started: one at a time
  bool give_up_ = false;   // ... and a newer client wants one, so this one is not waited for any more
  // The session's server was stopped on purpose (see CheckSession).
  struct Stopped {
    bool active = false;
    bool login_window = false;
    uint32_t uid = 0;
    std::chrono::steady_clock::time_point at{};
  };
  Stopped stopped_;
  // The password of the last login, for the agent to type into the login
  // window or lock screen (first start after the login only; wiped after).
  struct PendingLogin {
    std::string username, password;
    std::chrono::steady_clock::time_point at{};
  };
  PendingLogin pending_login_;
};

}  // namespace rdm
