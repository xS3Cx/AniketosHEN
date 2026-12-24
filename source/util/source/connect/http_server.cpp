/* Listener + one detached thread per connection (at most kMaxConns), HTTP/1.1
   keep-alive, deadlines against slow clients, and a stop that wakes every
   blocked connection. */
#include "connect/server_internal.hpp"

#include <onion/log.h>

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <iterator>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <vector>

namespace web {

struct Conn {
  int fd = -1;
  std::string buf;          /* received, not consumed yet */
  long long body_left = 0;  /* Streamed body bytes not read yet */
  bool expect_continue = false;
  bool continue_sent = false;
  bool stream = false;      /* an SSE stream (counts toward kMaxStreams) */
};

namespace {

using Clock = std::chrono::steady_clock;

constexpr int kIdleSec = 5;     /* keep-alive wait for the next request: idle sockets free their slot soon */
constexpr int kHeadSec = 10;    /* the whole head, from its first byte */
constexpr int kBodySec = 15;    /* a JSON body */
constexpr int kStreamSec = 10;  /* each chunk of a streamed body */
constexpr size_t kStackSize = 256 * 1024;
constexpr int kAcceptPollMs = 100;
constexpr int kSleptMs = 3000;       /* one accept poll that took this long: the console slept */
constexpr int kRelistenMs = 1000;    /* between tries to open a new listener */

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

struct Server {
  std::mutex mu; /* guards everything below */
  int listen = -1;
  bool stop = false;
  bool accept_live = false;
  int clients[kMaxConns];
  int streams = 0;
  Server() { std::fill(std::begin(clients), std::end(clients), -1); }
} server;

struct ConnArgs {
  int fd;
  int slot;
  char ip[INET_ADDRSTRLEN];
};

/* Appends what arrives before `deadline`; false on EOF, error or timeout. */
bool recv_more(Conn &c, Clock::time_point deadline) {
  for (;;) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
    if (left.count() <= 0)
      return false;
    pollfd p{c.fd, POLLIN, 0};
    const int r = poll(&p, 1, static_cast<int>(left.count()));
    if (r < 0 && errno == EINTR)
      continue;
    if (r <= 0)
      return false;
    char chunk[16 * 1024];
    const ssize_t n = recv(c.fd, chunk, sizeof(chunk), 0);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      return false;
    c.buf.append(chunk, static_cast<size_t>(n));
    return true;
  }
}

/* Response.file_fd: the head, then the file in 64 KiB pieces; closes the fd. */
bool send_file(Conn &c, const Request &req, const Response &res, bool keep) {
  const std::string head = serialize_head(res, res.file_length, keep);
  bool sent = conn_send(c, head.data(), head.size());
  if (req.method != Method::Head) {
    std::vector<char> chunk(64 * 1024);
    long long at = res.file_offset, left = res.file_length;
    while (sent && left > 0) {
      const size_t want = left < static_cast<long long>(chunk.size())
                              ? static_cast<size_t>(left) : chunk.size();
      const ssize_t n = pread(res.file_fd, chunk.data(), want, static_cast<off_t>(at));
      if (n < 0 && errno == EINTR)
        continue;
      /* a short file now: the promised length cannot be kept, so close */
      sent = n > 0 && conn_send(c, chunk.data(), static_cast<size_t>(n));
      at += n;
      left -= n;
    }
  }
  close(res.file_fd);
  return sent;
}

bool send_response(Conn &c, const Request &req, const Response &res, bool keep) {
  if (res.file_fd >= 0)
    return send_file(c, req, res, keep);
  const std::string head = serialize_head(res, static_cast<long long>(res.body.size()), keep);
  if (req.method == Method::Head || res.body.empty())
    return conn_send(c, head.data(), head.size());
  if (res.body.size() < 16 * 1024) {
    const std::string all = head + res.body;
    return conn_send(c, all.data(), all.size());
  }
  return conn_send(c, head.data(), head.size()) &&
         conn_send(c, res.body.data(), res.body.size());
}

void send_error(Conn &c, int status, const char *code) {
  Request req;
  Response res;
  fail(res, status, code, status_text(status));
  send_response(c, req, res, false);
}

void fill_session(Request &req) {
  const auto cookie = req.headers.find("cookie");
  const std::string token = cookie == req.headers.end() ? "" : cookie_value(cookie->second, "aks");
  int left = 0;
  const bool known = sessions().lookup(token, time(nullptr), req.approved, left);
  req.session_id = known ? token : "";
  req.authed = known || !sessions().pin_set();
  req.approved = req.approved || (req.authed && sessions().trust_all());
  const std::string device_token =
      cookie == req.headers.end() ? "" : cookie_value(cookie->second, "akd");
  DeviceTable::Device device;
  if (req.authed && !device_token.empty() &&
      devices().lookup(device_token, time(nullptr), &device)) {
    req.device_trusted = true;
    req.device_id = device.id;
  }
}

/* One request on the connection; false = close it. */
bool serve_one(Conn &c, const char *ip, bool last) {
  size_t head_len;
  Clock::time_point deadline = Clock::now() + std::chrono::seconds(kIdleSec);
  bool started = !c.buf.empty();
  if (started)
    deadline = Clock::now() + std::chrono::seconds(kHeadSec);
  while (!(head_len = head_length(c.buf.data(), c.buf.size()))) {
    if (c.buf.size() >= kMaxHead) {
      send_error(c, 431, "headers_too_large");
      return false;
    }
    if (!recv_more(c, deadline))
      return false;
    if (!started) {
      started = true;
      deadline = Clock::now() + std::chrono::seconds(kHeadSec);
    }
  }
  if (head_len > kMaxHead) {
    send_error(c, 431, "headers_too_large");
    return false;
  }

  Request req;
  req.conn = &c;
  req.client_ip = ip;
  const HeadResult hr = parse_head(std::string_view(c.buf.data(), head_len - 4), req);
  c.buf.erase(0, head_len);
  if (hr.status) {
    send_error(c, hr.status, hr.code);
    return false;
  }
  bool keep = hr.keep_alive && !last;
  bool body_pending = req.content_length > 0;
  fill_session(req);

  Response res;
  const Route *route = nullptr;
  std::string allow;
  switch (global_router().match(req.method, req.path, &route, req.params, allow)) {
  case Router::Match::Found: {
    const char *code = "";
    const bool streamed = route->guards & Streamed;
    if (const int status = check_guards(req, route->guards, sessions().pin_set(), &code)) {
      fail(res, status, code, status_text(status));
      break;
    }
    if (streamed) {
      const bool no_body = req.content_length <= 0 &&
                           !((route->guards & Empty) && req.headers.count("content-length"));
      if (no_body || (!(route->guards & Large) && req.content_length > kMaxUpload)) {
        const int status = no_body ? 411 : 413;
        fail(res, status, status == 411 ? "length_required" : "payload_too_large",
             status_text(status));
        break;
      }
      c.body_left = req.content_length;
      c.expect_continue = hr.expect_continue;
      c.continue_sent = false;
      req.body_fd = c.fd;
    } else if (req.content_length > static_cast<long long>(kMaxJsonBody)) {
      fail(res, 413, "payload_too_large", status_text(413));
      break;
    } else if (body_pending) {
      if (hr.expect_continue) {
        static const char kContinue[] = "HTTP/1.1 100 Continue\r\n\r\n";
        if (!conn_send(c, kContinue, sizeof(kContinue) - 1))
          return false;
      }
      const auto body_deadline = Clock::now() + std::chrono::seconds(kBodySec);
      const size_t need = static_cast<size_t>(req.content_length);
      while (c.buf.size() < need)
        if (!recv_more(c, body_deadline))
          return false;
      req.body.assign(c.buf, 0, need);
      c.buf.erase(0, need);
      body_pending = false;
    }
    route->handler(req, res);
    if (streamed)
      body_pending = c.body_left > 0;
    break;
  }
  case Router::Match::WrongMethod:
    fail(res, 405, "method_not_allowed", status_text(405));
    res.headers.emplace_back("Allow", allow);
    break;
  case Router::Match::NotFound:
    if ((req.method == Method::Get || req.method == Method::Head) &&
        req.path.compare(0, 5, "/api/") != 0 && req.path != "/api" && serve_static(req, res))
      break;
    fail(res, 404, "not_found", status_text(404));
    break;
  }

  if (c.stream) {
    sse_run(c);
    return false;
  }
  if (body_pending)
    keep = false; /* the unread body would be taken for the next request */
  return send_response(c, req, res, keep) && keep;
}

void *conn_thread(void *arg) {
  ConnArgs *a = static_cast<ConnArgs *>(arg);
  Conn c;
  c.fd = a->fd;
  for (int n = 1; serve_one(c, a->ip, n >= kMaxRequestsPerConn); ++n) {
  }
  {
    std::lock_guard<std::mutex> g(server.mu);
    server.clients[a->slot] = -1;
    if (c.stream)
      --server.streams;
  }
  close(a->fd); /* after the slot is free, so stop never shuts a reused fd */
  delete a;
  return nullptr;
}

void set_socket_options(int fd) {
  const timeval tv{10, 0};
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
  const int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
}

/* A listening socket on `port`; -1 with the reason in *err. */
int open_listener(int port, int *err) {
  const int ls = socket(AF_INET, SOCK_STREAM, 0);
  if (ls < 0) {
    *err = errno;
    return -1;
  }
  const int one = 1;
  setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(static_cast<uint16_t>(port));
  if (bind(ls, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 || listen(ls, 16) != 0) {
    *err = errno ? errno : EIO;
    close(ls);
    return -1;
  }
  return ls;
}

/* False when the listening socket itself is broken (rest mode aborts it). */
bool accept_one(int ls) {
  sockaddr_in peer{};
  socklen_t peer_len = sizeof(peer);
  const int fd = accept(ls, reinterpret_cast<sockaddr *>(&peer), &peer_len);
  if (fd < 0)
    return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK || errno == EMFILE ||
           errno == ENFILE || errno == ENOBUFS || errno == ENOMEM;
  set_socket_options(fd);
  int slot = -1;
  {
    std::lock_guard<std::mutex> g(server.mu);
    for (int i = 0; i < kMaxConns && slot < 0 && !server.stop; ++i)
      if (server.clients[i] < 0)
        slot = i;
    if (slot >= 0)
      server.clients[slot] = fd;
  }
  if (slot < 0) {
    static const char kBusy[] =
        "HTTP/1.1 503 Service Unavailable\r\nContent-Type: application/json\r\n"
        "Content-Length: 65\r\nRetry-After: 1\r\nConnection: close\r\n\r\n"
        "{\"error\":{\"code\":\"server_busy\",\"message\":\"Too many connections\"}}";
    send(fd, kBusy, sizeof(kBusy) - 1, kSendFlags | MSG_DONTWAIT);
    close(fd);
    return true;
  }
  ConnArgs *a = new ConnArgs{fd, slot, ""};
  inet_ntop(AF_INET, &peer.sin_addr, a->ip, sizeof(a->ip));
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, kStackSize);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  pthread_t thr;
  const int err = pthread_create(&thr, &attr, conn_thread, a);
  pthread_attr_destroy(&attr);
  if (err != 0) {
    LOG_WARN("[connect] connection thread failed (%d)", err);
    {
      std::lock_guard<std::mutex> g(server.mu);
      server.clients[slot] = -1;
    }
    close(fd);
    delete a;
  }
  return true;
}

void *accept_thread(void *arg) {
  const int port = static_cast<int>(reinterpret_cast<intptr_t>(arg));
  Clock::time_point retry_at{}; /* the next try while there is no listener */
  for (;;) {
    int ls;
    {
      std::lock_guard<std::mutex> g(server.mu);
      if (server.stop)
        break;
      ls = server.listen;
    }
    if (ls < 0) {
      int err = 0;
      if (Clock::now() < retry_at || (ls = open_listener(port, &err)) < 0) {
        if (err != 0)
          retry_at = Clock::now() + std::chrono::milliseconds(kRelistenMs);
        usleep(kAcceptPollMs * 1000);
        continue;
      }
      std::lock_guard<std::mutex> g(server.mu);
      server.listen = ls;
      LOG_INFO("[connect] server listening on port %d again", port);
      continue; /* the stop flag may have been set meanwhile */
    }
    pollfd p{ls, POLLIN, 0};
    const auto before = Clock::now();
    const int ready = poll(&p, 1, kAcceptPollMs);
    bool ok = Clock::now() - before < std::chrono::milliseconds(kSleptMs);
    if (ready > 0 && ok)
      ok = (p.revents & POLLIN) ? accept_one(ls) : false;
    if (!ok) {
      LOG_WARN("[connect] listener on port %d lost; opening a new one", port);
      std::lock_guard<std::mutex> g(server.mu);
      close(ls);
      server.listen = -1;
    }
  }
  std::lock_guard<std::mutex> g(server.mu);
  if (server.listen >= 0)
    close(server.listen);
  server.listen = -1;
  server.accept_live = false;
  LOG_INFO("[connect] server on port %d stopped", port);
  return nullptr;
}

} // namespace

