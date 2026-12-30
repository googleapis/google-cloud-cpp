// Copyright 2026 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_TESTING_UTIL_LOOPBACK_HTTP_SERVER_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_TESTING_UTIL_LOOPBACK_HTTP_SERVER_H

#ifndef _WIN32
#include "google/cloud/version.h"
#include "absl/strings/match.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace testing_util {

/**
 * Serves the same HTTP response on each loopback connection.
 *
 * Supply a complete HTTP/1.1 response, including headers and body. The server
 * replies as soon as it receives the headers, then briefly drains any remaining
 * request data. It does not parse bodies or support persistent connections.
 *
 * Defined only on POSIX platforms (guarded with `#ifndef _WIN32`); callers
 * must guard uses accordingly. The constructor starts a background thread
 * joined in the destructor, so any single-threaded test setup (such as
 * environment variable guards) should be constructed before this object and
 * outlive it.
 */
class LoopbackHttpServer {
 public:
  LoopbackHttpServer()
      : LoopbackHttpServer(
            "HTTP/1.1 200 OK\r\n"
            "Content-Length: 2\r\n"
            "Connection: close\r\n\r\n"
            "ok") {}

  explicit LoopbackHttpServer(std::string_view response) : response_(response) {
    listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) return;
    int const opt = 1;
    setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    int const listen_flags = fcntl(listen_fd_, F_GETFL, 0);
    if (bind(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr),
             sizeof(addr)) != 0 ||
        listen(listen_fd_, 8) != 0 || listen_flags < 0 ||
        fcntl(listen_fd_, F_SETFL, listen_flags | O_NONBLOCK) != 0) {
      close(listen_fd_);
      listen_fd_ = -1;
      return;
    }
    socklen_t len = sizeof(addr);
    if (getsockname(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr),
                    &len) != 0) {
      close(listen_fd_);
      listen_fd_ = -1;
      return;
    }
    port_ = ntohs(addr.sin_port);
    server_thread_ = std::thread([this] { Serve(); });
  }

  ~LoopbackHttpServer() {
    stop_.store(true);
    if (server_thread_.joinable()) server_thread_.join();
    if (listen_fd_ >= 0) close(listen_fd_);
  }

  LoopbackHttpServer(LoopbackHttpServer const&) = delete;
  LoopbackHttpServer& operator=(LoopbackHttpServer const&) = delete;
  LoopbackHttpServer(LoopbackHttpServer&&) = delete;
  LoopbackHttpServer& operator=(LoopbackHttpServer&&) = delete;

  bool is_valid() const { return listen_fd_ >= 0 && port_ != 0; }
  std::string endpoint() const {
    return "http://127.0.0.1:" + std::to_string(port_);
  }
  int connection_count() const { return connection_count_.load(); }
  std::string last_request() const {
    std::scoped_lock<std::mutex> lk(mu_);
    return last_request_;
  }

 private:
  using Clock = std::chrono::steady_clock;

  // Check for teardown even when a peer stops sending or receiving. Readiness
  // can change after poll(), so the socket operations must not block either.
  bool WaitFor(int fd, std::int16_t events, Clock::time_point deadline) const {
    pollfd socket_event{fd, events, 0};
    while (!stop_.load() && Clock::now() < deadline) {
      int const ready = poll(&socket_event, 1, /*timeout=*/10);
      if (ready > 0) return true;
      if (ready < 0 && errno != EINTR) return false;
    }
    return false;
  }

  static bool CanRetry() {
    return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK;
  }

  std::string ReadRequestHeaders(int client_fd) const {
    std::string req;
    char buf[4096];
    while (!absl::StrContains(req, "\r\n\r\n") &&
           WaitFor(client_fd, POLLIN, Clock::time_point::max())) {
      ssize_t const n = recv(client_fd, buf, sizeof(buf), MSG_DONTWAIT);
      if (n < 0 && CanRetry()) continue;
      if (n <= 0) break;
      req.append(buf, static_cast<std::size_t>(n));
    }
    return req;
  }

  void WriteResponse(int client_fd) const {
#ifdef SO_NOSIGPIPE
    int const no_sigpipe = 1;
    setsockopt(client_fd, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe,
               sizeof(no_sigpipe));
#endif
#ifdef MSG_NOSIGNAL
    int const send_flags = MSG_NOSIGNAL | MSG_DONTWAIT;
#else
    int const send_flags = MSG_DONTWAIT;
#endif
    std::size_t written = 0;
    while (written < response_.size() &&
           WaitFor(client_fd, POLLOUT, Clock::time_point::max())) {
      ssize_t const n = send(client_fd, response_.data() + written,
                             response_.size() - written, send_flags);
      if (n < 0 && CanRetry()) continue;
      if (n <= 0) break;
      written += static_cast<std::size_t>(n);
    }
  }

  void DrainRequest(int client_fd) const {
    // Signal the end of the response before waiting for the peer's EOF. One
    // deadline for the whole drain lets the next client proceed even if the
    // first keeps sending (RFC 9112, section 9.6).
    Clock::time_point const deadline = Clock::now() + std::chrono::seconds(1);
    while (shutdown(client_fd, SHUT_WR) != 0) {
      if (errno != EINTR || stop_.load() || Clock::now() >= deadline) return;
    }
    char buf[4096];
    while (WaitFor(client_fd, POLLIN, deadline)) {
      ssize_t const n = recv(client_fd, buf, sizeof(buf), MSG_DONTWAIT);
      if (n < 0 && CanRetry()) continue;
      if (n <= 0) return;
    }
  }

  void Serve() {
    while (WaitFor(listen_fd_, POLLIN, Clock::time_point::max())) {
      int const client_fd = accept(listen_fd_, nullptr, nullptr);
      if (client_fd < 0 && CanRetry()) continue;
      if (client_fd < 0) break;
      connection_count_.fetch_add(1);
      std::string req = ReadRequestHeaders(client_fd);
      {
        std::scoped_lock<std::mutex> lk(mu_);
        last_request_ = std::move(req);
      }
      WriteResponse(client_fd);
      DrainRequest(client_fd);
      close(client_fd);
    }
  }

  std::string const response_;
  int listen_fd_ = -1;
  std::uint16_t port_ = 0;
  std::atomic<bool> stop_{false};
  std::atomic<int> connection_count_{0};
  mutable std::mutex mu_;
  std::string last_request_;
  std::thread server_thread_;
};

}  // namespace testing_util
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google
#endif  // _WIN32

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_TESTING_UTIL_LOOPBACK_HTTP_SERVER_H
