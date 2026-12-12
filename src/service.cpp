// HTTP service for the automatic hammer rig score book.
//
// Endpoints
//   GET  /healthz                 liveness probe
//   GET  /score                   read back the current score + its steady state
//   GET  /analysis                steady state of the current score
//   POST|PUT /score               submit a repeating score
//   POST|PATCH /score/strikes/N/speed   change the speed of one hammer
//
// Every mutation is executed atomically under one mutex: validate, solve the
// periodic steady state, then adopt-or-keep.  Each response carries a strictly
// increasing `sequence`, and `revision` increments only when a new score is
// adopted, so concurrent replies and the final score always agree with the
// serial order in which requests acquired the lock.
#include "hammer/physics.hpp"
#include "json.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using json::Value;

constexpr int kFineModes = 2048;
constexpr int kMinPeriodMs = 100;
constexpr int kMaxPeriodMs = 500;
constexpr int kMaxStrikes = 8;
constexpr double kMinSpeed = 0.1;
constexpr double kMaxSpeed = 2.0;

struct ApiError {
  int status;
  std::string message;
};

hammer::Score default_score() {
  hammer::Score s;
  s.period_ms = 202;
  s.strikes = {{0, 1.0}, {102, 1.0}};
  return s;
}

Value score_value(const hammer::Score& s) {
  Value o = Value::object();
  o.set("period_ms", Value::number(s.period_ms));
  Value arr = Value::array();
  for (const auto& st : s.strikes) {
    Value e = Value::object();
    e.set("time_ms", Value::number(st.time_ms));
    e.set("speed_mps", Value::number(st.speed_mps));
    arr.push(std::move(e));
  }
  o.set("strikes", std::move(arr));
  return o;
}

Value analysis_value(const hammer::Analysis& a) {
  Value o = Value::object();
  o.set("resolution_modes", Value::number(a.resolution_modes));
  o.set("missed_count", Value::number(a.missed_count));
  o.set("any_missed", Value::boolean(a.missed_count > 0));
  Value arr = Value::array();
  for (const auto& r : a.strikes) {
    Value e = Value::object();
    e.set("index", Value::number(r.index));
    e.set("time_ms", Value::number(r.time_ms));
    e.set("speed_mps", Value::number(r.speed_mps));
    e.set("contact_velocity_mps", Value::number(r.contact_velocity_mps));
    e.set("missed", Value::boolean(r.missed));
    arr.push(std::move(e));
  }
  o.set("strikes", std::move(arr));
  return o;
}

[[noreturn]] void bad_request(const std::string& msg) { throw ApiError{400, msg}; }

double require_number(const Value& v, const char* what) {
  if (!v.is_number()) bad_request(std::string(what) + " must be a number");
  const double d = v.as_number();
  if (!std::isfinite(d)) bad_request(std::string(what) + " must be finite");
  return d;
}

int require_int(const Value& v, const char* what) {
  const double d = require_number(v, what);
  if (d != std::floor(d)) bad_request(std::string(what) + " must be an integer");
  if (d < -2147483648.0 || d > 2147483647.0)
    bad_request(std::string(what) + " is out of range");
  return static_cast<int>(d);
}

const Value* first_of(const Value& root, std::initializer_list<const char*> keys) {
  for (const char* k : keys) {
    const Value* v = root.find(k);
    if (v) return v;
  }
  return nullptr;
}

