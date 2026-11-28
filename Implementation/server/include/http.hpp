#pragma once
// ---------------------------------------------------------------------------
// A small HTTP/1.1 server: POSIX sockets, a fixed worker pool, and nothing else.
//
// Dependency-free on purpose. This has to build with the same one-line g++
// command as the rest of the project, on a lab machine, with no network. A
// project whose demonstration needs `npm install` to work at all has a second
// way to fail in front of an audience.
//
// What it does: parses a request line and headers, routes by method and path,
// reads a Content-Length body for POST (capped), serves static files with a
// traversal guard, and shuts down cleanly on SIGINT.
// What it does not do: keep-alive, chunked encoding, TLS, uploads. Nothing
// here needs them, and each would be a silent correctness trap if written
// badly.
// ---------------------------------------------------------------------------
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cctype>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <queue>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "json.hpp"

namespace http {

// --------------------------------------------------------------------------
// Request / response
// --------------------------------------------------------------------------
struct Request {
    std::string method;
    std::string path;
    std::map<std::string, std::string> query;
    std::map<std::string, std::string> headers;
    std::string body;        // POST only; exactly Content-Length bytes
    std::string id;          // echoed back, and printed in the access log

    std::string param(const std::string& key, const std::string& fallback = "") const {
        const auto it = query.find(key);
        return it == query.end() ? fallback : it->second;
    }

    /** Returns false when the value is present but not an integer. */
    bool int_param(const std::string& key, int fallback, int* out) const {
        const auto it = query.find(key);
        if (it == query.end() || it->second.empty()) { *out = fallback; return true; }
        try {
            size_t used = 0;
            const int v = std::stoi(it->second, &used);
            if (used != it->second.size()) return false;
            *out = v;
            return true;
        } catch (...) {
            return false;
        }
    }
};

struct Response {
    int status = 200;
    std::string content_type = "application/json; charset=utf-8";
    std::string body;
    std::map<std::string, std::string> headers;

    static Response json(const std::string& body, int status = 200) {
        Response r;
        r.status = status;
        r.body = body;
        return r;
    }
    static Response text(const std::string& body, int status = 200) {
        Response r;
        r.status = status;
        r.content_type = "text/plain; charset=utf-8";
        r.body = body;
        return r;
    }
};

inline const char* status_text(int code) {
    switch (code) {
        case 200: return "OK";
        case 204: return "No Content";
        case 400: return "Bad Request";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 408: return "Request Timeout";
        case 411: return "Length Required";
        case 413: return "Payload Too Large";
        case 415: return "Unsupported Media Type";
        case 500: return "Internal Server Error";
        case 503: return "Service Unavailable";
        default:  return "OK";
    }
}

// --------------------------------------------------------------------------
// Percent-decoding, so a query value can contain a space or a slash
// --------------------------------------------------------------------------
// '+' stands for a space only in a query string (form encoding). In a path it
// is an ordinary character, so a file named a+b.js must stay a+b.js.
inline std::string url_decode(const std::string& in, bool plus_is_space) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '+' && plus_is_space) {
            out += ' ';
        } else if (in[i] == '%' && i + 2 < in.size()) {
            const auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            const int hi = hex(in[i + 1]), lo = hex(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out += static_cast<char>(hi * 16 + lo);
                i += 2;
            } else {
                out += in[i];
            }
        } else {
            out += in[i];
        }
    }
    return out;
}

// --------------------------------------------------------------------------
// Static files
// --------------------------------------------------------------------------
inline std::string content_type_for(const std::string& path) {
    const auto dot = path.find_last_of('.');
    const std::string ext = dot == std::string::npos ? "" : path.substr(dot);
    if (ext == ".html") return "text/html; charset=utf-8";
    if (ext == ".js" || ext == ".mjs") return "text/javascript; charset=utf-8";
    if (ext == ".css")  return "text/css; charset=utf-8";
    if (ext == ".json" || ext == ".map") return "application/json; charset=utf-8";
    if (ext == ".svg")  return "image/svg+xml";
    if (ext == ".png")  return "image/png";
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".ico")  return "image/x-icon";
    if (ext == ".woff2") return "font/woff2";
    if (ext == ".woff")  return "font/woff";
    if (ext == ".txt")  return "text/plain; charset=utf-8";
    return "application/octet-stream";
}

