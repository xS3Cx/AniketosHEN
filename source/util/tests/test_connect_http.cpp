/* Host tests for the connect web server core (util/source/connect): HTTP
   parsing, routing, sessions/lockout, guards, static files, SSE ring, and a
   loopback server for keep-alive, limits, uploads and stop. */
#include "test_harness.h"

#include "connect/server_internal.hpp"

#include <arpa/inet.h>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace web {
/* The tests' stand-in for the embedded site. */
static const unsigned char kIndex[] = "<!doctype html>";
static const unsigned char kCss[] = "body{}";
static const unsigned char kFont[] = "wOF2";
static const uint64_t kIndexSize = sizeof(kIndex) - 1, kCssSize = sizeof(kCss) - 1,
                      kFontSize = sizeof(kFont) - 1;
const SiteFile kSiteFiles[] = {{"index.html", kIndex, &kIndexSize},
                               {"css/app.css", kCss, &kCssSize},
                               {"fonts/a b.woff2", kFont, &kFontSize},
                               {nullptr, nullptr, nullptr}};
} // namespace web

using namespace web;

namespace {

HeadResult parse(const std::string &head, Request &r) { return parse_head(head, r); }
int parse_status(const std::string &head) {
  Request r;
  return parse(head, r).status;
}

int test_parse_ok() {
  Request r;
  const HeadResult h = parse("GET /api/v1/logs/a%20b?tail=10&x=a+b&flag HTTP/1.1\r\n"
                             "Host: 192.168.0.5:5055\r\nCookie: x=1\r\ncookie: aks=ab\r\n"
                             "X-Custom:  v  ",
                             r);
  TEST_ASSERT_EQ_INT(0, h.status);
  TEST_ASSERT_TRUE(h.keep_alive);
  TEST_ASSERT_TRUE(r.method == Method::Get);
  TEST_ASSERT_STREQ("/api/v1/logs/a%20b", r.path.c_str());
  TEST_ASSERT_STREQ("10", r.query["tail"].c_str());
  TEST_ASSERT_STREQ("a b", r.query["x"].c_str());
  TEST_ASSERT_TRUE(r.query.count("flag") == 1);
  TEST_ASSERT_STREQ("x=1; aks=ab", r.headers["cookie"].c_str());
  TEST_ASSERT_STREQ("v", r.headers["x-custom"].c_str());
  TEST_ASSERT_STREQ("ab", cookie_value(r.headers["cookie"], "aks").c_str());
  TEST_ASSERT_STREQ("", cookie_value("aksx=1; xaks=2", "aks").c_str());

  Request p;
  const HeadResult b = parse("POST /x HTTP/1.1\r\nHost: h\r\nContent-Length: 42\r\n"
                             "Connection: close\r\nExpect: 100-continue",
                             p);
  TEST_ASSERT_EQ_INT(0, b.status);
  TEST_ASSERT_TRUE(!b.keep_alive && b.expect_continue);
  TEST_ASSERT_TRUE(p.content_length == 42);

  Request old;
  const HeadResult o = parse("GET / HTTP/1.0", old);
  TEST_ASSERT_EQ_INT(0, o.status);
  TEST_ASSERT_TRUE(!o.keep_alive);
  TEST_ASSERT_EQ_INT(0, parse("GET / HTTP/1.0\r\nConnection: Keep-Alive", old).status);
  TEST_ASSERT_TRUE(parse("GET / HTTP/1.0\r\nConnection: Keep-Alive", old).keep_alive);
  return 0;
}

int test_parse_malformed() {
  const char *const bad400[] = {
      "",
      "GET",
      "GET /",
      "GET  / HTTP/1.1\r\nHost: h",
      "GET / HTTP/1.1 extra\r\nHost: h",
      "GET x HTTP/1.1\r\nHost: h",
      "GET http://h/ HTTP/1.1\r\nHost: h",
      "GET /a\tb HTTP/1.1\r\nHost: h",
      "GET / HTTP/1.1",                                      /* no Host */
      "GET / HTTP/1.1\r\nHost: h\r\nBad Header: 1",          /* space in name */
      "GET / HTTP/1.1\r\nHost: h\r\nNoColon",
      "GET / HTTP/1.1\r\nHost: h\r\n folded: 1",
      "GET / HTTP/1.1\r\nHost: h\r\n: empty",
      "GET / HTTP/1.1\r\nHost: h\r\nHost: h2",
      "POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 1\r\nContent-Length: 1",
      "POST / HTTP/1.1\r\nHost: h\r\nContent-Length: -1",
      "POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 1x",
      "POST / HTTP/1.1\r\nHost: h\r\nContent-Length: ",
      "GET /a/../b HTTP/1.1\r\nHost: h",
      "GET /a/%2e%2E/b HTTP/1.1\r\nHost: h",
      "GET /.. HTTP/1.1\r\nHost: h",
      "GET /%zz HTTP/1.1\r\nHost: h",
      "GET /%4 HTTP/1.1\r\nHost: h",
      "GET /a%00 HTTP/1.1\r\nHost: h",
      "GET /?a=%zz HTTP/1.1\r\nHost: h",
      "GET / HTTP/1.1\r\nHost: h\r\nX: a\x01" "b",
      "G(T / HTTP/1.1\r\nHost: h",
      "GET / FTP/1.1\r\nHost: h",
  };
  for (const char *h : bad400)
    if (parse_status(h) != 400)
      return onion_test_fail(__FILE__, __LINE__, "expected 400 for \"%s\", got %d", h,
                             parse_status(h));
  TEST_ASSERT_EQ_INT(505, parse_status("GET / HTTP/2.0\r\nHost: h"));
  TEST_ASSERT_EQ_INT(501, parse_status("BREW / HTTP/1.1\r\nHost: h"));
  TEST_ASSERT_EQ_INT(501, parse_status("OPTIONS / HTTP/1.1\r\nHost: h"));
  TEST_ASSERT_EQ_INT(501, parse_status("POST / HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked"));
  TEST_ASSERT_EQ_INT(413, parse_status("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 1234567890123456789"));
  TEST_ASSERT_EQ_INT(417, parse_status("POST / HTTP/1.1\r\nHost: h\r\nExpect: 200-ok"));
  std::string many = "GET / HTTP/1.1\r\nHost: h";
  for (int i = 0; i < 70; ++i)
    many += "\r\nX" + std::to_string(i) + ": 1";
  TEST_ASSERT_EQ_INT(431, parse_status(many));
  TEST_ASSERT_EQ_INT(400, parse_status("GET /" + std::string(3000, 'a') + " HTTP/1.1\r\nHost: h"));

  TEST_ASSERT_EQ_INT(0, static_cast<int>(head_length("GET / HTTP/1.1\r\n", 16)));
  const char full[] = "GET / HTTP/1.1\r\nHost: h\r\n\r\nBODY";
  TEST_ASSERT_EQ_INT(27, static_cast<int>(head_length(full, sizeof(full) - 1)));
  std::string out;
  TEST_ASSERT_TRUE(url_decode("a%2Fb+c", out, false) && out == "a/b+c");
  TEST_ASSERT_TRUE(url_decode("a+c%41", out, true) && out == "a cA");
  TEST_ASSERT_TRUE(!url_decode("%", out, false));
  TEST_ASSERT_TRUE(!url_decode("%a", out, false));
  return 0;
}

int test_serialize() {
  Response res;
  res.status = 201;
  res.headers.emplace_back("X-Ok", "1");
  res.headers.emplace_back("X-Bad", "a\r\nSet-Cookie: evil=1");
  res.headers.emplace_back("Bad\r\nName", "1");
  const std::string head = serialize_head(res, 5, true);
  TEST_ASSERT_TRUE(head.rfind("HTTP/1.1 201 Created\r\n", 0) == 0);
  TEST_ASSERT_TRUE(head.find("X-Ok: 1\r\n") != std::string::npos);
  TEST_ASSERT_TRUE(head.find("evil") == std::string::npos);
  TEST_ASSERT_TRUE(head.find("Bad") == std::string::npos);
  TEST_ASSERT_TRUE(head.find("Content-Length: 5\r\n") != std::string::npos);
  TEST_ASSERT_TRUE(head.find("Cache-Control: no-store\r\n") != std::string::npos);
  TEST_ASSERT_TRUE(head.find("Connection: keep-alive\r\n\r\n") != std::string::npos);
  TEST_ASSERT_TRUE(serialize_head(res, -1, false).find("Content-Length") == std::string::npos);

  fail(res, 404, "not_found", "No \"such\" thing");
  TEST_ASSERT_STREQ("{\"error\":{\"code\":\"not_found\",\"message\":\"No \\\"such\\\" thing\"}}",
                    res.body.c_str());
  ok(res, nullptr);
  TEST_ASSERT_STREQ("{\"data\":null}", res.body.c_str());
  TEST_ASSERT_EQ_INT(200, res.status);
  return 0;
}

int test_router() {
  Router r;
  int hit = 0;
  r.add(Method::Get, "/api/v1/payloads/{id}", Authed, [&](Request &, Response &) { hit = 1; });
  r.add(Method::Put, "/api/v1/payloads/order", Mutating, [&](Request &, Response &) { hit = 2; });
  r.add(Method::Get, "/api/v1/payloads/order", Public, [&](Request &, Response &) { hit = 3; });
  r.add(Method::Post, "/api/v1/payloads/{id}/run", Dangerous, [&](Request &, Response &) { hit = 4; });
  r.add(Method::Get, "/api/v1/catalog/{source}/{item}", Public, nullptr);

  const Route *route = nullptr;
  std::map<std::string, std::string> params;
  std::string allow;
  Request req;
  Response res;
  TEST_ASSERT_TRUE(r.match(Method::Get, "/api/v1/payloads/order", &route, params, allow) ==
                   Router::Match::Found);
  route->handler(req, res);
  TEST_ASSERT_EQ_INT(3, hit); /* literal beats {id} */
  TEST_ASSERT_TRUE(r.match(Method::Get, "/api/v1/payloads/a%2Fb%20c", &route, params, allow) ==
                   Router::Match::Found);
  TEST_ASSERT_STREQ("a/b c", params["id"].c_str());
  TEST_ASSERT_TRUE(r.match(Method::Head, "/api/v1/payloads/x", &route, params, allow) ==
                   Router::Match::Found);
  TEST_ASSERT_TRUE(route->method == Method::Get);
  TEST_ASSERT_TRUE(r.match(Method::Post, "/api/v1/payloads/x/run", &route, params, allow) ==
                   Router::Match::Found);
  TEST_ASSERT_STREQ("x", params["id"].c_str());
  TEST_ASSERT_TRUE(route->guards == Dangerous);
  TEST_ASSERT_TRUE(r.match(Method::Delete, "/api/v1/payloads/order", &route, params, allow) ==
                   Router::Match::WrongMethod);
  TEST_ASSERT_TRUE(allow.find("GET") != std::string::npos);
  TEST_ASSERT_TRUE(allow.find("PUT") != std::string::npos);
  TEST_ASSERT_TRUE(allow.find("HEAD") != std::string::npos);
  TEST_ASSERT_TRUE(r.match(Method::Get, "/api/v1/payloads/", &route, params, allow) ==
                   Router::Match::NotFound);
  TEST_ASSERT_TRUE(r.match(Method::Get, "/api/v1/payloads", &route, params, allow) ==
                   Router::Match::NotFound);
  TEST_ASSERT_TRUE(r.match(Method::Get, "/api/v1/payloads/x/run/y", &route, params, allow) ==
                   Router::Match::NotFound);
  TEST_ASSERT_TRUE(r.match(Method::Get, "/api/v1/catalog/s/i", &route, params, allow) ==
                   Router::Match::Found);
  TEST_ASSERT_STREQ("s", params["source"].c_str());
  TEST_ASSERT_STREQ("i", params["item"].c_str());
  TEST_ASSERT_TRUE(r.match(Method::Get, "/api/v1/catalog/%zz/i", &route, params, allow) ==
                   Router::Match::NotFound);
  return 0;
}

int test_sessions() {
  TEST_ASSERT_STREQ("1234", valid_pin("1234").c_str());
  TEST_ASSERT_STREQ("", valid_pin("123").c_str());
  TEST_ASSERT_STREQ("", valid_pin("123456789").c_str());
  TEST_ASSERT_STREQ("", valid_pin("12a4").c_str());

  SessionTable t;
  std::string token;
  int retry = 0;
  bool approved = true;
  int left = -1;
  TEST_ASSERT_TRUE(!t.pin_set());
  TEST_ASSERT_TRUE(t.login("", 1000, token, retry) == SessionTable::Login::Ok);
  TEST_ASSERT_EQ_INT(32, static_cast<int>(token.size()));
  TEST_ASSERT_TRUE(t.lookup(token, 1000, approved, left) && !approved && left == 0);
  t.approve(token, 600, 1000);
  TEST_ASSERT_TRUE(t.lookup(token, 1100, approved, left) && approved && left == 500);
  TEST_ASSERT_TRUE(t.lookup(token, 1600, approved, left) && !approved);
  TEST_ASSERT_TRUE(!t.lookup(token.substr(0, 31) + "x", 1000, approved, left));
  TEST_ASSERT_TRUE(!t.lookup("", 1000, approved, left));

  t.set_pin("12x"); /* invalid = no PIN: unchanged, the session stays */
  TEST_ASSERT_TRUE(!t.pin_set() && t.lookup(token, 1000, approved, left));
  t.set_pin("2468");
  TEST_ASSERT_TRUE(t.pin_set());
  TEST_ASSERT_TRUE(!t.lookup(token, 1000, approved, left)); /* new PIN: logged out */

  time_t now = 2000;
  for (int i = 0; i < SessionTable::kMaxFails - 1; ++i)
    TEST_ASSERT_TRUE(t.login("1111", now, token, retry) == SessionTable::Login::Wrong);
  TEST_ASSERT_TRUE(t.login("1111", now, token, retry) == SessionTable::Login::Locked);
  TEST_ASSERT_EQ_INT(30, retry);
  TEST_ASSERT_TRUE(t.login("2468", now + 10, token, retry) == SessionTable::Login::Locked);
  TEST_ASSERT_EQ_INT(20, retry);
  now += 30;
  for (int i = 0; i < SessionTable::kMaxFails - 1; ++i)
    TEST_ASSERT_TRUE(t.login("1", now, token, retry) == SessionTable::Login::Wrong);
  TEST_ASSERT_TRUE(t.login("1", now, token, retry) == SessionTable::Login::Locked);
  TEST_ASSERT_EQ_INT(60, retry); /* doubles */
  for (int lock = 0; lock < 4; ++lock) {
    now += 400;
    for (int i = 0; i < SessionTable::kMaxFails; ++i)
      t.login("1", now, token, retry);
  }
  TEST_ASSERT_EQ_INT(300, retry); /* capped */
  now += 400;
  TEST_ASSERT_TRUE(t.login("2468", now, token, retry) == SessionTable::Login::Ok);
  const std::string first = token;
  TEST_ASSERT_TRUE(t.lookup(first, now, approved, left));
  t.logout(first, now);
  TEST_ASSERT_TRUE(!t.lookup(first, now, approved, left));

  /* the 17th session replaces the oldest */
  TEST_ASSERT_TRUE(t.login("2468", now, token, retry) == SessionTable::Login::Ok);
  const std::string oldest = token;
  for (int i = 0; i < SessionTable::kMaxSessions; ++i)
    t.login("2468", now, token, retry);
  TEST_ASSERT_TRUE(!t.lookup(oldest, now, approved, left));
  TEST_ASSERT_TRUE(t.lookup(token, now, approved, left));
  TEST_ASSERT_TRUE(!t.lookup(token, now + SessionTable::kSessionSec, approved, left));
  return 0;
}

int test_rate_limit() {
  RateLimiter rl(3, 60);
  int retry = 0;
  for (int i = 0; i < 3; ++i)
    TEST_ASSERT_TRUE(rl.allow("10.0.0.1", 100, retry));
  TEST_ASSERT_TRUE(!rl.allow("10.0.0.1", 110, retry));
  TEST_ASSERT_EQ_INT(50, retry);
  TEST_ASSERT_TRUE(rl.allow("10.0.0.2", 110, retry));
  TEST_ASSERT_TRUE(rl.allow("10.0.0.1", 160, retry)); /* new window */
  for (int i = 0; i < 40; ++i) /* table churn never crashes or blocks a new IP */
    TEST_ASSERT_TRUE(rl.allow("10.1.0." + std::to_string(i), 200, retry));
  return 0;
}

int test_security() {
  for (const char *h : {"192.168.0.5", "192.168.0.5:5055", "localhost:8080", "ps5", "ps5.local",
                        "PS5.LAN", "a.home.arpa", "box.internal", "[::1]:80", "x.localhost", ""})
    if (!host_allowed(h))
      return onion_test_fail(__FILE__, __LINE__, "host %s refused", h);
  for (const char *h : {"evil.com", "evil.com:5055", "192.168.0.5.evil.com", "1.2.3", "a b",
                        "ps5.local:abc", "ps5:", "ps5:123456", "local"})
    if (host_allowed(h) != (std::string(h) == "local"))
      return onion_test_fail(__FILE__, __LINE__, "host %s wrong", h);
  TEST_ASSERT_TRUE(origin_matches("http://192.168.0.5:5055", "192.168.0.5:5055"));
  TEST_ASSERT_TRUE(origin_matches("HTTP://PS5.local", "ps5.local"));
  TEST_ASSERT_TRUE(!origin_matches("http://evil.com", "192.168.0.5:5055"));
  TEST_ASSERT_TRUE(!origin_matches("null", "h"));
  TEST_ASSERT_TRUE(!origin_matches("https://h", "h"));

  Request r;
  const char *code = "";
  r.headers["host"] = "192.168.0.5:5055";
  r.method = Method::Get;
  TEST_ASSERT_EQ_INT(0, check_guards(r, Public, true, &code));
  TEST_ASSERT_EQ_INT(401, check_guards(r, Authed, true, &code));
  TEST_ASSERT_STREQ("unauthorized", code);
  TEST_ASSERT_EQ_INT(0, check_guards(r, Authed, false, &code));
  r.method = Method::Post; /* any write needs X-AK, guard or not */
  TEST_ASSERT_EQ_INT(403, check_guards(r, Public, false, &code));
  TEST_ASSERT_STREQ("forbidden", code);
  r.headers["x-ak"] = "1";
  TEST_ASSERT_EQ_INT(0, check_guards(r, Public, false, &code));
  r.headers["origin"] = "http://evil.com";
  TEST_ASSERT_EQ_INT(403, check_guards(r, Mutating, false, &code));
  r.headers["origin"] = "http://192.168.0.5:5055";
  TEST_ASSERT_EQ_INT(0, check_guards(r, Mutating, false, &code));
  TEST_ASSERT_EQ_INT(403, check_guards(r, Dangerous, false, &code));
  TEST_ASSERT_STREQ("approval_required", code);
  r.approved = true;
  TEST_ASSERT_EQ_INT(0, check_guards(r, Dangerous, false, &code));
  r.approved = false;
  TEST_ASSERT_EQ_INT(401, check_guards(r, Dangerous, true, &code)); /* PIN: authed needed */
  r.authed = true;
  TEST_ASSERT_EQ_INT(0, check_guards(r, Dangerous, true, &code));
  r.method = Method::Get;
  r.headers.erase("x-ak");
  TEST_ASSERT_EQ_INT(403, check_guards(r, Mutating, true, &code)); /* flagged GET */
  r.headers["host"] = "rebind.evil.com";
  TEST_ASSERT_EQ_INT(403, check_guards(r, Public, true, &code));
  TEST_ASSERT_STREQ("forbidden_host", code);
  /* a GET fired by another site's page (img/EventSource) */
  r.headers["host"] = "192.168.0.5:5055";
  r.headers["sec-fetch-site"] = "cross-site";
  TEST_ASSERT_EQ_INT(403, check_guards(r, Authed, false, &code));
  TEST_ASSERT_STREQ("forbidden", code);
  for (const char *site : {"same-origin", "same-site", "none"}) {
    r.headers["sec-fetch-site"] = site;
    TEST_ASSERT_EQ_INT(0, check_guards(r, Authed, false, &code));
  }
  return 0;
}

int test_static() {
  TEST_ASSERT_STREQ("index.html", site_find(kSiteFiles, "/")->name);
  TEST_ASSERT_STREQ("css/app.css", site_find(kSiteFiles, "/css/app.css")->name);
  TEST_ASSERT_STREQ("fonts/a b.woff2", site_find(kSiteFiles, "/fonts/a b.woff2")->name);
  TEST_ASSERT_TRUE(!site_find(kSiteFiles, "/app.css"));
  TEST_ASSERT_TRUE(!site_find(kSiteFiles, "/css/"));
  TEST_ASSERT_TRUE(!site_find(kSiteFiles, "css/app.css"));
  TEST_ASSERT_TRUE(!site_find(kSiteFiles, "//css/app.css"));
  TEST_ASSERT_STREQ("text/css; charset=utf-8", mime_of("css/app.css"));
  TEST_ASSERT_STREQ("text/javascript; charset=utf-8", mime_of("js/ui/x.JS"));
  TEST_ASSERT_STREQ("application/octet-stream", mime_of("a.dir/noext"));
  TEST_ASSERT_STREQ("no-cache", cache_of("index.html"));
  TEST_ASSERT_STREQ("no-cache", cache_of("js/app.js"));
  TEST_ASSERT_STREQ("public, max-age=86400", cache_of("fonts/x.woff2"));
  TEST_ASSERT_STREQ("public, max-age=86400", cache_of("icons/i.png"));
  TEST_ASSERT_STREQ("no-cache", cache_of("i18n/pl-PL.json"));
  TEST_ASSERT_STREQ("application/json", mime_of("i18n/pl-PL.json"));

  Request req;
  Response res;
  req.path = "/fonts/a%20b.woff2";
  TEST_ASSERT_TRUE(serve_static(req, res));
  TEST_ASSERT_EQ_INT(200, res.status);
  TEST_ASSERT_STREQ("wOF2", res.body.c_str());
  TEST_ASSERT_STREQ("font/woff2", res.content_type.c_str());
  std::string etag;
  for (const auto &h : res.headers)
    if (h.first == "ETag")
      etag = h.second;
  TEST_ASSERT_TRUE(etag.size() == 18);
  Response again;
  req.headers["if-none-match"] = etag;
  TEST_ASSERT_TRUE(serve_static(req, again));
  TEST_ASSERT_EQ_INT(304, again.status);
  TEST_ASSERT_TRUE(again.body.empty());
  req.path = "/missing.js";
  TEST_ASSERT_TRUE(!serve_static(req, again));
  const unsigned loads = site_page_loads();
  req.path = "/";
  req.headers.clear();
  TEST_ASSERT_TRUE(serve_static(req, again));
  TEST_ASSERT_EQ_INT(static_cast<int>(loads + 1), static_cast<int>(site_page_loads()));
  return 0;
}

int test_sse_ring() {
  EventRing ring;
  uint64_t cursor = ring.head();
  std::vector<std::string> out;
  ring.publish("a");
  ring.publish("b");
  TEST_ASSERT_TRUE(ring.since(cursor, out));
  TEST_ASSERT_EQ_INT(2, static_cast<int>(out.size()));
  TEST_ASSERT_STREQ("b", out[1].c_str());
  TEST_ASSERT_TRUE(ring.since(cursor, out) && out.empty());
  for (int i = 0; i < EventRing::kSize; ++i)
    ring.publish(std::to_string(i));
  TEST_ASSERT_TRUE(ring.since(cursor, out)); /* exactly the ring size still fits */
  TEST_ASSERT_EQ_INT(EventRing::kSize, static_cast<int>(out.size()));
  TEST_ASSERT_STREQ("0", out[0].c_str());
  for (int i = 0; i < EventRing::kSize + 1; ++i)
    ring.publish("x");
  TEST_ASSERT_TRUE(!ring.since(cursor, out)); /* fell behind: resync */
  TEST_ASSERT_TRUE(cursor == ring.head());

  const std::string one = sse_frame("changed", "{\"gen\":1}");
  const std::string two = sse_frame("x\ny", "a\nb");
  TEST_ASSERT_STREQ("event: changed\ndata: {\"gen\":1}\n\n", one.c_str());
  TEST_ASSERT_STREQ("event: xy\ndata: a\ndata: b\n\n", two.c_str());
  return 0;
}

/* ---- loopback server ----------------------------------------------------- */

int dial(int port) {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(static_cast<uint16_t>(port));
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)) != 0) {
    close(fd);
    return -1;
  }
  const timeval tv{5, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  return fd;
}