hammer::Score parse_score(const Value& root) {
  if (!root.is_object()) bad_request("score body must be a JSON object");
  const Value* per = first_of(root, {"period_ms", "period"});
  if (!per) bad_request("missing period_ms");
  const int period = require_int(*per, "period_ms");
  if (period < kMinPeriodMs || period > kMaxPeriodMs)
    bad_request("period_ms must be in [100, 500]");

  const Value* strikes = first_of(root, {"strikes", "hammers", "beats"});
  if (!strikes || !strikes->is_array()) bad_request("missing strikes array");
  const auto& items = strikes->items();
  if (items.empty() || items.size() > static_cast<std::size_t>(kMaxStrikes))
    bad_request("strikes must contain 1..8 entries");

  hammer::Score s;
  s.period_ms = period;
  for (std::size_t i = 0; i < items.size(); ++i) {
    const Value& e = items[i];
    hammer::Strike st;
    if (e.is_array()) {
      // Compact form: [time_ms, speed_mps].
      if (e.items().size() != 2) bad_request("strike array must be [time_ms, speed]");
      st.time_ms = require_int(e.items()[0], "time_ms");
      st.speed_mps = require_number(e.items()[1], "speed_mps");
    } else {
      if (!e.is_object()) bad_request("each strike must be an object");
      const Value* t = first_of(e, {"time_ms", "time"});
      const Value* v = first_of(e, {"speed_mps", "speed", "velocity_mps"});
      if (!t) bad_request("strike is missing time_ms");
      if (!v) bad_request("strike is missing speed_mps");
      st.time_ms = require_int(*t, "time_ms");
      st.speed_mps = require_number(*v, "speed_mps");
    }
    if (st.time_ms < 0 || st.time_ms >= period)
      bad_request("time_ms must be an integer in [0, period_ms)");
    if (!(st.speed_mps >= kMinSpeed && st.speed_mps <= kMaxSpeed))
      bad_request("speed_mps must be in [0.1, 2.0]");
    s.strikes.push_back(st);
  }
  std::sort(s.strikes.begin(), s.strikes.end(),
            [](const hammer::Strike& a, const hammer::Strike& b) {
              return a.time_ms < b.time_ms;
            });
  for (std::size_t i = 1; i < s.strikes.size(); ++i)
    if (s.strikes[i].time_ms == s.strikes[i - 1].time_ms)
      bad_request("strike times must be distinct");
  return s;
}

struct RigState {
  std::mutex mu;
  hammer::Score current = default_score();
  hammer::Analysis current_analysis;
  long long revision = 0;
  long long sequence = 0;
  hammer::ModeBasis basis = hammer::make_basis(kFineModes);

  void init() { current_analysis = hammer::analyze(current, basis); }
};

Value mutation_response(RigState& st, long long seq, const hammer::Score& candidate,
                        const hammer::Analysis& cand_analysis, bool adopted) {
  Value o = Value::object();
  o.set("sequence", Value::number(static_cast<double>(seq)));
  o.set("adopted", Value::boolean(adopted));
  o.set("reason", Value::string(adopted ? "no_miss" : "miss_detected"));
  o.set("revision", Value::number(static_cast<double>(st.revision)));
  o.set("resolution_modes", Value::number(cand_analysis.resolution_modes));
  o.set("candidate", score_value(candidate));
  o.set("analysis", analysis_value(cand_analysis));
  o.set("missed", Value::boolean(cand_analysis.missed_count > 0));
  o.set("score", score_value(st.current));
  o.set("current_analysis", analysis_value(st.current_analysis));
  return o;
}

// Validates, solves and (if clean) adopts.  Caller must hold st.mu.
Value apply_candidate_locked(RigState& st, const hammer::Score& candidate) {
  const hammer::Analysis cand = hammer::analyze(candidate, st.basis);
  const bool adopted = cand.missed_count == 0;
  const long long seq = ++st.sequence;
  if (adopted) {
    st.current = candidate;
    st.current_analysis = cand;
    ++st.revision;
  }
  return mutation_response(st, seq, candidate, cand, adopted);
}

struct Request {
  std::string method;
  std::string target;
  std::string body;
};

struct Response {
  int status = 200;
  std::string body;
  std::string content_type = "application/json";
};

const char* status_text(int code) {
  switch (code) {
  case 200: return "OK";
  case 400: return "Bad Request";
  case 404: return "Not Found";
  case 405: return "Method Not Allowed";
  case 413: return "Payload Too Large";
  case 500: return "Internal Server Error";
  default: return "OK";
  }
}

