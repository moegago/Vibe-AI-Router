#include "core.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <random>
#include <sstream>
#include <thread>

#include "http.hpp"

namespace router {

const char* to_string(Protocol p) {
    switch (p) {
        case Protocol::OpenAI: return "openai";
        case Protocol::Anthropic: return "anthropic";
        default: return "ollama";
    }
}

std::int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

bool valid_key_format(const std::string& key, const std::string& prefix, int hex_len) {
    if (key.size() != prefix.size() + static_cast<std::size_t>(hex_len) || key.compare(0, prefix.size(), prefix) != 0)
        return false;
    return key.find_first_not_of("0123456789abcdefABCDEF", prefix.size()) == std::string::npos;
}

bool key_matches(const std::vector<std::string>& keys, const std::string& candidate) {
    bool found = false;
    for (const auto& k : keys) {
        if (k.size() != candidate.size()) continue;
        unsigned char diff = 0;
        for (std::size_t i = 0; i < k.size(); ++i) diff |= static_cast<unsigned char>(k[i] ^ candidate[i]);
        found |= diff == 0;
    }
    return found;
}

std::string generate_key(const std::string& prefix, int hex_len) {
    std::random_device rd;  // backed by the OS CSPRNG on supported platforms
    std::string out = prefix;
    const char* digits = "0123456789abcdef";
    for (int i = 0; i < hex_len; ++i) out += digits[rd() & 0xF];
    return out;
}

namespace {
std::vector<std::string> load_keys(const json::Value& auth, const std::string& prefix, int hex, const char* section) {
    std::vector<std::string> out;
    for (const auto& k : auth["api_keys"].items()) {
        if (valid_key_format(k.as_string(), prefix, hex)) out.push_back(k.as_string());
        else
            std::fprintf(stderr, "[config] ignoring %s api key: expected '%s' followed by %d hex characters\n",
                         section, prefix.c_str(), hex);
    }
    return out;
}
}  // namespace

bool load_config(const std::string& path, Config& c, std::string& error) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        error = "cannot open " + path;
        return false;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    json::Value root;
    if (!json::parse(ss.str(), root, &error)) return false;
    const auto& r = root["router"];
    if (!r.is_object()) {
        error = "missing \"router\" section";
        return false;
    }
    c.host = r["listen"]["host"].as_string(c.host);
    c.port = r["listen"]["port"].as_int(c.port);
    c.key_prefix = r["auth"]["key_prefix"].as_string(c.key_prefix);
    c.key_hex = std::clamp(r["auth"]["key_hex_length"].as_int(c.key_hex), 16, 512);
    c.keys = load_keys(r["auth"], c.key_prefix, c.key_hex, "router");
    c.passthrough = r["auth"]["allow_passthrough_keys"].as_bool(false);

    const auto& rt = r["routing"];
    c.strategy = rt["strategy"].as_string(c.strategy);
    c.prefer_loaded = rt["prefer_loaded_model"].as_bool(true);
    const auto& w = rt["weights"];
    c.w_loaded = w["model_already_loaded"].as_number(c.w_loaded);
    c.w_load = w["load"].as_number(c.w_load);
    c.w_temp = w["temperature"].as_number(c.w_temp);
    c.w_specs = w["pc_specs"].as_number(c.w_specs);
    const auto& t = rt["thresholds"];
    c.max_gpu_temp = t["max_gpu_temp_c"].as_number(c.max_gpu_temp);
    c.max_cpu_temp = t["max_cpu_temp_c"].as_number(c.max_cpu_temp);
    c.max_load = t["max_load_percent"].as_number(c.max_load);
    c.stale_seconds = t["telemetry_stale_seconds"].as_number(c.stale_seconds);
    c.streaming = rt["streaming"]["enabled"].as_bool(true);
    c.idle_timeout = std::clamp(rt["streaming"]["idle_timeout_seconds"].as_int(c.idle_timeout), 1, 3600);

