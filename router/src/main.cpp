// ai-router: load/temperature/spec aware router for OpenAI, Anthropic and Ollama APIs.
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <thread>

#include "core.hpp"
#include "http.hpp"
#include "json.hpp"
#include "translate.hpp"

using json::Value;
using router::Backend;
using router::Protocol;

namespace {
router::State g_state;

void reply(http::ResponseWriter& res, int status, const Value& v) { res.send(status, "application/json", v.dump()); }

void fail(http::ResponseWriter& res, Protocol client, int status, const std::string& message) {
    res.send(status, "application/json", translate::error_body(client, status, message));
}

std::string presented_key(const http::Request& req) {
    std::string auth = req.header("authorization");
    if (auth.rfind("Bearer ", 0) == 0 || auth.rfind("bearer ", 0) == 0) return auth.substr(7);
    return req.header("x-api-key");
}

Protocol client_protocol(const http::Request& req) {
    if (req.path.rfind("/api/", 0) == 0) return Protocol::Ollama;
    if (req.path.rfind("/v1/messages", 0) == 0 || !req.header("anthropic-version").empty()) return Protocol::Anthropic;
    return Protocol::OpenAI;
}

// Tracks in-flight requests for one backend.
struct Inflight {
    std::shared_ptr<router::BackendState> s;
    explicit Inflight(const std::string& id) {
        std::lock_guard lock(g_state.mutex);
        s = g_state.backend(id);
        ++s->inflight;
        ++s->requests;
    }
    ~Inflight() {
        std::lock_guard lock(g_state.mutex);
        --s->inflight;
    }
    void error() {
        std::lock_guard lock(g_state.mutex);
        ++s->errors;
    }
};

http::Headers upstream_headers(const http::Request& req, const Backend& b, const std::string& passthrough_key) {
    http::Headers h{{"content-type", "application/json"}};
    // The client's router key is never forwarded; each server gets its own internal key.
    const std::string& key = passthrough_key.empty() ? b.api_key : passthrough_key;
    if (b.protocol == Protocol::Anthropic) {
        h["x-api-key"] = key;
        auto version = req.header("anthropic-version");
        h["anthropic-version"] = version.empty() ? "2023-06-01" : version;
        if (!req.header("anthropic-beta").empty()) h["anthropic-beta"] = req.header("anthropic-beta");
    } else if (!key.empty()) {
        h["authorization"] = "Bearer " + key;
    }
    return h;
}

bool native(Protocol client, Protocol server, const std::string& path) {
    if (client == server) return true;
    // Ollama also serves the OpenAI-compatible /v1 routes.
    return client == Protocol::OpenAI && server == Protocol::Ollama && path.rfind("/v1/", 0) == 0;
}

void proxy(const http::Request& req, http::ResponseWriter& res, const router::Config& cfg,
           const std::string& passthrough_key) {
    Protocol client = client_protocol(req);
    Value body;
    std::string err;
    if (!json::parse(req.body, body, &err) || !body.is_object()) return fail(res, client, 400, "invalid JSON body " + err);
    std::string model = body["model"].as_string(body["name"].as_string());
    if (model.empty()) return fail(res, client, 400, "\"model\" is required");

    bool stream = body["stream"].as_bool(client == Protocol::Ollama && (req.path == "/api/chat" || req.path == "/api/generate"));
    if (stream && !cfg.streaming) return fail(res, client, 400, "streaming is disabled on this router");

    translate::Chat chat;
    bool translatable = translate::parse_chat(client, req.path, body, chat);
    std::set<Protocol> allowed;
    for (auto p : {Protocol::OpenAI, Protocol::Anthropic, Protocol::Ollama})
        if (translatable || native(client, p, req.path)) allowed.insert(p);
    if (req.path == "/v1/messages/count_tokens") allowed = {Protocol::Anthropic};

    auto sel = router::select_backends(g_state, model, allowed, req.header("x-router-backend"), !passthrough_key.empty());
    if (sel.ordered.empty()) return fail(res, client, sel.status, sel.error);

    // Failover: move to the next server while nothing has been sent to the client.
    for (const auto& b : sel.ordered) {
        http::Url url;
        http::parse_url(b.base_url, url);
        bool direct = native(client, b.protocol, req.path);
        std::string path = direct ? req.path + (req.query.empty() ? "" : "?" + req.query) : translate::upstream_path(b.protocol);
        std::string payload = direct ? req.body : translate::upstream_request(b.protocol, chat).dump();

        Inflight inflight(b.id);
        http::ClientResponse up;
        if (!http::request(url, "POST", path, upstream_headers(req, b, passthrough_key), payload, 3, cfg.idle_timeout, up)) {
            inflight.error();
            std::fprintf(stderr, "[router] %s: %s\n", b.id.c_str(), up.error.c_str());
            if (up.error == "connect failed") continue;
            // The request may already be running on that server, so do not send it twice.
            return fail(res, client, 504, "server '" + b.id + "' did not respond in time");
        }
        auto& flow = inflight.s->flow;
        http::Headers extra{{"x-router-backend", b.id}};
        std::string type = up.headers.count("content-type") ? up.headers["content-type"] : "application/json";

        if (up.status != 200) {
            inflight.error();
            std::string text;
            up.read_all(text, 1u << 20);
            if (direct) {
                res.send(up.status, type, text, extra);
            } else {
                res.send(up.status, "application/json",
                         translate::error_body(client, up.status, "server '" + b.id + "' rejected the request: " + text.substr(0, 500)), extra);
            }
            return;
        }

        if (!stream) {
            std::string text;
            if (!up.read_all(text)) {
                inflight.error();
                return fail(res, client, 502, "incomplete response from server");
            }
            flow.from_backend += text.size();
            if (!direct) {
                Value v;
                translate::Result r;
                if (!json::parse(text, v) || !translate::parse_response(b.protocol, v, r))
                    return fail(res, client, 502, "unreadable response from server");
                text = translate::client_response(client, chat, r);
                type = "application/json";
            }
            if (res.send(200, type, text, extra)) flow.to_client += text.size();
            return;
        }

        translate::Streamer streamer(b.protocol, client, chat);
        if (!direct) type = streamer.content_type();
        if (!res.begin(200, type, extra)) return;
        auto emit = [&](const std::string& s) {
            if (!res.write(s)) return false;
            flow.to_client += s.size();
            return true;
        };
        if (!direct && !emit(streamer.start())) return;
        std::string chunk;
        while (up.body.next(chunk)) {
            flow.from_backend += chunk.size();
            if (!emit(direct ? chunk : streamer.feed(chunk))) return;  // client went away: drop upstream
            chunk.clear();
        }
        bool ok = up.body.complete();
        if (!ok) inflight.error();
        if (!direct && !emit(streamer.finish(ok))) return;
        if (ok || !direct) res.end();  // a cut passthrough stream stays unterminated on purpose
        return;
    }
    fail(res, client, 502, "could not connect to any suitable server");
}

void list_models(const http::Request& req, http::ResponseWriter& res) {
    Protocol client = client_protocol(req);
    // name -> (server id, loaded)
    std::map<std::string, std::pair<std::string, bool>> models;
    Value snapshot = router::state_json(g_state);
    for (const auto& s : snapshot["servers"].items()) {
        if (!s["enabled"].as_bool() || !s["reachable"].as_bool()) continue;
        for (const auto& m : s["models"].items()) {
            auto& slot = models[m["name"].as_string()];
            if (slot.first.empty()) slot.first = s["id"].as_string();
            slot.second = slot.second || m["loaded"].as_bool();
        }
    }
    auto list = Value::array();
    for (const auto& [name, info] : models) {
        if (req.path == "/api/ps" && !info.second) continue;
        if (client == Protocol::Ollama)
            list.push(Value::object().set("name", name).set("model", name).set("size", 0));
        else if (client == Protocol::Anthropic)
            list.push(Value::object().set("type", "model").set("id", name).set("display_name", name));
        else
            list.push(Value::object().set("id", name).set("object", "model").set("created", 0).set("owned_by", info.first));
    }
    if (client == Protocol::Ollama) return reply(res, 200, Value::object().set("models", list));
    if (client == Protocol::Anthropic) return reply(res, 200, Value::object().set("data", list).set("has_more", false));
    reply(res, 200, Value::object().set("object", "list").set("data", list));
}

void handle_api(const http::Request& req, http::ResponseWriter& res) {
    if (req.path == "/health") return reply(res, 200, Value::object().set("ok", true));
    if (req.path == "/" && req.method == "GET") {
        res.send(200, "text/plain", "Ollama is running");  // some Ollama clients probe this
        return;
    }
    auto cfg = g_state.cfg();
    Protocol client = client_protocol(req);
    std::string key = presented_key(req), passthrough_key;
    if (!router::key_matches(cfg->keys, key)) {
        if (!cfg->passthrough || key.empty()) return fail(res, client, 401, "invalid or missing API key");
        passthrough_key = key;  // only servers without an internal key will accept it
        if (req.method != "POST") return fail(res, client, 401, "a router API key is required for this endpoint");
    }
    const std::string& p = req.path;
    if (req.method == "GET") {
        if (p == "/v1/models" || p == "/api/tags" || p == "/api/ps") return list_models(req, res);
        if (p == "/api/version") return reply(res, 200, Value::object().set("version", "0.5.0"));
        if (p == "/router/state") return reply(res, 200, router::state_json(g_state));
    }
    if (req.method == "POST") {
        for (const char* route : {"/v1/chat/completions", "/v1/completions", "/v1/embeddings", "/v1/messages",
                                  "/v1/messages/count_tokens", "/api/chat", "/api/generate", "/api/embed",
                                  "/api/embeddings", "/api/show"})
            if (p == route) return proxy(req, res, *cfg, passthrough_key);
    }
    fail(res, client, 404, "unknown endpoint");
}

// The telemetry API: OpenAI-style, protected by TM- keys, on its own port.
void handle_telemetry(const http::Request& req, http::ResponseWriter& res) {
    if (req.path == "/health") return reply(res, 200, Value::object().set("ok", true));
    auto cfg = g_state.cfg();
    if (!cfg->telemetry_enabled) return fail(res, Protocol::OpenAI, 503, "telemetry is disabled");
    if (!router::key_matches(cfg->telemetry_keys, presented_key(req)))
        return fail(res, Protocol::OpenAI, 401, "invalid or missing telemetry API key");

    if (req.method == "POST" && req.path == "/v1/telemetry") {
        Value body;
        std::string err;
        if (!json::parse(req.body, body, &err)) return fail(res, Protocol::OpenAI, 400, "invalid JSON " + err);
        if (!router::ingest_telemetry(g_state, body, err)) return fail(res, Protocol::OpenAI, 404, err);
        return reply(res, 200, Value::object().set("object", "telemetry.ack").set("ok", true));
    }
    if (req.method == "GET" && (req.path == "/v1/models" || req.path.rfind("/v1/telemetry", 0) == 0)) {
        std::string want = req.path.rfind("/v1/telemetry/", 0) == 0 ? req.path.substr(14) : "";
        auto data = Value::array();
        Value one;
        Value snapshot = router::state_json(g_state);
        for (const auto& s : snapshot["servers"].items()) {
            auto o = Value::object().set("id", s["id"]).set("object", req.path == "/v1/models" ? "model" : "telemetry");
            if (req.path == "/v1/models") o.set("owned_by", "telemetry");
            else o.set("metrics", s["telemetry"]).set("overheating", s["overheating"]);
            if (s["id"].as_string() == want) one = o;
            data.push(o);
        }
        if (!want.empty()) {
            if (one.is_null()) return fail(res, Protocol::OpenAI, 404, "unknown node");
            return reply(res, 200, one);
        }
        return reply(res, 200, Value::object().set("object", "list").set("data", data));
    }
    fail(res, Protocol::OpenAI, 404, "unknown endpoint");
}
}  // namespace

