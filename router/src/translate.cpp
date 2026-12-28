#include "translate.hpp"

#include <ctime>

namespace translate {
using json::Value;

namespace {
// A content field may be a string or a list of {"type":"text"} parts.
bool text_of(const Value& content, std::string& out) {
    if (content.is_string()) {
        out += content.as_string();
        return true;
    }
    if (content.is_null()) return true;
    if (!content.is_array()) return false;
    for (const auto& part : content.items()) {
        if (part["type"].as_string() != "text") return false;
        out += part["text"].as_string();
    }
    return true;
}

long long unix_now() { return static_cast<long long>(std::time(nullptr)); }

std::string iso_now() {
    std::time_t t = std::time(nullptr);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", std::gmtime(&t));
    return buf;
}

std::string sse(const Value& data, const char* event = nullptr) {
    std::string out;
    if (event) out += std::string("event: ") + event + "\n";
    return out + "data: " + data.dump() + "\n\n";
}

std::string anthropic_stop(const std::string& s) { return s == "length" ? "max_tokens" : "end_turn"; }

Value openai_usage(const Result& r) {
    return Value::object()
        .set("prompt_tokens", r.input_tokens)
        .set("completion_tokens", r.output_tokens)
        .set("total_tokens", r.input_tokens + r.output_tokens);
}

Value openai_chunk(const std::string& id, const std::string& model, Value delta, Value finish) {
    auto choice = Value::object().set("index", 0).set("delta", std::move(delta)).set("finish_reason", std::move(finish));
    return Value::object()
        .set("id", id)
        .set("object", "chat.completion.chunk")
        .set("created", unix_now())
        .set("model", model)
        .set("choices", Value::array().push(choice));
}

Value ollama_message(const Chat& c, const std::string& text, bool done) {
    auto o = Value::object().set("model", c.model).set("created_at", iso_now());
    if (c.generate) o.set("response", text);
    else o.set("message", Value::object().set("role", "assistant").set("content", text));
    o.set("done", done);
    return o;
}
}  // namespace

bool parse_chat(Protocol client, const std::string& path, const Value& b, Chat& c) {
    bool ollama = client == Protocol::Ollama;
    bool chat_path = (client == Protocol::OpenAI && path == "/v1/chat/completions") ||
                     (client == Protocol::Anthropic && path == "/v1/messages") ||
                     (ollama && (path == "/api/chat" || path == "/api/generate"));
    if (!chat_path) return false;
    for (const char* k : {"tools", "functions", "response_format", "format", "images", "suffix", "raw", "context",
                          "template", "thinking", "audio"})
        if (b.has(k)) return false;
    if (b["n"].as_int(1) != 1) return false;

    c.model = b["model"].as_string();
    c.stream = b["stream"].as_bool(ollama);  // Ollama streams by default
    c.generate = path == "/api/generate";
    if (ollama) {
        const auto& o = b["options"];
        c.max_tokens = o["num_predict"];
        c.temperature = o["temperature"];
        c.top_p = o["top_p"];
        c.stop = o["stop"];
    } else {
        c.max_tokens = b.has("max_completion_tokens") ? b["max_completion_tokens"] : b["max_tokens"];
        c.temperature = b["temperature"];
        c.top_p = b["top_p"];
        c.stop = client == Protocol::Anthropic ? b["stop_sequences"] : b["stop"];
    }
    if (c.stop.is_string()) c.stop = Value::array().push(c.stop);
    if (!text_of(b["system"], c.system)) return false;

    if (c.generate) {
        c.messages.emplace_back("user", b["prompt"].as_string());
        return true;
    }
    for (const auto& m : b["messages"].items()) {
        std::string role = m["role"].as_string(), text;
        if (m.has("images") || m.has("tool_calls") || !text_of(m["content"], text)) return false;
        if (role == "system" || role == "developer") c.system += (c.system.empty() ? "" : "\n\n") + text;
        else if (role == "user" || role == "assistant") c.messages.emplace_back(role, text);
        else return false;
    }
    return true;
}

std::string upstream_path(Protocol server) {
    if (server == Protocol::OpenAI) return "/v1/chat/completions";
    if (server == Protocol::Anthropic) return "/v1/messages";
    return "/api/chat";
}

Value upstream_request(Protocol server, const Chat& c) {
    auto messages = Value::array();
    if (!c.system.empty() && server != Protocol::Anthropic)
        messages.push(Value::object().set("role", "system").set("content", c.system));
    for (const auto& [role, text] : c.messages)
        messages.push(Value::object().set("role", role).set("content", text));
    auto o = Value::object().set("model", c.model).set("messages", messages).set("stream", c.stream);

    if (server == Protocol::Ollama) {
        auto opts = Value::object();
        if (!c.max_tokens.is_null()) opts.set("num_predict", c.max_tokens);
        if (!c.temperature.is_null()) opts.set("temperature", c.temperature);
        if (!c.top_p.is_null()) opts.set("top_p", c.top_p);
        if (!c.stop.is_null()) opts.set("stop", c.stop);
        o.set("options", opts);
        return o;
    }
    if (server == Protocol::Anthropic) {
        if (!c.system.empty()) o.set("system", c.system);
        o.set("max_tokens", c.max_tokens.is_null() ? Value(4096) : c.max_tokens);
        if (!c.stop.is_null()) o.set("stop_sequences", c.stop);
    } else {
        if (!c.max_tokens.is_null()) o.set("max_tokens", c.max_tokens);
        if (!c.stop.is_null()) o.set("stop", c.stop);
        if (c.stream) o.set("stream_options", Value::object().set("include_usage", true));
    }
    if (!c.temperature.is_null()) o.set("temperature", c.temperature);
    if (!c.top_p.is_null()) o.set("top_p", c.top_p);
    return o;
}

bool parse_response(Protocol server, const Value& b, Result& r) {
    if (server == Protocol::OpenAI) {
        const auto& choice = b["choices"].at(0);
        if (choice.is_null()) return false;
        r.text = choice["message"]["content"].as_string();
        r.stop = choice["finish_reason"].as_string() == "length" ? "length" : "stop";
        r.input_tokens = b["usage"]["prompt_tokens"].as_int();
        r.output_tokens = b["usage"]["completion_tokens"].as_int();
    } else if (server == Protocol::Anthropic) {
        if (!b["content"].is_array()) return false;
        for (const auto& part : b["content"].items())
            if (part["type"].as_string() == "text") r.text += part["text"].as_string();
        r.stop = b["stop_reason"].as_string() == "max_tokens" ? "length" : "stop";
        r.input_tokens = b["usage"]["input_tokens"].as_int();
        r.output_tokens = b["usage"]["output_tokens"].as_int();
    } else {
        if (!b["message"].is_object()) return false;
        r.text = b["message"]["content"].as_string();
        r.stop = b["done_reason"].as_string() == "length" ? "length" : "stop";
        r.input_tokens = b["prompt_eval_count"].as_int();
        r.output_tokens = b["eval_count"].as_int();
    }
    return true;
}

std::string client_response(Protocol client, const Chat& c, const Result& r) {
    if (client == Protocol::OpenAI) {
        auto choice = Value::object()
                          .set("index", 0)
                          .set("message", Value::object().set("role", "assistant").set("content", r.text))
                          .set("finish_reason", r.stop);
        return Value::object()
            .set("id", "chatcmpl-" + router::generate_key("", 24))
            .set("object", "chat.completion")
            .set("created", unix_now())
            .set("model", c.model)
            .set("choices", Value::array().push(choice))
            .set("usage", openai_usage(r))
            .dump();
    }
    if (client == Protocol::Anthropic) {
        return Value::object()
            .set("id", "msg_" + router::generate_key("", 24))
            .set("type", "message")
            .set("role", "assistant")
            .set("model", c.model)
            .set("content", Value::array().push(Value::object().set("type", "text").set("text", r.text)))
            .set("stop_reason", anthropic_stop(r.stop))
            .set("stop_sequence", Value())
            .set("usage", Value::object().set("input_tokens", r.input_tokens).set("output_tokens", r.output_tokens))
            .dump();
    }
    return ollama_message(c, r.text, true)
        .set("done_reason", r.stop)
        .set("prompt_eval_count", r.input_tokens)
        .set("eval_count", r.output_tokens)
        .dump();
}

Streamer::Streamer(Protocol server, Protocol client, const Chat& chat)
    : server_(server), client_(client), chat_(chat) {
    id_ = (client == Protocol::Anthropic ? "msg_" : "chatcmpl-") + router::generate_key("", 24);
}

std::string Streamer::content_type() const {
    return client_ == Protocol::Ollama ? "application/x-ndjson" : "text/event-stream";
}

std::string Streamer::start() {
    if (client_ == Protocol::OpenAI)
        return sse(openai_chunk(id_, chat_.model, Value::object().set("role", "assistant").set("content", ""), Value()));
    if (client_ == Protocol::Anthropic) {
        auto msg = Value::object()
                       .set("id", id_)
                       .set("type", "message")
                       .set("role", "assistant")
                       .set("model", chat_.model)
                       .set("content", Value::array())
                       .set("stop_reason", Value())
                       .set("usage", Value::object().set("input_tokens", 0).set("output_tokens", 0));
        return sse(Value::object().set("type", "message_start").set("message", msg), "message_start") +
               sse(Value::object()
                       .set("type", "content_block_start")
                       .set("index", 0)
                       .set("content_block", Value::object().set("type", "text").set("text", "")),
                   "content_block_start");
    }
    return "";
}

std::string Streamer::delta(const std::string& text) {
    if (text.empty()) return "";
    if (client_ == Protocol::OpenAI)
        return sse(openai_chunk(id_, chat_.model, Value::object().set("content", text), Value()));
    if (client_ == Protocol::Anthropic)
        return sse(Value::object()
                       .set("type", "content_block_delta")
                       .set("index", 0)
                       .set("delta", Value::object().set("type", "text_delta").set("text", text)),
                   "content_block_delta");
    return ollama_message(chat_, text, false).dump() + "\n";
}

std::string Streamer::handle_line(const std::string& line) {
    std::string payload = line;
    if (server_ != Protocol::Ollama) {  // SSE: only data lines matter
        if (line.rfind("data:", 0) != 0) return "";
        payload = line.substr(line.size() > 5 && line[5] == ' ' ? 6 : 5);
        if (payload == "[DONE]") {
            done_ = true;
            return "";
        }
    }
    Value v;
    if (payload.empty() || !json::parse(payload, v)) return "";
    if (v.has("error")) {
        failed_ = true;
        return "";
    }
    if (server_ == Protocol::Ollama) {
        std::string out = delta(v["message"]["content"].as_string());
        if (v["done"].as_bool()) {
            done_ = true;
            if (v["done_reason"].as_string() == "length") result_.stop = "length";
            result_.input_tokens = v["prompt_eval_count"].as_int();
            result_.output_tokens = v["eval_count"].as_int();
        }
        return out;
    }
    if (server_ == Protocol::OpenAI) {
        if (v["usage"].is_object()) {
            result_.input_tokens = v["usage"]["prompt_tokens"].as_int();
            result_.output_tokens = v["usage"]["completion_tokens"].as_int();
        }
        const auto& choice = v["choices"].at(0);
        if (choice["finish_reason"].as_string() == "length") result_.stop = "length";
        return delta(choice["delta"]["content"].as_string());
    }
    std::string type = v["type"].as_string();
    if (type == "message_start") result_.input_tokens = v["message"]["usage"]["input_tokens"].as_int();
    if (type == "message_delta") {
        if (v["delta"]["stop_reason"].as_string() == "max_tokens") result_.stop = "length";
        result_.output_tokens = v["usage"]["output_tokens"].as_int();
    }
    if (type == "message_stop") done_ = true;
    if (type == "error") failed_ = true;
    if (type == "content_block_delta") return delta(v["delta"]["text"].as_string());
    return "";
}

std::string Streamer::feed(const std::string& bytes) {
    buffer_ += bytes;
    std::string out;
    std::size_t start = 0, nl;
    while ((nl = buffer_.find('\n', start)) != std::string::npos) {
        std::string line = buffer_.substr(start, nl - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        out += handle_line(line);
        start = nl + 1;
    }
    buffer_.erase(0, start);
    return out;
}

std::string Streamer::finish(bool upstream_ok) {
    std::string out = buffer_.empty() ? "" : handle_line(buffer_);
    buffer_.clear();
    if (failed_ || !done_ || !upstream_ok) {
        const std::string msg = "the server stream ended unexpectedly";
        if (client_ == Protocol::Ollama) return out + Value::object().set("error", msg).dump() + "\n";
        std::string err = error_body(client_, 502, msg);
        return out + (client_ == Protocol::Anthropic ? "event: error\n" : "") + "data: " + err + "\n\n";
    }
    if (client_ == Protocol::OpenAI) {
        auto last = openai_chunk(id_, chat_.model, Value::object(), result_.stop).set("usage", openai_usage(result_));
        return out + sse(last) + "data: [DONE]\n\n";
    }
    if (client_ == Protocol::Anthropic) {
        out += sse(Value::object().set("type", "content_block_stop").set("index", 0), "content_block_stop");
        out += sse(Value::object()
                       .set("type", "message_delta")
                       .set("delta", Value::object().set("stop_reason", anthropic_stop(result_.stop)))
                       .set("usage", Value::object()
                                         .set("input_tokens", result_.input_tokens)
                                         .set("output_tokens", result_.output_tokens)),
                   "message_delta");
        return out + sse(Value::object().set("type", "message_stop"), "message_stop");
    }
    return out + ollama_message(chat_, "", true)
                     .set("done_reason", result_.stop)
                     .set("prompt_eval_count", result_.input_tokens)
                     .set("eval_count", result_.output_tokens)
                     .dump() +
           "\n";
}

std::string error_body(Protocol client, int status, const std::string& message) {
    if (client == Protocol::Ollama) return Value::object().set("error", message).dump();
    const char* type = status == 401   ? "authentication_error"
                       : status == 404 ? "not_found_error"
                       : status < 500  ? "invalid_request_error"
                                       : "api_error";
    auto err = Value::object().set("type", type).set("message", message);
    if (client == Protocol::Anthropic) return Value::object().set("type", "error").set("error", err).dump();
    return Value::object().set("error", err.set("code", status)).dump();
}

}  // namespace translate
