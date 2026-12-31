// TLS and the control protocol end to end over loopback.
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <thread>
#include <vector>

#include "fake_delegate.h"
#include "far_path.h"
#include "rdmachine/control_client.h"
#include "rdmachine/control_server.h"
#include "rdmachine/tls.h"

using namespace rdm;
using namespace std::chrono_literals;
using rdm::testing::FakeDelegate;
using rdm::testing::FarPath;

namespace {

const TlsIdentity& Identity() {
  static const TlsIdentity id = [] {
    std::string error;
    auto i = GenerateTlsIdentity("test-mac", &error);
    EXPECT_TRUE(i) << error;
    return *i;
  }();
  return id;
}

class ControlTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ControlServerOptions opts;
    opts.bind_address = "127.0.0.1";
    opts.port = 0;
    opts.handshake_timeout_ms = 2000;
    server_ = std::make_unique<ControlServer>(delegate_, Identity(), opts);
    std::string error;
    ASSERT_TRUE(server_->Start(&error)) << error;
    ASSERT_NE(server_->port(), 0);
  }

  ClientOptions Options() {
    ClientOptions o;
    o.host = "127.0.0.1";
    o.port = server_->port();
    o.client_name = "laptop";
    o.auth.username = "alice";
    o.auth.password = "secret";
    o.trust_server = [](const std::string&) { return true; };
    o.timeout_ms = 5000;
    return o;
  }

  FakeDelegate delegate_;
  std::unique_ptr<ControlServer> server_;
};

