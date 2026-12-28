#include "http.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace http {
namespace {
constexpr std::size_t kMaxHeader = 64 * 1024;
std::atomic<int> g_connections{0};
constexpr int kMaxConnections = 256;

void close_fd(socket_t fd) {
#ifdef _WIN32
    closesocket(static_cast<SOCKET>(fd));
#else
    ::close(fd);
#endif
}

void set_blocking(socket_t fd, bool blocking) {
#ifdef _WIN32
    u_long mode = blocking ? 0 : 1;
    ioctlsocket(static_cast<SOCKET>(fd), FIONBIO, &mode);
#else
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, blocking ? (flags & ~O_NONBLOCK) : (flags | O_NONBLOCK));
#endif
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string trim(const std::string& s) {
    auto a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

const char* reason(int status) {
    switch (status) {
        case 200: return "OK";
        case 204: return "No Content";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 413: return "Payload Too Large";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        default: return "Status";
    }
}

// Reads up to the blank line; `rest` receives any body bytes already read.
bool read_head(Socket& s, std::string& first_line, Headers& headers, std::string& rest) {
    std::string data;
    char buf[4096];
    std::size_t end;
    while ((end = data.find("\r\n\r\n")) == std::string::npos) {
        if (data.size() > kMaxHeader) return false;
        long n = s.recv_some(buf, sizeof buf);
        if (n <= 0) return false;
        data.append(buf, static_cast<std::size_t>(n));
    }
    rest = data.substr(end + 4);
    data.resize(end + 2);
    std::size_t pos = data.find("\r\n");
    first_line = data.substr(0, pos);
    pos += 2;
    while (pos < data.size()) {
        std::size_t eol = data.find("\r\n", pos);
        std::string line = data.substr(pos, eol - pos);
        pos = eol + 2;
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        headers[lower(trim(line.substr(0, colon)))] = trim(line.substr(colon + 1));
    }
    return true;
}

std::string header_block(const Headers& headers) {
    std::string out;
    for (const auto& [k, v] : headers) {
        // Refuse header injection from any upstream-derived value.
        if (k.find_first_of("\r\n") != std::string::npos || v.find_first_of("\r\n") != std::string::npos) continue;
        out += k + ": " + v + "\r\n";
    }
    return out;
}
}  // namespace

void global_init() {
#ifdef _WIN32
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
#else
    std::signal(SIGPIPE, SIG_IGN);
#endif
}

Socket& Socket::operator=(Socket&& o) noexcept {
    if (this != &o) {
        close();
        fd_ = o.fd_;
        open_ = o.open_;
        o.open_ = false;
    }
    return *this;
}

void Socket::close() {
    if (open_) close_fd(fd_);
    open_ = false;
}

bool Socket::send_all(std::string_view data) {
    while (open_ && !data.empty()) {
        int chunk = static_cast<int>(std::min<std::size_t>(data.size(), 1u << 20));
#ifdef _WIN32
        int n = ::send(static_cast<SOCKET>(fd_), data.data(), chunk, 0);
#else
        long n = ::send(fd_, data.data(), static_cast<std::size_t>(chunk), MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
#endif
        if (n <= 0) return false;
        data.remove_prefix(static_cast<std::size_t>(n));
    }
    return open_;
}

long Socket::recv_some(char* buf, std::size_t len) {
    if (!open_) return -1;
#ifdef _WIN32
    return ::recv(static_cast<SOCKET>(fd_), buf, static_cast<int>(len), 0);
#else
    long n;
    do n = ::recv(fd_, buf, len, 0);
    while (n < 0 && errno == EINTR);
    return n;
#endif
}

void Socket::set_timeout(int seconds) {
#ifdef _WIN32
    DWORD ms = static_cast<DWORD>(seconds) * 1000;
    setsockopt(static_cast<SOCKET>(fd_), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ms), sizeof ms);
    setsockopt(static_cast<SOCKET>(fd_), SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&ms), sizeof ms);
#else
    timeval tv{};
    tv.tv_sec = seconds;
    setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
#endif
}

Socket Socket::connect_to(const std::string& host, int port, int timeout_seconds) {
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0) return {};
    Socket result;
    for (addrinfo* a = res; a && !result.valid(); a = a->ai_next) {
        auto raw = ::socket(a->ai_family, a->ai_socktype, a->ai_protocol);
#ifdef _WIN32
        if (raw == INVALID_SOCKET) continue;
#else
        if (raw < 0) continue;
#endif
        socket_t fd = static_cast<socket_t>(raw);
        set_blocking(fd, false);
        int rc = ::connect(raw, a->ai_addr, static_cast<int>(a->ai_addrlen));
        bool ok = rc == 0;
        if (!ok) {
#ifdef _WIN32
            if (WSAGetLastError() == WSAEWOULDBLOCK) {
                WSAPOLLFD p{raw, POLLWRNORM, 0};
                ok = WSAPoll(&p, 1, timeout_seconds * 1000) > 0;
            }
#else
            if (errno == EINPROGRESS) {
                pollfd p{raw, POLLOUT, 0};
                ok = poll(&p, 1, timeout_seconds * 1000) > 0;
            }
#endif
            if (ok) {
                int err = 0;
                socklen_t len = sizeof err;
                getsockopt(raw, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len);
                ok = err == 0;
            }
        }
        if (ok) {
            set_blocking(fd, true);
            result = Socket(fd);
        } else {
            close_fd(fd);
        }
    }
    freeaddrinfo(res);
    return result;
}