void send_str(int fd, const std::string &s) {
  for (size_t at = 0; at < s.size();) {
#ifdef MSG_NOSIGNAL
    const ssize_t n = send(fd, s.data() + at, s.size() - at, MSG_NOSIGNAL); /* a reset must fail, not kill */
#else
    const ssize_t n = send(fd, s.data() + at, s.size() - at, 0);
#endif
    if (n <= 0)
      return;
    at += static_cast<size_t>(n);
  }
}

/* One response: head + Content-Length body; "" on EOF/timeout. */
std::string read_response(int fd) {
  std::string buf;
  char chunk[4096];
  size_t want = 0;
  while (true) {
    const size_t end = buf.find("\r\n\r\n");
    if (end != std::string::npos && !want) {
      const size_t cl = buf.find("Content-Length: ");
      want = end + 4 + (cl != std::string::npos && cl < end ? std::strtoul(buf.c_str() + cl + 16, nullptr, 10) : 0);
    }
    if (want && buf.size() >= want)
      return buf.substr(0, want);
    const ssize_t n = recv(fd, chunk, sizeof(chunk), 0);
    if (n <= 0)
      return buf;
    buf.append(chunk, static_cast<size_t>(n));
  }
}

int status_of(const std::string &resp) {
  return resp.size() > 12 ? std::atoi(resp.c_str() + 9) : 0;
}