// How the session ended, once it has.
std::optional<SessionEnd> WaitForEnd(FakeDelegate& d) {
  for (int i = 0; i < 250 && !d.LastEnd(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
  return d.LastEnd();
}

}  // namespace

TEST(Tls, IdentityAndFingerprint) {
  auto fp = CertificateFingerprint(Identity().cert_pem);
  ASSERT_TRUE(fp);
  EXPECT_EQ(fp->rfind("sha256:", 0), 0u);
  EXPECT_EQ(fp->size(), 7u + 64u);
  EXPECT_EQ(CertificateFingerprint(Identity().cert_pem), fp);  // stable
  EXPECT_NE(Identity().key_pem.find("PRIVATE KEY"), std::string::npos);

  std::string error;
  auto other = GenerateTlsIdentity("x,CN=evil", &error);
  ASSERT_TRUE(other) << error;
  EXPECT_NE(CertificateFingerprint(other->cert_pem), fp);
  EXPECT_FALSE(CertificateFingerprint("not a certificate"));

  std::string formatted = FormatFingerprint(*fp);
  EXPECT_EQ(formatted.size(), 64u + 15u);
  EXPECT_EQ(formatted[4], ' ');
}

TEST_F(ControlTest, PasswordLoginAndSession) {
  auto r = ConnectAndStartSession(Options());
  ASSERT_EQ(r.error, "") << r.detail;
  EXPECT_EQ(r.fingerprint, CertificateFingerprint(Identity().cert_pem));
  EXPECT_EQ(r.server.server_name, "test-mac");
  EXPECT_EQ(r.session.port, 4100);
  EXPECT_EQ(r.session.key, delegate_.last_secrets.key);
  EXPECT_EQ(r.session.auth_token, delegate_.last_secrets.auth_token);
  ASSERT_EQ(r.session.displays.size(), 1u);
  EXPECT_EQ(r.session.displays[0].width, 2880);

  // The connection stays open for the session; ping it.
  ASSERT_TRUE(r.connection->channel().Send(Ping{42}));
  auto pong = r.connection->channel().Receive(5000);
  ASSERT_EQ(pong.status, MessageChannel::Received::kMessage);
  EXPECT_EQ(std::get<Pong>(*pong.message).id, 42);

  r.connection->Close("user_closed");
  for (int i = 0; i < 100 && server_->active_connections() > 0; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  EXPECT_EQ(server_->active_connections(), 0);
  std::lock_guard lock(delegate_.mu);
  EXPECT_EQ(delegate_.ends, 1);
}

TEST_F(ControlTest, UntrustedServerSendsNothing) {
  auto o = Options();
  std::string seen;
  o.trust_server = [&](const std::string& fp) {
    seen = fp;
    return false;
  };
  auto r = ConnectAndStartSession(o);
  EXPECT_EQ(r.error, "untrusted_server");
  EXPECT_EQ(seen, CertificateFingerprint(Identity().cert_pem));
  EXPECT_FALSE(r.connection);
  EXPECT_EQ(delegate_.starts, 0);
}

TEST_F(ControlTest, BadCredentials) {
  auto o = Options();
  o.auth.password = "wrong";
  auto r = ConnectAndStartSession(o);
  EXPECT_EQ(r.error, "bad_credentials");
  EXPECT_FALSE(r.connection);
}

TEST_F(ControlTest, RateLimitedAcrossConnections) {
  auto o = Options();
  o.auth.password = "wrong";
  for (int i = 0; i < 5; ++i) EXPECT_EQ(ConnectAndStartSession(o).error, "bad_credentials");
  auto r = ConnectAndStartSession(Options());
  EXPECT_EQ(r.error, "rate_limited");
  ASSERT_TRUE(r.retry_after_ms);
  EXPECT_GT(*r.retry_after_ms, 0);
}

TEST_F(ControlTest, ASecondClientTakesTheSessionOver) {
  auto first = ConnectAndStartSession(Options());
  ASSERT_EQ(first.error, "") << first.detail;
  auto second = ConnectAndStartSession(Options());
  EXPECT_EQ(second.error, "") << second.detail;
  // The first one was told why before its connection closed.
  std::string reason;
  for (int i = 0; i < 20 && reason.empty(); ++i) {
    auto r = first.connection->channel().Receive(250);
    if (r.status == MessageChannel::Received::kClosed) break;
    if (r.status == MessageChannel::Received::kMessage) {
      if (auto* bye = std::get_if<Bye>(&*r.message)) reason = bye->reason;
    }
  }
  EXPECT_EQ(reason, "session_replaced");
}

TEST_F(ControlTest, GarbageFrameGetsBadMessage) {
  std::string error;
  auto conn = TlsConnect("127.0.0.1", server_->port(), 5000, &error);
  ASSERT_TRUE(conn) << error;
  const std::string json = R"({"type":"hello","protocol":"zero"})";
  auto frame = EncodeFrame(json);
  ASSERT_TRUE(conn->WriteAll(frame->data(), frame->size()));
  MessageChannel ch(*conn);
  auto r = ch.Receive(5000);
  ASSERT_EQ(r.status, MessageChannel::Received::kMessage);
  EXPECT_EQ(std::get<Error>(*r.message).code, "bad_message");
  EXPECT_EQ(ch.Receive(5000).status, MessageChannel::Received::kClosed);
}

TEST_F(ControlTest, OversizedFrameClosesConnection) {
  std::string error;
  auto conn = TlsConnect("127.0.0.1", server_->port(), 5000, &error);
  ASSERT_TRUE(conn) << error;
  const uint8_t header[4] = {0x7f, 0xff, 0xff, 0xff};
  ASSERT_TRUE(conn->WriteAll(header, 4));
  MessageChannel ch(*conn);
  auto r = ch.Receive(5000);
  // The server answers bad_message (best effort) and closes.
  if (r.status == MessageChannel::Received::kMessage) {
    EXPECT_EQ(std::get<Error>(*r.message).code, "bad_message");
    r = ch.Receive(5000);
  }
  EXPECT_EQ(r.status, MessageChannel::Received::kClosed);
}

TEST_F(ControlTest, IdleConnectionGetsPingedThenClosed) {
  server_.reset();
  ControlServerOptions opts;
  opts.bind_address = "127.0.0.1";
  opts.port = 0;
  opts.ping_interval_ms = 100;
  opts.idle_timeout_ms = 400;
  ControlServer server(delegate_, Identity(), opts);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;
  auto conn = TlsConnect("127.0.0.1", server.port(), 5000, &error);
  ASSERT_TRUE(conn) << error;
  MessageChannel ch(*conn);
  auto r = ch.Receive(5000);
  ASSERT_EQ(r.status, MessageChannel::Received::kMessage);
  EXPECT_TRUE(std::holds_alternative<Ping>(*r.message));
  // Never answer: eventually bye idle_timeout.
  for (;;) {
    r = ch.Receive(5000);
    ASSERT_EQ(r.status, MessageChannel::Received::kMessage);
    if (auto* bye = std::get_if<Bye>(&*r.message)) {
      EXPECT_EQ(bye->reason, "idle_timeout");
      break;
    }
  }
}

// The network is gone: the server hears nothing more, and the session it ran
// ends as cut off.
TEST_F(ControlTest, ASilentClientIsCutOff) {
  server_.reset();
  ControlServerOptions opts;
  opts.bind_address = "127.0.0.1";
  opts.port = 0;
  opts.ping_interval_ms = 100;
  opts.idle_timeout_ms = 400;
  ControlServer server(delegate_, Identity(), opts);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;
  ClientOptions o;  // as Options(), which needs server_
  o.host = "127.0.0.1";
  o.port = server.port();
  o.client_name = "laptop";
  o.auth.username = "alice";
  o.auth.password = "secret";
  o.trust_server = [](const std::string&) { return true; };
  o.timeout_ms = 5000;
  auto r = ConnectAndStartSession(o);
  ASSERT_EQ(r.error, "") << r.detail;
  EXPECT_EQ(WaitForEnd(delegate_), SessionEnd::kCutOff);
}

// A session start that takes longer than the idle timeout (a desktop built
// and given up on a slow Mac) is not taken for silence once it is done: the
// client hears nothing for a while after session_ready either.
TEST_F(ControlTest, ASlowSessionStartIsNotIdle) {
  server_.reset();
  ControlServerOptions opts;
  opts.bind_address = "127.0.0.1";
  opts.port = 0;
  opts.ping_interval_ms = 300;
  opts.idle_timeout_ms = 600;
  ControlServer server(delegate_, Identity(), opts);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;
  delegate_.start_delay_ms = 1000;
  ClientOptions o;  // as Options(), which needs server_
  o.host = "127.0.0.1";
  o.port = server.port();
  o.client_name = "laptop";
  o.auth.username = "alice";
  o.auth.password = "secret";
  o.trust_server = [](const std::string&) { return true; };
  o.timeout_ms = 5000;
  auto r = ConnectAndStartSession(o);
  ASSERT_EQ(r.error, "") << r.detail;
  // For a while after session_ready the client answers pings, as the real
  // one does: no bye must come.
  const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
  while (std::chrono::steady_clock::now() < end) {
    auto m = r.connection->channel().Receive(100);
    if (m.status == MessageChannel::Received::kTimeout) continue;
    ASSERT_EQ(m.status, MessageChannel::Received::kMessage);
    ASSERT_FALSE(std::holds_alternative<Bye>(*m.message)) << "closed as idle right after a slow start";
    if (auto* ping = std::get_if<Ping>(&*m.message)) r.connection->channel().Send(Pong{ping->id});
  }
}

TEST_F(ControlTest, StopWithOpenSession) {
  auto r = ConnectAndStartSession(Options());
  ASSERT_EQ(r.error, "") << r.detail;
  server_->Stop();
  EXPECT_EQ(server_->active_connections(), 0);
  std::lock_guard lock(delegate_.mu);
  EXPECT_EQ(delegate_.ends, 1);
}

TEST_F(ControlTest, CloseConnectionsEndsSessionAndKeepsListening) {
  auto r = ConnectAndStartSession(Options());
  ASSERT_EQ(r.error, "") << r.detail;
  {
    std::lock_guard lock(delegate_.mu);
    EXPECT_EQ(delegate_.last_origin.peer_ip, "127.0.0.1");
    EXPECT_EQ(delegate_.last_origin.username, "alice");
  }
  server_->CloseConnections();
  for (int i = 0; i < 100 && server_->active_connections() > 0; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  EXPECT_EQ(server_->active_connections(), 0);
  {
    std::lock_guard lock(delegate_.mu);
    EXPECT_EQ(delegate_.ends, 1);
  }
  // The client is told why, then the connection is gone.
  auto got = r.connection->channel().Receive(2000);
  ASSERT_EQ(got.status, MessageChannel::Received::kMessage);
  EXPECT_EQ(std::get<Bye>(*got.message).reason, "server_disconnected");
  EXPECT_EQ(r.connection->channel().Receive(2000).status, MessageChannel::Received::kClosed);
  // And the next client gets in.
  auto again = ConnectAndStartSession(Options());
  EXPECT_EQ(again.error, "") << again.detail;
}

TEST(ControlServer, PortInUse) {
  FakeDelegate d;
  ControlServerOptions opts;
  opts.bind_address = "127.0.0.1";
  opts.port = 0;
  ControlServer a(d, Identity(), opts);
  std::string error;
  ASSERT_TRUE(a.Start(&error)) << error;
  opts.port = a.port();
  ControlServer b(d, Identity(), opts);
  EXPECT_FALSE(b.Start(&error));
  EXPECT_NE(error.find("listen"), std::string::npos);
}

namespace {

// The bye reason the client hears next (empty if the connection just closes).
std::string NextBye(rdm::ClientConnection& c) {
  for (int i = 0; i < 40; ++i) {
    auto r = c.channel().Receive(100);
    if (r.status == rdm::MessageChannel::Received::kClosed) return "";
    if (r.status == rdm::MessageChannel::Received::kMessage) {
      if (auto* bye = std::get_if<rdm::Bye>(&*r.message)) return bye->reason;
    }
  }
  return "(nothing)";
}

}  // namespace

TEST_F(ControlTest, DisconnectFromTheServerSaysSo) {
  auto r = ConnectAndStartSession(Options());
  ASSERT_EQ(r.error, "") << r.detail;
  server_->CloseConnections();
  EXPECT_EQ(NextBye(*r.connection), "server_disconnected");
}

TEST_F(ControlTest, AClientThatVanishesIsCutOffAndOneThatSaysByeIsNot) {
  // The connection just ends (the network, the client gone).
  std::string error;
  {
    auto conn = TlsConnect("127.0.0.1", server_->port(), 5000, &error);
    ASSERT_TRUE(conn) << error;
    MessageChannel ch(*conn);
    Auth a;
    a.username = "alice";
    a.password = "secret";
    ch.Send(ClientHello{});
    ch.Send(a);
    ch.Send(SessionRequest{});
    for (;;) {
      auto m = ch.Receive(5000);
      ASSERT_EQ(m.status, MessageChannel::Received::kMessage);
      if (std::holds_alternative<SessionReady>(*m.message)) break;
    }
    conn->Shutdown();
  }
  EXPECT_EQ(WaitForEnd(delegate_), SessionEnd::kCutOff);

  delegate_.last_end.reset();
  auto r = ConnectAndStartSession(Options());
  ASSERT_EQ(r.error, "") << r.detail;
  r.connection->Close("user_closed");
  EXPECT_EQ(WaitForEnd(delegate_), SessionEnd::kFinished);

  // The user at the server disconnects it: nobody is expected back.
  delegate_.last_end.reset();
  r = ConnectAndStartSession(Options());
  ASSERT_EQ(r.error, "") << r.detail;
  server_->CloseConnections();
  EXPECT_EQ(WaitForEnd(delegate_), SessionEnd::kFinished);
}

TEST_F(ControlTest, ATakenOverSessionIsCutOff) {
  // Its desktop goes on to the client that takes over: often the same one,
  // back before the server noticed that it was gone.
  auto first = ConnectAndStartSession(Options());
  ASSERT_EQ(first.error, "") << first.detail;
  auto second = ConnectAndStartSession(Options());
  ASSERT_EQ(second.error, "") << second.detail;
  EXPECT_EQ(delegate_.LastEnd(), SessionEnd::kCutOff);
}

TEST_F(ControlTest, StoppingTheServerSaysSo) {
  auto r = ConnectAndStartSession(Options());
  ASSERT_EQ(r.error, "") << r.detail;
  std::thread stop([&] { server_->Stop(); });
  EXPECT_EQ(NextBye(*r.connection), "server_shutdown");
  stop.join();
}

TEST_F(ControlTest, BothEndsKnowTheAddressPairOfTheConnection) {
  auto r = ConnectAndStartSession(Options());
  ASSERT_EQ(r.error, "") << r.detail;
  EXPECT_EQ(r.connection->peer_ip(), "127.0.0.1");  // where the picture goes
  std::lock_guard lock(delegate_.mu);
  EXPECT_EQ(delegate_.last_origin.local_ip, "127.0.0.1");  // where it is served from
}

// ---- a far path ------------------------------------------------------------

TEST_F(ControlTest, ConnectingWaitsForTheServerTwice) {
  FarPath path(server_->port(), 50ms);
  auto o = Options();
  o.port = path.port();
  auto r = ConnectAndStartSession(o);
  ASSERT_EQ(r.error, "") << r.detail;
  EXPECT_EQ(r.session.key, delegate_.last_secrets.key);
  // Once for TLS, once for hello, login and session together. (Until 7.6 for
  // each of them: 4.)
  EXPECT_EQ(path.round_trips(), 2);
}

TEST_F(ControlTest, ARefusalEndsAsBeforeOnAFarPath) {
  // What follows the login was sent before its answer: the server turns that
  // down too, but what the client reports is what became of the login.
  FarPath path(server_->port(), 20ms);
  auto o = Options();
  o.port = path.port();
  o.auth.password = "wrong";
  EXPECT_EQ(ConnectAndStartSession(o).error, "bad_credentials");
  o.auth.username = "bob";
  EXPECT_EQ(ConnectAndStartSession(o).error, "not_console_user");
  for (int i = 0; i < 3; ++i) ConnectAndStartSession(o);
  auto r = ConnectAndStartSession(Options());
  EXPECT_EQ(r.error, "rate_limited");
  ASSERT_TRUE(r.retry_after_ms);
  EXPECT_GT(*r.retry_after_ms, 0);
  std::lock_guard lock(delegate_.mu);
  EXPECT_EQ(delegate_.starts, 0);
}

TEST_F(ControlTest, ASessionThatCannotStartSaysWhyOnAFarPath) {
  FarPath path(server_->port(), 20ms);
  auto o = Options();
  o.port = path.port();
  o.request.display_index = 3;
  EXPECT_EQ(ConnectAndStartSession(o).error, "no_display");
}

namespace {

// A server of another base protocol: it answers the hello, says that it
// cannot talk to this client, and closes without a look at the rest.
void ServeAnotherProtocol(TlsListener& listener) {
  std::string error;
  std::unique_ptr<TlsConnection> conn;
  for (int i = 0; i < 50 && !conn; ++i) conn = listener.Accept(100, &error);
  ASSERT_TRUE(conn) << error;
  ASSERT_TRUE(conn->ServerHandshake(5000, &error)) << error;
  MessageChannel ch(*conn);
  auto hello = ch.Receive(5000);
  ASSERT_EQ(hello.status, MessageChannel::Received::kMessage);
  ASSERT_TRUE(std::holds_alternative<ClientHello>(*hello.message));
  ServerHello answer;
  answer.protocol = kProtocolVersion + 1;
  answer.server_name = "other";
  ch.Send(answer);
  ch.Send(Error{"incompatible", "server speaks another protocol"});
  conn->Close();
}

// The sockets of this process that are an end of a connection to `port`.
std::vector<int> SocketsOf(uint16_t port) {
  std::vector<int> out;
  for (int fd = 0; fd < 256; ++fd) {
    sockaddr_in here{}, there{};
    socklen_t a = sizeof here, b = sizeof there;
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&here), &a) != 0 || here.sin_family != AF_INET ||
        getpeername(fd, reinterpret_cast<sockaddr*>(&there), &b) != 0) {
      continue;
    }
    if (ntohs(here.sin_port) == port || ntohs(there.sin_port) == port) out.push_back(fd);
  }
  return out;
}

}  // namespace