/**
 * Resolves a URL path inside the web root, refusing anything that climbs out.
 * Rejecting ".." textually is not enough once percent-encoding exists, so the
 * check is done on the resolved path.
 */
inline bool resolve_static(const std::string& root, const std::string& url_path,
                           std::string* resolved) {
    if (root.empty()) return false;

    std::string rel = url_path;
    if (!rel.empty() && rel.front() == '/') rel.erase(0, 1);
    if (rel.empty()) rel = "index.html";

    const std::string candidate = root + "/" + rel;

    char real_root[4096], real_file[4096];
    if (!realpath(root.c_str(), real_root)) return false;
    if (!realpath(candidate.c_str(), real_file)) return false;

    const std::string r(real_root), f(real_file);
    if (f.size() < r.size() || f.compare(0, r.size(), r) != 0) return false;   // escaped the root
    if (f.size() > r.size() && f[r.size()] != '/') return false;               // sibling directory

    struct stat st {};
    if (stat(f.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;

    *resolved = f;
    return true;
}

inline bool read_file(const std::string& path, std::string* out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    *out = ss.str();
    return true;
}

// --------------------------------------------------------------------------
// The server
// --------------------------------------------------------------------------
using Handler = std::function<Response(const Request&)>;

class Server {
public:
    Server(std::string host, int port, size_t workers)
        : host_(std::move(host)), port_(port), workers_(workers ? workers : 4) {}

    void route(const std::string& path, Handler h) { routes_[path] = std::move(h); }

    /** A POST endpoint. The body is in Request::body, and must be application/json. */
    void route_post(const std::string& path, Handler h) { post_routes_[path] = std::move(h); }

    /** Files under this directory are served when no route matches. */
    void static_root(std::string dir) { static_root_ = std::move(dir); }

    /** Unmatched paths fall back to this file, so client-side routing works. */
    void spa_fallback(bool on) { spa_ = on; }

    void set_logger(std::function<void(const std::string&)> log) { log_ = std::move(log); }

    bool listen_and_serve() {
        listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listener_ < 0) return false;

        int yes = 1;
        ::setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

        sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(port_));
        addr.sin_addr.s_addr = (host_ == "0.0.0.0") ? htonl(INADDR_ANY) : htonl(INADDR_LOOPBACK);

        if (::bind(listener_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) return false;
        if (::listen(listener_, 64) < 0) return false;

        // A broken pipe on send() would otherwise kill the process when a
        // client disconnects mid-response.
        ::signal(SIGPIPE, SIG_IGN);

        for (size_t i = 0; i < workers_; ++i) threads_.emplace_back([this] { worker(); });

        while (running_.load()) {
            const int conn = ::accept(listener_, nullptr, nullptr);
            if (conn < 0) {
                if (!running_.load()) break;
                continue;
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                queue_.push(conn);
            }
            cv_.notify_one();
        }

        // Wake the workers from this thread, never from the signal handler.
        // Taking the lock first means no worker can be between checking
        // running_ and going to sleep, where it would miss this notify and
        // the join below would wait for ever.
        { std::lock_guard<std::mutex> lock(mutex_); }
        cv_.notify_all();
        for (auto& t : threads_) if (t.joinable()) t.join();
        if (listener_ >= 0) ::close(listener_);
        return true;
    }

    /**
     * Safe to call from a signal handler, so it does only two things that are:
     * a lock-free atomic store, and shutdown(), which makes accept() return.
     * listen_and_serve() then wakes the workers itself. A condition variable
     * must not be touched here: notify_all can take a lock the interrupted
     * thread already holds.
     */
    void stop() {
        running_.store(false);
        if (listener_ >= 0) ::shutdown(listener_, SHUT_RDWR);
    }

private:
    void worker() {
        for (;;) {
            int conn = -1;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this] { return !queue_.empty() || !running_.load(); });
                if (!running_.load() && queue_.empty()) return;
                conn = queue_.front();
                queue_.pop();
            }
            handle(conn);
            ::close(conn);
        }
    }

    void handle(int conn) {
        std::string head;
        char buf[8192];
        // A client must not hold a worker for long. A limit on each read is
        // not enough: one byte every four seconds never trips a five-second
        // read timeout, so a handful of such clients could occupy every
        // worker for ever. The whole request therefore has one deadline, and
        // each read waits at most for what is left of it.
        const auto deadline = std::chrono::steady_clock::now() + kRequestDeadline;
        const auto arm = [&]() {
            const auto left = std::chrono::duration_cast<std::chrono::microseconds>(
                deadline - std::chrono::steady_clock::now());
            if (left.count() <= 0) return false;
            timeval tv {};
            tv.tv_sec = static_cast<decltype(tv.tv_sec)>(left.count() / 1000000);
            tv.tv_usec = static_cast<decltype(tv.tv_usec)>(left.count() % 1000000);
            ::setsockopt(conn, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            return true;
        };
        const auto too_slow = [&](const Request& r) {
            reply(conn, r, error(408, "REQUEST_TIMEOUT", "the request took too long to arrive",
                                 r.id));
        };

        while (head.find("\r\n\r\n") == std::string::npos) {
            if (!arm()) {
                Request unread;
                unread.id = next_id();
                unread.method = "-";
                unread.path = "-";
                too_slow(unread);
                return;
            }
            const ssize_t n = ::recv(conn, buf, sizeof(buf), 0);
            // A read that timed out goes round again, where the deadline check
            // answers 408; a closed or broken connection just ends.
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            if (n <= 0) return;
            head.append(buf, static_cast<size_t>(n));
            if (head.size() > (1u << 20)) {
                // The request line may not even be complete; log what is known.
                Request unread;
                unread.id = next_id();
                unread.method = "-";
                unread.path = "-";
                reply(conn, unread, error(413, "HEADER_TOO_LARGE", "request header too large",
                                          unread.id));
                return;
            }
        }

        // The first read may already have pulled in the start of the body.
        const size_t split = head.find("\r\n\r\n");
        std::string body = head.substr(split + 4);
        head.erase(split + 4);

        Request req;
        req.id = next_id();

        std::istringstream stream(head);
        std::string line;
        std::getline(stream, line);
        {
            std::istringstream first(line);
            std::string target, version;
            first >> req.method >> target >> version;
            parse_target(target, &req);
        }
        while (std::getline(stream, line) && line != "\r") {
            const auto colon = line.find(':');
            if (colon == std::string::npos) continue;
            std::string k = line.substr(0, colon);
            std::string v = line.substr(colon + 1);
            while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.erase(0, 1);
            while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();
            for (auto& c : k) c = static_cast<char>(::tolower(c));
            req.headers[k] = v;
        }
        if (const auto it = req.headers.find("x-request-id");
            it != req.headers.end() && !it->second.empty() && it->second.size() <= 128) {
            req.id = it->second;
        }

        if (req.method == "POST") {
            if (req.headers.count("transfer-encoding")) {
                reply(conn, req, error(400, "BAD_REQUEST", "chunked request bodies are not supported", req.id));
                return;
            }
            const auto cl = req.headers.find("content-length");
            if (cl == req.headers.end()) {
                reply(conn, req, error(411, "LENGTH_REQUIRED", "POST needs a Content-Length header", req.id));
                return;
            }
            const std::string& len = cl->second;
            if (len.empty() || len.size() > 9 || len.find_first_not_of("0123456789") != std::string::npos) {
                reply(conn, req, error(400, "BAD_REQUEST", "Content-Length must be a whole number", req.id));
                return;
            }
            const size_t want = static_cast<size_t>(std::stoul(len));
            if (want > kMaxBody) {
                reply(conn, req, error(413, "PAYLOAD_TOO_LARGE", "request body is too large", req.id));
                return;
            }
            while (body.size() < want) {
                if (!arm()) { too_slow(req); return; }
                const ssize_t n = ::recv(conn, buf, sizeof(buf), 0);
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
                if (n <= 0) {
                    reply(conn, req, error(400, "BAD_REQUEST", "request body ended early", req.id));
                    return;
                }
                body.append(buf, static_cast<size_t>(n));
            }
            body.resize(want);   // anything past Content-Length is not part of this request
            req.body = std::move(body);
        }

        reply(conn, req, dispatch(req));
    }

    /**
     * Every response leaves through here, so every one is logged. Before,
     * only routed requests were: the refusals above (411, 413, a short body)
     * returned early and never reached the access log.
     */
    void reply(int conn, const Request& req, const Response& res) {
        // A HEAD response describes the GET response, Content-Length
        // included, but must not carry its body (RFC 9110, 9.3.2).
        send(conn, res, req.method == "HEAD");

        if (log_) {
            std::ostringstream l;
            l << printable(req.method) << ' ' << printable(req.path) << " -> " << res.status
              << ' ' << res.body.size() << "B id=" << printable(req.id);
            log_(l.str());
        }
    }

    /**
     * The path is percent-decoded and the id is the caller's own header, so
     * either could hold a newline: GET /x%0Aforged would otherwise write a
     * second, invented line into the access log. Control bytes are written
     * as \xHH instead.
     */
    static std::string printable(const std::string& s) {
        std::string o;
        o.reserve(s.size());
        for (unsigned char c : s) {
            if (c < 0x20 || c == 0x7f) {
                char hex[5];
                std::snprintf(hex, sizeof(hex), "\\x%02x", c);
                o += hex;
            } else {
                o += static_cast<char>(c);
            }
        }
        return o;
    }

    // The same envelope as the endpoints' own errors, request id included, so
    // a refusal made here can be found in the access log too. The id may come
    // from the client's X-Request-Id header, hence the escaping.
    static Response error(int status, const char* code, const char* message,
                          const std::string& request_id) {
        json::Writer w;
        w.begin_object();
        w.key("error");
        w.begin_object();
        w.field("code", code);
        w.field("message", message);
        w.field("requestId", request_id);
        w.end_object();
        w.end_object();
        return Response::json(w.str(), status);
    }

    static Response invoke(const Handler& h, const Request& req) {
        try {
            return h(req);
        } catch (const std::exception&) {
            // The message is deliberately not echoed: it can name internals.
            return error(500, "INTERNAL_ERROR", "the server could not complete the request", req.id);
        }
    }

    Response dispatch(const Request& req) {
        if (req.method == "POST") {
            const auto post = post_routes_.find(req.path);
            if (post == post_routes_.end()) {
                if (routes_.count(req.path)) {
                    Response r = error(405, "METHOD_NOT_ALLOWED", "this endpoint only accepts GET", req.id);
                    r.headers["Allow"] = "GET, HEAD";
                    return r;
                }
                return error(404, "NOT_FOUND", "no such endpoint", req.id);
            }
            // Requiring JSON also makes a cross-site form post fail its CORS
            // preflight, so a page on another origin cannot drive this endpoint.
            const auto ct = req.headers.find("content-type");
            if (ct == req.headers.end() || ct->second.rfind("application/json", 0) != 0)
                return error(415, "UNSUPPORTED_MEDIA_TYPE", "send the body as application/json", req.id);
            return invoke(post->second, req);
        }

        if (req.method != "GET" && req.method != "HEAD") {
            Response r = error(405, "METHOD_NOT_ALLOWED", "only GET and POST are served", req.id);
            r.headers["Allow"] = "GET, HEAD, POST";
            return r;
        }

        const auto it = routes_.find(req.path);
        if (it != routes_.end()) return invoke(it->second, req);

        if (post_routes_.count(req.path)) {
            Response r = error(405, "METHOD_NOT_ALLOWED", "this endpoint only accepts POST", req.id);
            r.headers["Allow"] = "POST";
            return r;
        }

        if (!static_root_.empty()) {
            std::string file;
            if (resolve_static(static_root_, req.path, &file)) {
                std::string body;
                if (read_file(file, &body)) {
                    Response r;
                    r.content_type = content_type_for(file);
                    r.body = std::move(body);
                    // Hashed asset names may be cached hard; index.html must not be.
                    r.headers["Cache-Control"] =
                        req.path.find("/assets/") == 0 ? "public, max-age=31536000, immutable"
                                                       : "no-cache";
                    return r;
                }
            }
            if (spa_ && req.path.rfind("/api", 0) != 0 && req.path.rfind("/health", 0) != 0) {
                std::string body;
                if (read_file(static_root_ + "/index.html", &body)) {
                    Response r;
                    r.content_type = "text/html; charset=utf-8";
                    r.body = std::move(body);
                    r.headers["Cache-Control"] = "no-cache";
                    return r;
                }
            }
        }

        return error(404, "NOT_FOUND", "no such endpoint", req.id);
    }

    static void parse_target(const std::string& target, Request* req) {
        const auto mark = target.find('?');
        req->path = url_decode(target.substr(0, mark), false);
        if (mark == std::string::npos) return;

        std::istringstream qs(target.substr(mark + 1));
        std::string pair;
        while (std::getline(qs, pair, '&')) {
            if (pair.empty()) continue;
            const auto eq = pair.find('=');
            if (eq == std::string::npos) req->query[url_decode(pair, true)] = "";
            else req->query[url_decode(pair.substr(0, eq), true)] =
                     url_decode(pair.substr(eq + 1), true);
        }
    }

    void send(int conn, const Response& res, bool head_only = false) {
        std::ostringstream o;
        o << "HTTP/1.1 " << res.status << ' ' << status_text(res.status) << "\r\n"
          << "Content-Type: " << res.content_type << "\r\n"
          << "Content-Length: " << res.body.size() << "\r\n"
          << "X-Content-Type-Options: nosniff\r\n"
          << "Connection: close\r\n";
        for (const auto& [k, v] : res.headers) o << k << ": " << v << "\r\n";
        o << "\r\n";
        if (!head_only) o << res.body;

        const std::string out = o.str();
        size_t sent = 0;
        while (sent < out.size()) {
            const ssize_t n = ::send(conn, out.data() + sent, out.size() - sent, 0);
            if (n <= 0) return;
            sent += static_cast<size_t>(n);
        }
    }

    std::string next_id() {
        const unsigned long n = counter_.fetch_add(1);
        char buf[32];
        std::snprintf(buf, sizeof(buf), "req-%08lx", n);
        return buf;
    }

    std::string host_;
    int port_;
    size_t workers_;
    int listener_ = -1;
    std::string static_root_;
    bool spa_ = false;

    // 256 x 256 cells is 65,536 characters; this leaves room for the rest of
    // the body and refuses anything that is plainly not a map.
    static constexpr size_t kMaxBody = 256 * 1024;

    // Long enough for a 256 KB map over a slow link, short enough that slow
    // clients cannot keep the workers to themselves.
    static constexpr std::chrono::seconds kRequestDeadline { 10 };

    std::map<std::string, Handler> routes_;
    std::map<std::string, Handler> post_routes_;
    std::vector<std::thread> threads_;
    std::queue<int> queue_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::atomic<bool> running_ { true };
    static_assert(std::atomic<bool>::is_always_lock_free,
                  "stop() is called from a signal handler and needs a lock-free flag");
    std::atomic<unsigned long> counter_ { 1 };
    std::function<void(const std::string&)> log_;
};

}  // namespace http
