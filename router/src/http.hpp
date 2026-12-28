// Portable (Winsock / BSD sockets) HTTP/1.1 server and client primitives.
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>

namespace http {

#ifdef _WIN32
using socket_t = std::uintptr_t;
#else
using socket_t = int;
#endif

void global_init();  // WSAStartup on Windows, ignore SIGPIPE elsewhere

class Socket {
public:
    Socket() = default;
    explicit Socket(socket_t fd) : fd_(fd), open_(true) {}
    ~Socket() { close(); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    Socket(Socket&& o) noexcept : fd_(o.fd_), open_(o.open_) { o.open_ = false; }
    Socket& operator=(Socket&& o) noexcept;

    bool valid() const { return open_; }
    bool send_all(std::string_view data);
    long recv_some(char* buf, std::size_t len);  // 0 = closed, <0 = error/timeout
    void set_timeout(int seconds);
    void close();

    static Socket connect_to(const std::string& host, int port, int timeout_seconds);

private:
    socket_t fd_{};
    bool open_ = false;
};

using Headers = std::map<std::string, std::string>;  // lower-case names

// Reads a message body framed by Content-Length, chunked encoding or EOF.
class BodyReader {
public:
    BodyReader() = default;
    BodyReader(Socket* sock, std::string buffered, const Headers& headers, bool read_to_eof_if_unframed);
    // Appends the next piece of the body to `out`. Returns false at end or on error.
    bool next(std::string& out);
    bool complete() const { return complete_; }  // false after next() ends => truncated

private:
    bool fill();
    bool read_line(std::string& line);
    enum class Mode { None, Length, Chunked, Eof };
    Socket* sock_ = nullptr;
    std::string buf_;
    Mode mode_ = Mode::None;
    std::uint64_t remaining_ = 0;
    bool complete_ = false;
};

struct Request {
    std::string method, path, query, body, peer;
    Headers headers;
    std::string header(const std::string& name) const;
};

class ResponseWriter {
public:
    explicit ResponseWriter(Socket& s) : sock_(s) {}
    bool send(int status, const std::string& content_type, const std::string& body,
              const Headers& extra = {});
    // Streaming (chunked) response. Omitting end() signals truncation to the client.
    bool begin(int status, const std::string& content_type, const Headers& extra = {});
    bool write(std::string_view data);
    bool end();
    bool started() const { return started_; }

private:
    Socket& sock_;
    bool started_ = false;
};

struct Url {
    std::string host;
    int port = 80;
    std::string path;  // prefix without trailing slash
};
bool parse_url(const std::string& url, Url& out);  // http:// only

struct ClientResponse {
    int status = 0;
    Headers headers;
    Socket sock;
    BodyReader body;
    std::string error;
    bool read_all(std::string& out, std::size_t limit = 64u << 20);
};

bool request(const Url& url, const std::string& method, const std::string& path, const Headers& headers,
             const std::string& body, int connect_timeout, int io_timeout, ClientResponse& out);

// Blocking accept loop, one thread per connection. Returns false if the port cannot be bound.
using Handler = std::function<void(const Request&, ResponseWriter&)>;
bool serve(const std::string& host, int port, Handler handler, std::size_t max_body = 32u << 20);

}  // namespace http