long long uploaded_bytes = 0;

void add_test_routes() {
  static bool done = false;
  if (done)
    return;
  done = true;
  route(Method::Get, "/t/echo/{id}", Public, [](Request &req, Response &res) {
    res.content_type = "text/plain";
    res.body = req.params["id"] + "|" + req.client_ip;
  });
  route(Method::Post, "/t/json", Mutating, [](Request &req, Response &res) {
    res.content_type = "text/plain";
    res.body = "len=" + std::to_string(req.body.size());
  });
  route(Method::Post, "/t/upload", Mutating | Streamed, [](Request &req, Response &res) {
    char buf[8192];
    size_t got = 0;
    long long total = 0;
    while (read_body(req, buf, sizeof(buf), &got) && got)
      total += static_cast<long long>(got);
    uploaded_bytes = total;
    res.content_type = "text/plain";
    res.body = std::to_string(total);
  });
  route(Method::Post, "/t/refuse", Mutating | Streamed, [](Request &, Response &res) {
    fail(res, 409, "exists", "refused before reading");
  });
  route(Method::Post, "/t/large", Mutating | Streamed | Large | Empty, [](Request &, Response &res) {
    fail(res, 409, "exists", "refused before reading");
  });
  route(Method::Get, "/api/v1/events", Authed, sse_handler);
  route(Method::Post, "/t/danger", Dangerous, [](Request &, Response &res) {
    res.content_type = "text/plain";
    res.body = "ran";
  });
}