BodyReader::BodyReader(Socket* sock, std::string buffered, const Headers& headers, bool eof_if_unframed)
    : sock_(sock), buf_(std::move(buffered)) {
    auto te = headers.find("transfer-encoding");
    auto cl = headers.find("content-length");
    if (te != headers.end() && lower(te->second).find("chunked") != std::string::npos) {
        mode_ = Mode::Chunked;
    } else if (cl != headers.end()) {
        mode_ = Mode::Length;
        remaining_ = std::strtoull(cl->second.c_str(), nullptr, 10);
    } else if (eof_if_unframed) {
        mode_ = Mode::Eof;
    } else {
        complete_ = true;
    }
}

bool BodyReader::fill() {
    char tmp[16 * 1024];
    long n = sock_->recv_some(tmp, sizeof tmp);
    if (n <= 0) {
        if (n == 0 && mode_ == Mode::Eof) complete_ = true;
        return false;
    }
    buf_.append(tmp, static_cast<std::size_t>(n));
    return true;
}

bool BodyReader::read_line(std::string& line) {
    std::size_t p;
    while ((p = buf_.find("\r\n")) == std::string::npos) {
        if (buf_.size() > kMaxHeader || !fill()) return false;
    }
    line = buf_.substr(0, p);
    buf_.erase(0, p + 2);
    return true;
}

bool BodyReader::next(std::string& out) {
    switch (mode_) {
        case Mode::None: return false;
        case Mode::Eof:
            if (buf_.empty() && !fill()) return false;
            out += buf_;
            buf_.clear();
            return true;
        case Mode::Length: {
            if (remaining_ == 0) {
                complete_ = true;
                return false;
            }
            if (buf_.empty() && !fill()) return false;
            auto take = static_cast<std::size_t>(std::min<std::uint64_t>(remaining_, buf_.size()));
            out.append(buf_, 0, take);
            buf_.erase(0, take);
            remaining_ -= take;
            if (remaining_ == 0) complete_ = true;
            return true;
        }
        case Mode::Chunked: {
            if (complete_) return false;
            if (remaining_ == 0) {
                std::string line;
                if (!read_line(line)) return false;
                if (line.empty() && !read_line(line)) return false;  // CRLF after previous chunk
                char* end = nullptr;
                remaining_ = std::strtoull(line.c_str(), &end, 16);
                if (end == line.c_str()) return false;
                if (remaining_ == 0) {
                    while (read_line(line) && !line.empty()) {}
                    complete_ = true;
                    return false;
                }
            }
            if (buf_.empty() && !fill()) return false;
            auto take = static_cast<std::size_t>(std::min<std::uint64_t>(remaining_, buf_.size()));
            out.append(buf_, 0, take);
            buf_.erase(0, take);
            remaining_ -= take;
            return true;
        }
    }
    return false;
}

std::string Request::header(const std::string& name) const {
    auto it = headers.find(name);
    return it == headers.end() ? "" : it->second;
}

bool ResponseWriter::send(int status, const std::string& type, const std::string& body, const Headers& extra) {
    started_ = true;
    std::string out = "HTTP/1.1 " + std::to_string(status) + " " + reason(status) + "\r\ncontent-type: " + type +
                      "\r\ncontent-length: " + std::to_string(body.size()) + "\r\nconnection: close\r\n" +
                      header_block(extra) + "\r\n" + body;
    return sock_.send_all(out);
}

bool ResponseWriter::begin(int status, const std::string& type, const Headers& extra) {
    started_ = true;
    std::string out = "HTTP/1.1 " + std::to_string(status) + " " + reason(status) + "\r\ncontent-type: " + type +
                      "\r\ntransfer-encoding: chunked\r\ncache-control: no-cache\r\nx-accel-buffering: no"
                      "\r\nconnection: close\r\n" + header_block(extra) + "\r\n";
    return sock_.send_all(out);
}

bool ResponseWriter::write(std::string_view data) {
    if (data.empty()) return true;
    char size[24];
    std::snprintf(size, sizeof size, "%zx\r\n", data.size());
    std::string out = size;
    out.append(data);
    out += "\r\n";
    return sock_.send_all(out);
}

bool ResponseWriter::end() { return sock_.send_all("0\r\n\r\n"); }