bool read_request(int fd, Request& req, int& status) {
  status = 400;
  constexpr std::size_t kMaxHeader = 64 * 1024;
  constexpr std::size_t kMaxBody = 1024 * 1024;
  std::string buf;
  char tmp[4096];
  std::size_t header_end = std::string::npos;
  while (header_end == std::string::npos) {
    const ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
    if (n <= 0) return false;
    buf.append(tmp, static_cast<std::size_t>(n));
    if (buf.size() > kMaxHeader) return false;
    header_end = buf.find("\r\n\r\n");
  }
  const std::string head = buf.substr(0, header_end);
  std::size_t line_end = head.find("\r\n");
  const std::string first = head.substr(0, line_end);
  const std::size_t sp1 = first.find(' ');
  if (sp1 == std::string::npos) return false;
  const std::size_t sp2 = first.find(' ', sp1 + 1);
  if (sp2 == std::string::npos) return false;
  req.method = first.substr(0, sp1);
  req.target = first.substr(sp1 + 1, sp2 - sp1 - 1);

  std::size_t content_length = 0;
  std::size_t pos = (line_end == std::string::npos) ? head.size() : line_end + 2;
  while (pos < head.size()) {
    const std::size_t eol = head.find("\r\n", pos);
    const std::string line =
        head.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
    const std::size_t colon = line.find(':');
    if (colon != std::string::npos) {
      std::string name = line.substr(0, colon);
      std::transform(name.begin(), name.end(), name.begin(),
                     [](unsigned char c) { return std::tolower(c); });
      if (name == "content-length") {
        const std::string val = line.substr(colon + 1);
        char* end = nullptr;
        const unsigned long long v = std::strtoull(val.c_str(), &end, 10);
        if (end == val.c_str()) return false;
        if (v > kMaxBody) {
          status = 413;
          return false;
        }
        content_length = static_cast<std::size_t>(v);
      } else if (name == "transfer-encoding") {
        return false; // chunked bodies are not supported
      }
    }
    if (eol == std::string::npos) break;
    pos = eol + 2;
  }

  std::string body = buf.substr(header_end + 4);
  while (body.size() < content_length) {
    const ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
    if (n <= 0) return false;
    body.append(tmp, static_cast<std::size_t>(n));
    if (body.size() > kMaxBody) {
      status = 413;
      return false;
    }
  }
  body.resize(content_length);
  req.body = std::move(body);
  status = 200;
  return true;
}

void send_all(int fd, const char* data, std::size_t len) {
  std::size_t sent = 0;
  while (sent < len) {
    const ssize_t n = ::send(fd, data + sent, len - sent, MSG_NOSIGNAL);
    if (n <= 0) return;
    sent += static_cast<std::size_t>(n);
  }
}

void write_response(int fd, const Response& r) {
  std::string head = "HTTP/1.1 " + std::to_string(r.status) + " " +
                     status_text(r.status) + "\r\n";
  head += "Content-Type: " + r.content_type + "\r\n";
  head += "Content-Length: " + std::to_string(r.body.size()) + "\r\n";
  head += "Connection: close\r\n\r\n";
  send_all(fd, head.data(), head.size());
  send_all(fd, r.body.data(), r.body.size());
}

Value ok_value(bool ok) {
  Value v = Value::object();
  v.set("ok", Value::boolean(ok));
  return v;
}

Value error_value(const std::string& msg) {
  Value v = Value::object();
  v.set("error", Value::string(msg));
  return v;
}

std::string strip_query(const std::string& target, std::string& query) {
  const std::size_t q = target.find('?');
  if (q == std::string::npos) {
    query.clear();
    return target;
  }
  query = target.substr(q + 1);
  return target.substr(0, q);
}

Response route(RigState& st, const Request& req) {
  std::string query;
  const std::string path = strip_query(req.target, query);
  const bool is_post_like = req.method == "POST" || req.method == "PUT" ||
                            req.method == "PATCH";

  try {
    if (path == "/healthz") {
      if (req.method != "GET") return {405, error_value("use GET").dump()};
      Response r;
      r.body = ok_value(true).dump();
      return r;
    }
    if (path == "/") {
      Response r;
      Value v = Value::object();
      v.set("service", Value::string("hammer-rig-scorebook"));
      v.set("endpoints", Value::string(
                             "GET /score; GET /analysis; POST|PUT /score; "
                             "POST|PATCH /score/strikes/{index}/speed"));
      r.body = v.dump();
      return r;
    }
    if ((path == "/score" || path == "/analysis") && req.method == "GET") {
      // Both return the current score; /analysis is the alias that predates
      // the read-back endpoint and is kept for compatibility.
      std::lock_guard<std::mutex> lock(st.mu);
      Value o = Value::object();
      o.set("revision", Value::number(static_cast<double>(st.revision)));
      o.set("sequence", Value::number(static_cast<double>(st.sequence)));
      o.set("score", score_value(st.current));
      o.set("analysis", analysis_value(st.current_analysis));
      Response r;
      r.body = o.dump();
      return r;
    }
    if (path == "/score" && is_post_like) {
      if (req.method == "PATCH")
        return {405, error_value("use PUT or POST for a full score").dump()};
      Value root;
      try {
        root = json::parse(req.body);
      } catch (const json::ParseError& e) {
        bad_request(std::string("malformed JSON: ") + e.what());
      }
      const hammer::Score candidate = parse_score(root);
      std::lock_guard<std::mutex> lock(st.mu);
      Response r;
      r.body = apply_candidate_locked(st, candidate).dump();
      return r;
    }
    const std::string prefix = "/score/strikes/";
    if (path.rfind(prefix, 0) == 0 && is_post_like) {
      const std::string rest = path.substr(prefix.size());
      const std::string suffix = "/speed";
      if (rest.size() <= suffix.size() ||
          rest.compare(rest.size() - suffix.size(), suffix.size(), suffix) != 0)
        return {404, error_value("unknown path").dump()};
      const std::string idx_str = rest.substr(0, rest.size() - suffix.size());
      if (idx_str.empty() ||
          idx_str.find_first_not_of("0123456789") != std::string::npos)
        bad_request("strike index must be a non-negative integer");
      long long idx = 0;
      try {
        idx = std::stoll(idx_str);
      } catch (const std::out_of_range&) {
        bad_request("strike index is out of range");
      }

      Value root;
      try {
        root = json::parse(req.body);
      } catch (const json::ParseError& e) {
        bad_request(std::string("malformed JSON: ") + e.what());
      }
      if (!root.is_object()) bad_request("body must be a JSON object");
      const Value* v = first_of(root, {"speed_mps", "speed", "velocity_mps"});
      if (!v) bad_request("missing speed_mps");
      const double speed = require_number(*v, "speed_mps");
      if (!(speed >= kMinSpeed && speed <= kMaxSpeed))
        bad_request("speed_mps must be in [0.1, 2.0]");

      std::lock_guard<std::mutex> lock(st.mu);
      if (idx < 0 || idx >= static_cast<long long>(st.current.strikes.size()))
        bad_request("strike index out of range");
      hammer::Score candidate = st.current;
      candidate.strikes[static_cast<std::size_t>(idx)].speed_mps = speed;
      Response r;
      r.body = apply_candidate_locked(st, candidate).dump();
      return r;
    }
    if (path.rfind(prefix, 0) == 0 || path == "/score")
      return {405, error_value("method not allowed").dump()};
    return {404, error_value("not found").dump()};
  } catch (const ApiError& e) {
    return {e.status, error_value(e.message).dump()};
  } catch (const std::exception& e) {
    return {500, error_value(std::string("internal error: ") + e.what()).dump()};
  }
}