int start_server(int &port) {
  for (int i = 0; i < 20; ++i) {
    port = 20000 + static_cast<int>((getpid() * 7 + i * 131) % 20000);
    if (server_start(port) == 0)
      return 0;
  }
  return -1;
}

int test_server() {
  add_test_routes();
  int port = 0;
  TEST_ASSERT_EQ_INT(0, start_server(port));

  /* keep-alive: two requests, one socket; pipelined third */
  int fd = dial(port);
  TEST_ASSERT_TRUE(fd >= 0);
  send_str(fd, "GET /t/echo/a%2Fb HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
  std::string r = read_response(fd);
  TEST_ASSERT_EQ_INT(200, status_of(r));
  TEST_ASSERT_TRUE(r.find("Connection: keep-alive") != std::string::npos);
  TEST_ASSERT_TRUE(r.find("\r\n\r\na/b|127.0.0.1") != std::string::npos);
  send_str(fd, "POST /t/json HTTP/1.1\r\nHost: 127.0.0.1\r\nX-AK: 1\r\nContent-Length: 5\r\n\r\nhello"
               "GET /css/app.css HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
  r = read_response(fd);
  TEST_ASSERT_EQ_INT(200, status_of(r));
  TEST_ASSERT_TRUE(r.find("len=5") != std::string::npos);
  r = read_response(fd);
  TEST_ASSERT_EQ_INT(200, status_of(r));
  TEST_ASSERT_TRUE(r.find("body{}") != std::string::npos);
  /* HEAD: same headers, no body */
  send_str(fd, "HEAD /t/echo/x HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
  char tail[512];
  const ssize_t got = recv(fd, tail, sizeof(tail) - 1, 0);
  TEST_ASSERT_TRUE(got > 0);
  tail[got] = '\0';
  TEST_ASSERT_TRUE(std::strstr(tail, "Content-Length: 11") != nullptr);
  TEST_ASSERT_TRUE(std::strstr(tail, "x|127") == nullptr);
  /* errors */
  send_str(fd, "DELETE /t/json HTTP/1.1\r\nHost: 127.0.0.1\r\nX-AK: 1\r\n\r\n");
  r = read_response(fd);
  TEST_ASSERT_EQ_INT(405, status_of(r));
  TEST_ASSERT_TRUE(r.find("Allow: POST") != std::string::npos);
  send_str(fd, "GET /api/nothing HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
  r = read_response(fd);
  TEST_ASSERT_EQ_INT(404, status_of(r));
  TEST_ASSERT_TRUE(r.find("\"code\":\"not_found\"") != std::string::npos);
  send_str(fd, "POST /t/json HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 2\r\n\r\nhi");
  r = read_response(fd);
  TEST_ASSERT_EQ_INT(403, status_of(r)); /* no X-AK; connection closes */
  TEST_ASSERT_TRUE(read_response(fd).empty());
  close(fd);

  /* a Streamed body over 64 MiB: 413, unless the route takes Large ones */
  fd = dial(port);
  send_str(fd, "POST /t/refuse HTTP/1.1\r\nHost: h\r\nX-AK: 1\r\nContent-Length: 107374182400\r\n\r\n");
  TEST_ASSERT_EQ_INT(413, status_of(read_response(fd)));
  close(fd);
  fd = dial(port);
  send_str(fd, "POST /t/large HTTP/1.1\r\nHost: h\r\nX-AK: 1\r\nContent-Length: 107374182400\r\n\r\n");
  TEST_ASSERT_EQ_INT(409, status_of(read_response(fd)));
  close(fd);
  /* an Empty route takes "Content-Length: 0" (an empty file), not a missing length */
  fd = dial(port);
  send_str(fd, "POST /t/large HTTP/1.1\r\nHost: h\r\nX-AK: 1\r\nContent-Length: 0\r\n\r\n");
  TEST_ASSERT_EQ_INT(409, status_of(read_response(fd)));
  send_str(fd, "POST /t/large HTTP/1.1\r\nHost: h\r\nX-AK: 1\r\n\r\n");
  TEST_ASSERT_EQ_INT(411, status_of(read_response(fd)));
  close(fd);

  /* oversized head, too large JSON, garbage */
  fd = dial(port);
  send_str(fd, "GET / HTTP/1.1\r\nHost: h\r\nX: " + std::string(9000, 'a'));
  TEST_ASSERT_EQ_INT(431, status_of(read_response(fd)));
  close(fd);
  fd = dial(port);
  send_str(fd, "POST /t/json HTTP/1.1\r\nHost: h\r\nX-AK: 1\r\nContent-Length: 70000\r\n\r\n");
  TEST_ASSERT_EQ_INT(413, status_of(read_response(fd)));
  close(fd);
  fd = dial(port);
  send_str(fd, std::string("\x16\x03\x01\x02\x00\x01\x00\x01\xfc\x03\x03\r\n\r\n", 15));
  TEST_ASSERT_EQ_INT(400, status_of(read_response(fd)));
  close(fd);
  fd = dial(port);
  send_str(fd, "GET / HTTP/1.1\r\nHost: evil.com\r\n\r\n"); /* static: no Host check */
  TEST_ASSERT_EQ_INT(200, status_of(read_response(fd)));
  send_str(fd, "GET /t/echo/x HTTP/1.1\r\nHost: evil.com\r\n\r\n");
  TEST_ASSERT_EQ_INT(403, status_of(read_response(fd)));
  close(fd);

  /* streamed upload: 1 MiB with Expect: 100-continue, then keep-alive */
  fd = dial(port);
  const size_t size = 1 << 20;
  send_str(fd, "POST /t/upload HTTP/1.1\r\nHost: h\r\nX-AK: 1\r\nExpect: 100-continue\r\n"
               "Content-Length: " + std::to_string(size) + "\r\n\r\n");
  char cont[64];
  const ssize_t cn = recv(fd, cont, sizeof(cont) - 1, 0);
  TEST_ASSERT_TRUE(cn > 0);
  cont[cn] = '\0';
  TEST_ASSERT_TRUE(std::strncmp(cont, "HTTP/1.1 100 Continue\r\n\r\n", 25) == 0);
  send_str(fd, std::string(size, 'z'));
  r = read_response(fd);
  TEST_ASSERT_EQ_INT(200, status_of(r));
  TEST_ASSERT_TRUE(r.find("\r\n\r\n1048576") != std::string::npos);
  TEST_ASSERT_TRUE(uploaded_bytes == static_cast<long long>(size));
  send_str(fd, "POST /t/upload HTTP/1.1\r\nHost: h\r\nX-AK: 1\r\n\r\n");
  TEST_ASSERT_EQ_INT(411, status_of(read_response(fd)));
  close(fd);

  /* an answer before the body is read (409 exists) must still arrive, not a
     reset: browsers send the whole body without Expect */
  for (int round = 0; round < 3; ++round) {
    fd = dial(port);
    const size_t body = 2u << 20;
    std::thread writer([fd, body] {
      send_str(fd, "POST /t/refuse HTTP/1.1\r\nHost: h\r\nX-AK: 1\r\nContent-Length: " +
                       std::to_string(body) + "\r\n\r\n" + std::string(body, 'z'));
    });
    usleep(200 * 1000); /* let the server answer and close while we still send */
    r = read_response(fd);
    writer.join();
    TEST_ASSERT_EQ_INT(409, status_of(r));
    close(fd);
  }

  /* Access without approval: Dangerous runs without a TV approval, but a
     PIN still needs its session */
  const std::string danger = "POST /t/danger HTTP/1.1\r\nHost: h\r\nX-AK: 1\r\n\r\n";
  fd = dial(port);
  send_str(fd, danger);
  r = read_response(fd);
  TEST_ASSERT_EQ_INT(403, status_of(r));
  TEST_ASSERT_TRUE(r.find("approval_required") != std::string::npos);
  close(fd);
  sessions().set_trust_all(true);
  fd = dial(port);
  send_str(fd, danger);
  TEST_ASSERT_EQ_INT(200, status_of(read_response(fd)));
  sessions().set_pin("1234");
  send_str(fd, danger);
  TEST_ASSERT_EQ_INT(401, status_of(read_response(fd)));
  close(fd);
  sessions().set_pin("");
  sessions().set_trust_all(false);

  /* SSE: ready, a broadcast, then a resync after overflow */
  fd = dial(port);
  send_str(fd, "GET /api/v1/events HTTP/1.1\r\nHost: h\r\n\r\n");
  std::string sse;
  while (sse.find("event: ready") == std::string::npos) {
    char b[1024];
    const ssize_t n = recv(fd, b, sizeof(b), 0);
    TEST_ASSERT_TRUE(n > 0);
    sse.append(b, static_cast<size_t>(n));
  }
  TEST_ASSERT_TRUE(sse.find("text/event-stream") != std::string::npos);
  TEST_ASSERT_TRUE(sse.find("Content-Length") == std::string::npos);
  sse_broadcast("changed", "{\"gen\":7}");
  sse.clear();
  while (sse.find("data: {\"gen\":7}") == std::string::npos) {
    char b[1024];
    const ssize_t n = recv(fd, b, sizeof(b), 0);
    TEST_ASSERT_TRUE(n > 0);
    sse.append(b, static_cast<size_t>(n));
  }

  /* connection cap: 8 total (the SSE one counts), the 9th gets 503 */
  int idle[kMaxConns];
  for (int i = 0; i < kMaxConns - 1; ++i) {
    idle[i] = dial(port);
    send_str(idle[i], "GET /t/echo/" + std::to_string(i) + " HTTP/1.1\r\nHost: h\r\n\r\n");
    TEST_ASSERT_EQ_INT(200, status_of(read_response(idle[i]))); /* registered and kept alive */
  }
  const int extra = dial(port);
  r = read_response(extra);
  TEST_ASSERT_EQ_INT(503, status_of(r));
  TEST_ASSERT_TRUE(r.find("server_busy") != std::string::npos);
  close(extra);

  /* stop wakes everything at once, also the SSE stream and idle keep-alives */
  const auto t0 = std::chrono::steady_clock::now();
  TEST_ASSERT_TRUE(server_stop());
  char b[256];
  while (recv(fd, b, sizeof(b), 0) > 0) {
  }
  for (int i = 0; i < kMaxConns - 1; ++i) {
    TEST_ASSERT_TRUE(recv(idle[i], b, sizeof(b), 0) <= 0);
    close(idle[i]);
  }
  close(fd);
  TEST_ASSERT_TRUE(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3));
  TEST_ASSERT_TRUE(dial(port) < 0);

  /* restart on the same port works once the threads let go */
  for (int i = 0; i < 40 && server_start(port) != 0; ++i)
    usleep(50 * 1000);
  fd = dial(port);
  TEST_ASSERT_TRUE(fd >= 0);
  send_str(fd, "GET /t/echo/again HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n");
  r = read_response(fd);
  TEST_ASSERT_EQ_INT(200, status_of(r));
  TEST_ASSERT_TRUE(r.find("Connection: close") != std::string::npos);
  close(fd);
  TEST_ASSERT_TRUE(server_stop());
  return 0;
}

/* The listening socket of this process on `port`, -1 when there is none. */
int listener_fd(int port) {
  for (int fd = 3; fd < 256; ++fd) {
    int on = 0;
    socklen_t len = sizeof(on);
    sockaddr_in a{};
    socklen_t alen = sizeof(a);
    if (getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &on, &len) == 0 && on &&
        getsockname(fd, reinterpret_cast<sockaddr *>(&a), &alen) == 0 &&
        ntohs(a.sin_port) == port)
      return fd;
  }
  return -1;
}

/* Rest mode breaks the listening socket: the server must open a new one by
   itself, every time, and still stop cleanly. */
int test_relisten() {
  int port = 0;
  TEST_ASSERT_EQ_INT(0, start_server(port));
  for (int round = 0; round < 2; ++round) {
    const int ls = listener_fd(port);
    TEST_ASSERT_TRUE(ls >= 0);
    TEST_ASSERT_EQ_INT(0, shutdown(ls, SHUT_RDWR));
    bool back = false;
    for (int i = 0; i < 60 && !back; ++i) {
      usleep(50 * 1000);
      const int fd = dial(port);
      if (fd >= 0) {
        back = true;
        close(fd);
      }
    }
    TEST_ASSERT_TRUE(back);
  }
  TEST_ASSERT_TRUE(server_stop());
  TEST_ASSERT_TRUE(listener_fd(port) < 0);
  return 0;
}

} // namespace

extern "C" int test_connect_http_suite(void) {
  int failures = 0;
  failures += onion_test_run("connect_http_parse_ok", test_parse_ok);
  failures += onion_test_run("connect_http_parse_malformed", test_parse_malformed);
  failures += onion_test_run("connect_http_serialize", test_serialize);
  failures += onion_test_run("connect_http_router", test_router);
  failures += onion_test_run("connect_http_sessions", test_sessions);
  failures += onion_test_run("connect_http_rate_limit", test_rate_limit);
  failures += onion_test_run("connect_http_security", test_security);
  failures += onion_test_run("connect_http_static", test_static);
  failures += onion_test_run("connect_http_sse_ring", test_sse_ring);
  failures += onion_test_run("connect_http_server", test_server);
  failures += onion_test_run("connect_http_relisten", test_relisten);
  return failures;
}