bool parse_url(const std::string& url, Url& out) {
    if (url.rfind("http://", 0) != 0) return false;
    std::string rest = url.substr(7);
    auto slash = rest.find('/');
    std::string authority = rest.substr(0, slash);
    out.path = slash == std::string::npos ? "" : rest.substr(slash);
    while (!out.path.empty() && out.path.back() == '/') out.path.pop_back();
    out.port = 80;
    std::size_t colon;
    if (!authority.empty() && authority[0] == '[') {
        auto close = authority.find(']');
        if (close == std::string::npos) return false;
        out.host = authority.substr(1, close - 1);
        colon = authority.find(':', close);
    } else {
        colon = authority.rfind(':');
        out.host = authority.substr(0, colon);
    }
    if (colon != std::string::npos) out.port = std::atoi(authority.c_str() + colon + 1);
    return !out.host.empty() && out.port > 0 && out.port < 65536;
}

bool ClientResponse::read_all(std::string& out, std::size_t limit) {
    while (body.next(out))
        if (out.size() > limit) return false;
    return body.complete();
}

bool request(const Url& url, const std::string& method, const std::string& path, const Headers& headers,
             const std::string& payload, int connect_timeout, int io_timeout, ClientResponse& out) {
    out.sock = Socket::connect_to(url.host, url.port, connect_timeout);
    if (!out.sock.valid()) {
        out.error = "connect failed";
        return false;
    }
    out.sock.set_timeout(io_timeout);
    std::string msg = method + " " + url.path + path + " HTTP/1.1\r\nhost: " + url.host + ":" +
                      std::to_string(url.port) + "\r\nconnection: close\r\ncontent-length: " +
                      std::to_string(payload.size()) + "\r\n" + header_block(headers) + "\r\n";
    msg += payload;
    if (!out.sock.send_all(msg)) {
        out.error = "send failed";
        return false;
    }
    std::string line, rest;
    do {
        line.clear();
        out.headers.clear();
        if (!read_head(out.sock, line, out.headers, rest)) {
            out.error = "no response (timeout or closed)";
            return false;
        }
        auto sp = line.find(' ');
        out.status = sp == std::string::npos ? 0 : std::atoi(line.c_str() + sp + 1);
    } while (out.status == 100);
    out.body = BodyReader(&out.sock, rest, out.headers, true);
    return out.status > 0;
}

namespace {
void handle_connection(Socket sock, std::string peer, const Handler& handler, std::size_t max_body) {
    sock.set_timeout(30);
    Request req;
    req.peer = std::move(peer);
    std::string line, rest;
    if (!read_head(sock, line, req.headers, rest)) return;
    auto a = line.find(' ');
    auto b = line.rfind(' ');
    if (a == std::string::npos || b <= a) return;
    req.method = line.substr(0, a);
    std::string target = line.substr(a + 1, b - a - 1);
    auto q = target.find('?');
    req.path = target.substr(0, q);
    if (q != std::string::npos) req.query = target.substr(q + 1);

    ResponseWriter res(sock);
    auto cl = req.headers.find("content-length");
    if (cl != req.headers.end() && std::strtoull(cl->second.c_str(), nullptr, 10) > max_body) {
        res.send(413, "application/json", R"({"error":{"message":"request body too large"}})");
        return;
    }
    if (lower(req.header("expect")) == "100-continue") sock.send_all("HTTP/1.1 100 Continue\r\n\r\n");
    BodyReader body(&sock, rest, req.headers, false);
    while (body.next(req.body))
        if (req.body.size() > max_body) {
            res.send(413, "application/json", R"({"error":{"message":"request body too large"}})");
            return;
        }
    if (!body.complete()) return;
    try {
        handler(req, res);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[http] handler error: %s\n", e.what());
        if (!res.started()) res.send(500, "application/json", R"({"error":{"message":"internal error"}})");
    }
}
}  // namespace

bool serve(const std::string& host, int port, Handler handler, std::size_t max_body) {
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    if (getaddrinfo(host.empty() ? nullptr : host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0)
        return false;
    auto raw = ::socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    int yes = 1;
#ifdef _WIN32
    setsockopt(raw, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&yes), sizeof yes);
#else
    setsockopt(raw, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
#endif
    bool ok = ::bind(raw, res->ai_addr, static_cast<int>(res->ai_addrlen)) == 0 && ::listen(raw, 128) == 0;
    freeaddrinfo(res);
    if (!ok) {
        close_fd(static_cast<socket_t>(raw));
        return false;
    }
    for (;;) {
        sockaddr_storage addr{};
        socklen_t len = sizeof addr;
        auto client = ::accept(raw, reinterpret_cast<sockaddr*>(&addr), &len);
#ifdef _WIN32
        if (client == INVALID_SOCKET) {
#else
        if (client < 0) {
#endif
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        char name[128] = "?";
        getnameinfo(reinterpret_cast<sockaddr*>(&addr), len, name, sizeof name, nullptr, 0, NI_NUMERICHOST);
        Socket sock(static_cast<socket_t>(client));
        if (g_connections.load() >= kMaxConnections) {
            sock.send_all("HTTP/1.1 503 Service Unavailable\r\ncontent-length: 0\r\nconnection: close\r\n\r\n");
            continue;
        }
        ++g_connections;
        std::thread([s = std::move(sock), peer = std::string(name), handler, max_body]() mutable {
            handle_connection(std::move(s), peer, handler, max_body);
            --g_connections;
        }).detach();
    }
}

}  // namespace http
