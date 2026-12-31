#pragma once
// A far path to a server on this computer: a TCP proxy on a port of its own
// that holds back what either side sends, and counts how often the client
// waited for the server.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <thread>
#include <vector>

namespace rdm::testing {

class FarPath {
 public:
  using Clock = std::chrono::steady_clock;

  FarPath(uint16_t server_port, std::chrono::milliseconds each_way) : server_port_(server_port), each_way_(each_way) {
    listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a = Loopback(0);
    socklen_t len = sizeof a;
    if (bind(listen_fd_, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 && listen(listen_fd_, 8) == 0 &&
        getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&a), &len) == 0) {
      port_ = ntohs(a.sin_port);
    }
    thread_ = std::thread([this] { Run(); });
  }
  ~FarPath() {
    stop_ = true;
    thread_.join();
    close(listen_fd_);
  }

  uint16_t port() const { return port_; }
  // Of the last connection: how often the client sent something after it had
  // heard something new. Each of those took it a round trip.
  int round_trips() const { return round_trips_; }

 private:
  static sockaddr_in Loopback(uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    return a;
  }

  // What one side sent, on its way to the other.
  struct Way {
    int from, to;
    std::deque<std::pair<Clock::time_point, std::vector<uint8_t>>> under_way;  // an empty one: that side is done
    bool done_sending = false, done = false;
  };

  void Run() {
    while (!stop_) {
      pollfd p{listen_fd_, POLLIN, 0};
      if (poll(&p, 1, 20) <= 0) continue;
      const int client = accept(listen_fd_, nullptr, nullptr);
      const int server = socket(AF_INET, SOCK_STREAM, 0);
      sockaddr_in a = Loopback(server_port_);
      if (connect(server, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0) Carry(client, server);
      close(client);
      close(server);
    }
  }

  void Carry(int client, int server) {
    int one = 1;
    for (int fd : {client, server}) {
      setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
      setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    }
    round_trips_ = 0;
    bool heard = true;  // the client has heard something since it last sent
    Way ways[2] = {{client, server, {}}, {server, client, {}}};
    while (!stop_ && !(ways[0].done && ways[1].done)) {
      pollfd fds[2];
      for (int i = 0; i < 2; ++i) fds[i] = {ways[i].done_sending ? -1 : ways[i].from, POLLIN, 0};
      poll(fds, 2, 1);
      for (int i = 0; i < 2; ++i) {
        Way& w = ways[i];
        if (!w.done_sending && fds[i].revents) {
          std::vector<uint8_t> bytes(65536);
          const ssize_t n = recv(w.from, bytes.data(), bytes.size(), MSG_DONTWAIT);
          bytes.resize(static_cast<size_t>(std::max<ssize_t>(n, 0)));
          w.done_sending = n <= 0;
          if (i == 0 && n > 0 && heard) {
            ++round_trips_;
            heard = false;
          }
          w.under_way.emplace_back(Clock::now() + each_way_, std::move(bytes));
        }
        while (!w.under_way.empty() && w.under_way.front().first <= Clock::now()) {
          const std::vector<uint8_t>& bytes = w.under_way.front().second;
          if (bytes.empty()) {
            shutdown(w.to, SHUT_WR);
            w.done = true;
          } else {
            send(w.to, bytes.data(), bytes.size(), 0);
            if (i == 1) heard = true;
          }
          w.under_way.pop_front();
        }
      }
    }
  }

  const uint16_t server_port_;
  const std::chrono::milliseconds each_way_;
  int listen_fd_ = -1;
  uint16_t port_ = 0;
  std::atomic<int> round_trips_{0};
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

}  // namespace rdm::testing