TEST(ControlClient, AnIncompatibleServerIsSaidToBeOne) {
  std::string error;
  auto listener = TlsListener::Listen("127.0.0.1", 0, Identity(), &error);
  ASSERT_TRUE(listener) << error;
  for (int far : {0, 1}) {
    std::thread server([&] { ServeAnotherProtocol(*listener); });
    FarPath path(listener->port(), 20ms);
    ClientOptions o;
    o.host = "127.0.0.1";
    o.port = far ? path.port() : listener->port();
    o.auth.username = "alice";
    o.auth.password = "secret";
    o.trust_server = [](const std::string&) { return true; };
    o.timeout_ms = 5000;
    auto r = ConnectAndStartSession(o);
    EXPECT_EQ(r.error, "incompatible") << r.detail;
    EXPECT_EQ(r.server.server_name, "other");
    server.join();
  }
}

TEST_F(ControlTest, NeitherEndWaitsForAnAcknowledgementToSendMore) {
  // Nagle's algorithm would hold back the second small write of a flight for
  // a round trip (which a proxy on this computer cannot show: here the
  // acknowledgement is there at once).
  auto r = ConnectAndStartSession(Options());
  ASSERT_EQ(r.error, "") << r.detail;
  const std::vector<int> ends = SocketsOf(server_->port());
  ASSERT_EQ(ends.size(), 2u);
  for (int fd : ends) {
    int on = 0;
    socklen_t len = sizeof on;
    ASSERT_EQ(getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, &len), 0);
    EXPECT_NE(on, 0);
  }
}

TEST_F(ControlTest, AClientThatGaveUpWaitingIsExpectedBack) {
  // Its server is still building the desktop, or checking the password: when
  // that is done it hears that the client went, and keeps the desktop for its
  // next try.
  auto o = Options();
  o.timeout_ms = o.session_timeout_ms = 300;
  delegate_.start_delay_ms = 700;
  EXPECT_EQ(ConnectAndStartSession(o).error, "timeout");
  EXPECT_EQ(WaitForEnd(delegate_), SessionEnd::kCutOff);
  delegate_.last_end.reset();
  delegate_.start_delay_ms = 0;
  delegate_.check_delay_ms = 700;
  EXPECT_EQ(ConnectAndStartSession(o).error, "timeout");
  EXPECT_EQ(WaitForEnd(delegate_), SessionEnd::kCutOff);
}