    std::set<std::string> ids;
    for (const auto& b : r["backends"].items()) {
        Backend be;
        be.id = b["id"].as_string();
        be.name = b["name"].as_string(be.id);
        std::string proto = b["protocol"].as_string("ollama");
        if (proto == "openai") be.protocol = Protocol::OpenAI;
        else if (proto == "anthropic") be.protocol = Protocol::Anthropic;
        else if (proto == "ollama") be.protocol = Protocol::Ollama;
        else {
            error = "backend '" + be.id + "': unknown protocol '" + proto + "'";
            return false;
        }
        be.base_url = b["base_url"].as_string();
        be.api_key = b["internal_api_key"].as_string();
        be.enabled = b["enabled"].as_bool(true);
        const auto& s = b["specs"];
        be.cpu_cores = s["cpu_cores"].as_int(0);
        be.ram_gb = s["ram_gb"].as_number(0);
        be.gpu_name = s["gpu_name"].as_string();
        be.vram_gb = s["vram_gb"].as_number(0);
        be.compute_tier = s["compute_tier"].as_int(1);
        http::Url url;
        if (be.id.empty() || !ids.insert(be.id).second) {
            error = "every backend needs a unique \"id\"";
            return false;
        }
        if (!http::parse_url(be.base_url, url)) {
            error = "backend '" + be.id + "': base_url must be http://host[:port] (TLS backends are not supported)";
            return false;
        }
        c.backends.push_back(std::move(be));
    }

    const auto& tm = root["telemetry"];
    c.telemetry_enabled = tm["enabled"].as_bool(false);
    c.telemetry_host = tm["listen"]["host"].as_string(c.telemetry_host);
    c.telemetry_port = tm["listen"]["port"].as_int(c.telemetry_port);
    c.telemetry_keys = load_keys(tm["auth"], tm["auth"]["key_prefix"].as_string("TM-"),
                                 std::clamp(tm["auth"]["key_hex_length"].as_int(32), 16, 512), "telemetry");
    return true;
}

std::shared_ptr<const Config> State::cfg() {
    std::lock_guard lock(mutex);
    return config;
}

void State::apply(Config next) {
    std::lock_guard lock(mutex);
    config = std::make_shared<const Config>(std::move(next));
    for (const auto& b : config->backends) backend(b.id);
}

std::shared_ptr<BackendState> State::backend(const std::string& id) {
    auto& slot = backends[id];
    if (!slot) slot = std::make_shared<BackendState>();
    return slot;
}

std::string model_key(Protocol p, const std::string& model) {
    if (p == Protocol::Ollama && model.find(':') == std::string::npos) return model + ":latest";
    return model;
}

namespace {
bool fresh(const Telemetry& t, const Config& c) {
    return t.received_ms > 0 && static_cast<double>(now_ms() - t.received_ms) <= c.stale_seconds * 1000.0;
}

std::string overheat_reason(const Telemetry& t, const Config& c) {
    if (!fresh(t, c)) return "";
    char buf[96];
    if (t.gpu_temp && *t.gpu_temp >= c.max_gpu_temp) {
        std::snprintf(buf, sizeof buf, "GPU %.0f C (limit %.0f C)", *t.gpu_temp, c.max_gpu_temp);
        return buf;
    }
    if (t.cpu_temp && *t.cpu_temp >= c.max_cpu_temp) {
        std::snprintf(buf, sizeof buf, "CPU %.0f C (limit %.0f C)", *t.cpu_temp, c.max_cpu_temp);
        return buf;
    }
    return "";
}

bool is_loaded(const Backend& b, const BackendState& s, const std::string& model) {
    auto key = model_key(b.protocol, model);
    if (s.loaded.count(key)) return true;
    for (const auto& m : s.telemetry.loaded_models)
        if (model_key(b.protocol, m) == key) return true;
    return false;
}

double ratio(double v, double max) { return max > 0 ? v / max : 0; }
}  // namespace