int main(int argc, char** argv) {
    std::string path = "config.json";
    bool check = false, genkey = false, gen_tm = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--config" && i + 1 < argc) path = argv[++i];
        else if (a == "--check") check = true;
        else if (a == "--genkey") genkey = true;
        else if (a == "--gen-telemetry-key") gen_tm = true;
        else {
            std::printf("usage: ai-router [--config FILE] [--check] [--genkey] [--gen-telemetry-key]\n");
            return a == "--help" ? 0 : 2;
        }
    }
    router::Config cfg;
    std::string error;
    bool loaded = router::load_config(path, cfg, error);
    if (genkey || gen_tm) {
        std::printf("%s\n", (gen_tm ? router::generate_key("TM-", 32) : router::generate_key(cfg.key_prefix, cfg.key_hex)).c_str());
        return 0;
    }
    if (!loaded) {
        std::fprintf(stderr, "[config] %s\n", error.c_str());
        return 1;
    }
    if (check) {
        std::printf("configuration OK: %zu server(s), %zu api key(s)\n", cfg.backends.size(), cfg.keys.size());
        return 0;
    }
    for (const auto& k : cfg.keys)
        if (k.find("0123456789abcdef0123456789abcdef") != std::string::npos)
            std::fprintf(stderr, "[warning] the public example API key is active - replace it (ai-router --genkey)\n");

    http::global_init();
    int port = cfg.port, tm_port = cfg.telemetry_port;
    std::string host = cfg.host, tm_host = cfg.telemetry_host;
    bool telemetry = cfg.telemetry_enabled;
    g_state.apply(std::move(cfg));

    std::thread([] {
        for (;;) {
            router::probe_backends(g_state);
            std::this_thread::sleep_for(std::chrono::seconds(3));
        }
    }).detach();
    std::thread([] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            router::sample_flows(g_state);
        }
    }).detach();
    // Hot reload: keys, servers and routing apply live; listen ports need a restart.
    std::thread([path] {
        std::error_code ec;
        auto last = std::filesystem::last_write_time(path, ec);
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(2));
            auto now = std::filesystem::last_write_time(path, ec);
            if (ec || now == last) continue;
            last = now;
            router::Config next;
            std::string err;
            if (router::load_config(path, next, err)) {
                g_state.apply(std::move(next));
                std::fprintf(stderr, "[config] reloaded\n");
            } else {
                std::fprintf(stderr, "[config] reload rejected, keeping previous settings: %s\n", err.c_str());
            }
        }
    }).detach();

    if (telemetry) {
        std::thread([tm_host, tm_port] {
            if (!http::serve(tm_host, tm_port, handle_telemetry, 256 * 1024))
                std::fprintf(stderr, "[telemetry] cannot listen on %s:%d\n", tm_host.c_str(), tm_port);
        }).detach();
        std::fprintf(stderr, "[telemetry] API on %s:%d\n", tm_host.c_str(), tm_port);
    }
    std::fprintf(stderr, "[router] listening on %s:%d\n", host.c_str(), port);
    if (!http::serve(host, port, handle_api)) {
        std::fprintf(stderr, "[router] cannot listen on %s:%d\n", host.c_str(), port);
        return 1;
    }
}