bool conn_send(Conn &c, const void *data, size_t len) {
  const char *p = static_cast<const char *>(data);
  while (len > 0) {
    const ssize_t n = send(c.fd, p, len, kSendFlags);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      return false;
    p += n;
    len -= static_cast<size_t>(n);
  }
  return true;
}

bool conn_peer_gone(Conn &c) {
  char byte;
  const ssize_t n = recv(c.fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
  return n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR);
}

int sse_stream_count() {
  std::lock_guard<std::mutex> g(server.mu);
  return server.streams;
}

bool conn_mark_stream(Conn &c) {
  std::lock_guard<std::mutex> g(server.mu);
  if (server.streams >= kMaxStreams)
    return false;
  ++server.streams;
  c.stream = true;
  return true;
}

bool read_body(Request &req, void *buf, size_t n, size_t *got) {
  *got = 0;
  if (!req.conn)
    return false;
  Conn &c = *req.conn;
  if (c.body_left <= 0 || n == 0)
    return true;
  if (c.expect_continue && !c.continue_sent) {
    static const char kContinue[] = "HTTP/1.1 100 Continue\r\n\r\n";
    c.continue_sent = true;
    if (!conn_send(c, kContinue, sizeof(kContinue) - 1))
      return false;
  }
  if (c.buf.empty() && !recv_more(c, Clock::now() + std::chrono::seconds(kStreamSec)))
    return false;
  size_t take = c.buf.size() < n ? c.buf.size() : n;
  if (static_cast<long long>(take) > c.body_left)
    take = static_cast<size_t>(c.body_left);
  std::memcpy(buf, c.buf.data(), take);
  c.buf.erase(0, take);
  c.body_left -= static_cast<long long>(take);
  *got = take;
  return true;
}

int server_start(int port) {
  std::lock_guard<std::mutex> g(server.mu);
  if (server.accept_live)
    return EBUSY;
  int err = 0;
  const int ls = open_listener(port, &err);
  if (ls < 0)
    return err;
  server.listen = ls;
  server.stop = false;
  pthread_t thr;
  if (pthread_create(&thr, nullptr, accept_thread,
                     reinterpret_cast<void *>(static_cast<intptr_t>(port))) != 0) {
    close(ls);
    server.listen = -1;
    return EAGAIN;
  }
  pthread_detach(thr);
  server.accept_live = true;
  return 0;
}

bool server_stop() {
  {
    std::lock_guard<std::mutex> g(server.mu);
    if (!server.accept_live)
      return true;
    server.stop = true;
    for (int fd : server.clients)
      if (fd >= 0)
        shutdown(fd, SHUT_RDWR); /* wakes recv/poll; the thread closes it */
  }
  sse_wake_all();
  for (int i = 0; i < 30; ++i) { /* the accept poll is 100 ms */
    {
      std::lock_guard<std::mutex> g(server.mu);
      if (!server.accept_live)
        return true;
    }
    usleep(50 * 1000);
  }
  return false;
}

} // namespace web