Selection select_backends(State& state, const std::string& model, const std::set<Protocol>& allowed,
                          const std::string& pin, bool passthrough_only) {
    std::lock_guard lock(state.mutex);
    const Config& c = *state.config;
    double max_tier = 0, max_vram = 0, max_ram = 0, max_cores = 0;
    for (const auto& b : c.backends) {
        max_tier = std::max<double>(max_tier, b.compute_tier);
        max_vram = std::max(max_vram, b.vram_gb);
        max_ram = std::max(max_ram, b.ram_gb);
        max_cores = std::max<double>(max_cores, b.cpu_cores);
    }

    Selection sel;
    Decision d;
    d.at_unix = static_cast<std::int64_t>(std::time(nullptr));
    d.model = model;
    std::vector<std::pair<double, Backend>> scored;
    bool model_exists = false, protocol_blocked = false;

    for (const auto& b : c.backends) {
        if (!pin.empty() && b.id != pin) continue;
        auto s = state.backend(b.id);
        auto skip = [&](const std::string& why) { d.notes.emplace_back(b.id, why); };
        if (!b.enabled) { skip("disabled"); continue; }
        if (s->probed && !s->reachable) { skip("unreachable"); continue; }
        if (!model.empty() && s->probed && !s->models.count(model_key(b.protocol, model))) {
            skip("model not available");
            continue;
        }
        model_exists = true;
        if (!allowed.count(b.protocol)) {
            protocol_blocked = true;
            skip("protocol cannot serve this request");
            continue;
        }
        if (passthrough_only && !b.api_key.empty()) { skip("requires a router api key"); continue; }
        auto hot = overheat_reason(s->telemetry, c);
        if (!hot.empty()) { skip("overheating: " + hot); continue; }

        const Telemetry& t = s->telemetry;
        bool live = fresh(t, c);
        double load = -1;
        if (live && (t.cpu_load || t.gpu_load)) load = std::max(t.cpu_load.value_or(0), t.gpu_load.value_or(0));
        if (load >= c.max_load) { skip("load above threshold"); continue; }

        // Each in-flight request counts as extra load so bursts spread out between telemetry samples.
        double load_score = std::max(0.0, ((load < 0 ? 50.0 : 100.0 - load) - s->inflight * 10.0) / 100.0);
        double temp_score = 0.5;
        if (live && (t.gpu_temp || t.cpu_temp)) {
            double worst = 1.0;
            if (t.gpu_temp) worst = std::min(worst, (c.max_gpu_temp - *t.gpu_temp) / std::max(1.0, c.max_gpu_temp - 30));
            if (t.cpu_temp) worst = std::min(worst, (c.max_cpu_temp - *t.cpu_temp) / std::max(1.0, c.max_cpu_temp - 30));
            temp_score = std::clamp(worst, 0.0, 1.0);
        }
        double specs = 0.5 * ratio(b.compute_tier, max_tier) + 0.3 * ratio(b.vram_gb, max_vram) +
                       0.1 * ratio(b.ram_gb, max_ram) + 0.1 * ratio(b.cpu_cores, max_cores);
        bool loaded = !model.empty() && is_loaded(b, *s, model);
        auto size = s->model_size_gb.find(model_key(b.protocol, model));
        if (!loaded && size != s->model_size_gb.end() && b.vram_gb > 0 && size->second > b.vram_gb) specs *= 0.3;

        double score = (c.prefer_loaded && loaded ? c.w_loaded : 0.0) + c.w_load * load_score +
                       c.w_temp * temp_score + c.w_specs * specs;
        char note[96];
        std::snprintf(note, sizeof note, "score %.3f%s%s", score, loaded ? ", loaded" : "", live ? "" : ", no telemetry");
        d.notes.emplace_back(b.id, note);
        scored.emplace_back(score, b);
    }

    std::stable_sort(scored.begin(), scored.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (auto& [score, b] : scored) sel.ordered.push_back(std::move(b));
    if (!sel.ordered.empty()) {
        d.chosen = sel.ordered.front().id;
    } else if (!model_exists) {
        bool any_reachable = false;
        for (const auto& b : c.backends) any_reachable |= b.enabled && state.backend(b.id)->reachable;
        sel.status = any_reachable ? 404 : 503;
        sel.error = any_reachable ? "model '" + model + "' is not available on any server" : "no server is reachable";
    } else {
        sel.status = protocol_blocked ? 400 : 503;
        sel.error = protocol_blocked
                        ? "this request uses features that only a server with a matching protocol can handle"
                        : "no server can take this request right now (overloaded, overheating or unavailable)";
    }
    state.decisions.push_front(std::move(d));
    if (state.decisions.size() > 20) state.decisions.pop_back();
    return sel;
}

namespace {
void probe_one(State& state, const Backend& b) {
    http::Url url;
    if (!http::parse_url(b.base_url, url)) return;
    http::Headers h;
    if (b.protocol == Protocol::Anthropic) {
        h["x-api-key"] = b.api_key;
        h["anthropic-version"] = "2023-06-01";
    } else if (!b.api_key.empty()) {
        h["authorization"] = "Bearer " + b.api_key;
    }
    auto get = [&](const std::string& path, json::Value& out) {
        http::ClientResponse res;
        std::string body;
        return http::request(url, "GET", path, h, "", 2, 5, res) && res.status == 200 &&
               res.read_all(body, 4u << 20) && json::parse(body, out);
    };

    std::set<std::string> models, loaded;
    std::map<std::string, double> sizes;
    json::Value v;
    bool ok;
    if (b.protocol == Protocol::Ollama) {
        ok = get("/api/tags", v);
        for (const auto& m : v["models"].items()) {
            auto name = m["name"].as_string();
            models.insert(name);
            sizes[name] = m["size"].as_number() / 1e9;
        }
        json::Value ps;
        if (ok && get("/api/ps", ps))
            for (const auto& m : ps["models"].items()) loaded.insert(m["name"].as_string());
    } else {
        ok = get("/v1/models", v);
        for (const auto& m : v["data"].items()) models.insert(m["id"].as_string());
        loaded = models;  // vLLM-style servers keep every served model in memory
    }

    std::lock_guard lock(state.mutex);
    auto s = state.backend(b.id);
    s->probed = true;
    s->reachable = ok;
    s->models = std::move(models);
    s->loaded = std::move(loaded);
    s->model_size_gb = std::move(sizes);
}

void push_history(std::deque<double>& h, double v) {
    h.push_back(v);
    if (h.size() > 60) h.pop_front();
}

json::Value history_json(const std::deque<double>& h) {
    auto a = json::Value::array();
    for (double v : h) a.push(static_cast<long long>(v));
    return a;
}

json::Value opt(const std::optional<double>& v) { return v ? json::Value(*v) : json::Value(); }
}  // namespace

void probe_backends(State& state) {
    auto c = state.cfg();
    std::vector<std::thread> threads;
    for (const auto& b : c->backends)
        if (b.enabled) threads.emplace_back([&state, b] { probe_one(state, b); });
    for (auto& t : threads) t.join();
}

void sample_flows(State& state) {
    std::lock_guard lock(state.mutex);
    double total = 0;
    for (auto& [id, s] : state.backends) {
        std::uint64_t from = s->flow.from_backend.load(), to = s->flow.to_client.load();
        s->from_bps = static_cast<double>(from - s->last_from) * 8;
        s->to_bps = static_cast<double>(to - s->last_to) * 8;
        s->last_from = from;
        s->last_to = to;
        push_history(s->from_history, s->from_bps);
        push_history(s->to_history, s->to_bps);
        total += s->to_bps;
    }
    state.total_bps = total;
    push_history(state.total_history, total);
}

bool ingest_telemetry(State& state, const json::Value& v, std::string& error) {
    std::string id = v["node_id"].as_string();
    std::lock_guard lock(state.mutex);
    bool known = false;
    for (const auto& b : state.config->backends) known |= b.id == id;
    if (!known) {
        error = "unknown node_id '" + id + "'";
        return false;
    }
    Telemetry t;
    t.received_ms = now_ms();
    auto num = [&](const char* k) {
        return v[k].is_number() ? std::optional<double>(v[k].as_number()) : std::nullopt;
    };
    t.cpu_load = num("cpu_load_percent");
    t.gpu_load = num("gpu_load_percent");
    t.cpu_temp = num("cpu_temp_c");
    t.gpu_temp = num("gpu_temp_c");
    t.vram_used_gb = num("vram_used_gb");
    t.vram_total_gb = num("vram_total_gb");
    t.rx_bps = num("net_rx_bps");
    t.tx_bps = num("net_tx_bps");
    for (const auto& m : v["loaded_models"].items())
        if (m.is_string() && t.loaded_models.size() < 64) t.loaded_models.push_back(m.as_string());
    state.backend(id)->telemetry = std::move(t);
    return true;
}

json::Value telemetry_json(const Telemetry& t, const Config& c) {
    auto o = json::Value::object();
    o.set("fresh", fresh(t, c));
    o.set("age_seconds", t.received_ms ? json::Value((now_ms() - t.received_ms) / 1000.0) : json::Value());
    o.set("cpu_load_percent", opt(t.cpu_load)).set("gpu_load_percent", opt(t.gpu_load));
    o.set("cpu_temp_c", opt(t.cpu_temp)).set("gpu_temp_c", opt(t.gpu_temp));
    o.set("vram_used_gb", opt(t.vram_used_gb)).set("vram_total_gb", opt(t.vram_total_gb));
    o.set("net_rx_bps", opt(t.rx_bps)).set("net_tx_bps", opt(t.tx_bps));
    return o;
}

json::Value state_json(State& state) {
    std::lock_guard lock(state.mutex);
    const Config& c = *state.config;
    auto servers = json::Value::array();
    for (const auto& b : c.backends) {
        auto s = state.backend(b.id);
        auto o = json::Value::object();
        o.set("id", b.id).set("name", b.name).set("protocol", to_string(b.protocol)).set("base_url", b.base_url);
        o.set("enabled", b.enabled).set("reachable", b.enabled && s->reachable);
        o.set("specs", json::Value::object()
                           .set("cpu_cores", b.cpu_cores)
                           .set("ram_gb", b.ram_gb)
                           .set("gpu_name", b.gpu_name)
                           .set("vram_gb", b.vram_gb)
                           .set("compute_tier", b.compute_tier));
        auto models = json::Value::array();
        for (const auto& m : s->models)
            models.push(json::Value::object().set("name", m).set("loaded", is_loaded(b, *s, m)));
        o.set("models", models);
        o.set("telemetry", telemetry_json(s->telemetry, c));
        auto hot = overheat_reason(s->telemetry, c);
        o.set("overheating", !hot.empty()).set("overheat_reason", hot);
        o.set("inflight", s->inflight);
        o.set("requests", static_cast<unsigned long long>(s->requests));
        o.set("errors", static_cast<unsigned long long>(s->errors));
        o.set("flow", json::Value::object()
                          .set("from_server_bps", s->from_bps)
                          .set("to_client_bps", s->to_bps)
                          .set("from_server_history", history_json(s->from_history))
                          .set("to_client_history", history_json(s->to_history)));
        servers.push(o);
    }
    auto decisions = json::Value::array();
    for (const auto& d : state.decisions) {
        auto notes = json::Value::array();
        for (const auto& [id, note] : d.notes) notes.push(json::Value::object().set("server", id).set("note", note));
        decisions.push(json::Value::object()
                           .set("at", static_cast<long long>(d.at_unix))
                           .set("model", d.model)
                           .set("chosen", d.chosen)
                           .set("candidates", notes));
    }
    return json::Value::object()
        .set("servers", servers)
        .set("outgoing", json::Value::object().set("bps", state.total_bps).set("history", history_json(state.total_history)))
        .set("decisions", decisions)
        .set("thresholds", json::Value::object()
                               .set("max_gpu_temp_c", c.max_gpu_temp)
                               .set("max_cpu_temp_c", c.max_cpu_temp)
                               .set("max_load_percent", c.max_load));
}

}  // namespace router