void handle_client(RigState& st, int fd) {
  // Bound how long a stalled client can hold a worker thread.
  timeval tv{};
  tv.tv_sec = 10;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  Request req;
  Response resp;
  int status = 400;
  if (!read_request(fd, req, status)) {
    resp.status = status;
    resp.body = error_value(status == 413 ? "request body too large"
                                          : "malformed HTTP request")
                    .dump();
  } else {
    resp = route(st, req);
  }
  write_response(fd, resp);
  ::close(fd);
}

} // namespace

// `--healthcheck` is used by the container health probe: connect to the local
// port and require GET /healthz to answer 200.  Exits 0/1 without starting the
// server.  (POSIX sockets only; no external tools needed in the image.)
static int run_healthcheck(int port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return 1;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(static_cast<uint16_t>(port));
  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
    ::close(fd);
    return 1;
  }
  const char req[] = "GET /healthz HTTP/1.0\r\nHost: localhost\r\n\r\n";
  send_all(fd, req, sizeof(req) - 1);
  char buf[256];
  const ssize_t n = ::recv(fd, buf, sizeof(buf) - 1, 0);
  ::close(fd);
  if (n <= 0) return 1;
  buf[n] = '\0';
  return std::strstr(buf, "200") ? 0 : 1;
}

int main(int argc, char** argv) {
  std::signal(SIGPIPE, SIG_IGN);
  const char* port_env = std::getenv("PORT");
  const int port = port_env ? std::atoi(port_env) : 8080;
  for (int i = 1; i < argc; ++i)
    if (std::strcmp(argv[i], "--healthcheck") == 0) return run_healthcheck(port);

  RigState st;
  st.init();

  const int srv = ::socket(AF_INET, SOCK_STREAM, 0);
  if (srv < 0) {
    std::perror("socket");
    return 1;
  }
  int one = 1;
  ::setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(static_cast<uint16_t>(port));
  if (::bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
    std::perror("bind");
    return 1;
  }
  if (::listen(srv, 128) < 0) {
    std::perror("listen");
    return 1;
  }
  std::fprintf(stderr, "hammer rig scorebook listening on :%d (modes=%d)\n", port,
               kFineModes);
  std::fflush(stderr);

  for (;;) {
    sockaddr_in peer{};
    socklen_t plen = sizeof(peer);
    const int fd = ::accept(srv, reinterpret_cast<sockaddr*>(&peer), &plen);
    if (fd < 0) {
      if (errno == EINTR) continue;
      std::perror("accept");
      continue;
    }
    std::thread(handle_client, std::ref(st), fd).detach();
  }
}
