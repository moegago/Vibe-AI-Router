// Text-chat translation between the OpenAI, Anthropic and Ollama wire formats (streaming and not).
// Requests whose client and server protocols already match are forwarded untouched instead.
#pragma once
#include <string>
#include <utility>
#include <vector>

#include "core.hpp"
#include "json.hpp"

namespace translate {

using router::Protocol;

struct Chat {
    std::string model, system;
    std::vector<std::pair<std::string, std::string>> messages;  // role, text
    json::Value max_tokens, temperature, top_p, stop;
    bool stream = false;
    bool generate = false;  // Ollama /api/generate
};

// False when the request carries anything beyond plain text chat (tools, images, ...).
bool parse_chat(Protocol client, const std::string& path, const json::Value& body, Chat& out);

std::string upstream_path(Protocol server);
json::Value upstream_request(Protocol server, const Chat& chat);

struct Result {
    std::string text, stop = "stop";  // "stop" or "length"
    int input_tokens = 0, output_tokens = 0;
};
bool parse_response(Protocol server, const json::Value& body, Result& out);
std::string client_response(Protocol client, const Chat& chat, const Result& r);

// Converts an upstream byte stream into the client's streaming format.
class Streamer {
public:
    Streamer(Protocol server, Protocol client, const Chat& chat);
    std::string content_type() const;
    std::string start();
    std::string feed(const std::string& bytes);
    std::string finish(bool upstream_ok);  // emits an error event if the stream was cut short

private:
    std::string handle_line(const std::string& line);
    std::string delta(const std::string& text);
    Protocol server_, client_;
    Chat chat_;
    std::string buffer_, id_;
    Result result_;
    bool done_ = false, failed_ = false;
};

std::string error_body(Protocol client, int status, const std::string& message);

}  // namespace translate
