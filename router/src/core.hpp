// Configuration, live backend state and routing decisions.
#pragma once
#include <atomic>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "json.hpp"

namespace router {

enum class Protocol { OpenAI, Anthropic, Ollama };
const char* to_string(Protocol p);

struct Backend {
    std::string id, name, base_url, api_key;
    Protocol protocol = Protocol::Ollama;
    bool enabled = true;
    int cpu_cores = 0, compute_tier = 1;
    double ram_gb = 0, vram_gb = 0;
    std::string gpu_name;
};

struct Config {
    std::string host = "0.0.0.0";
    int port = 8080;
    std::string key_prefix = "moeg-";
    int key_hex = 128;
    std::vector<std::string> keys;
    bool passthrough = false;

    std::string strategy = "weighted_score";
    bool prefer_loaded = true;
    double w_loaded = 0.40, w_load = 0.25, w_temp = 0.20, w_specs = 0.15;
    double max_gpu_temp = 85, max_cpu_temp = 90, max_load = 95, stale_seconds = 15;
    bool streaming = true;
    int idle_timeout = 120;

    std::vector<Backend> backends;

    bool telemetry_enabled = true;
    std::string telemetry_host = "0.0.0.0";
    int telemetry_port = 9100;
    std::vector<std::string> telemetry_keys;
};

bool load_config(const std::string& path, Config& out, std::string& error);
bool valid_key_format(const std::string& key, const std::string& prefix, int hex_len);
bool key_matches(const std::vector<std::string>& keys, const std::string& candidate);  // constant time
std::string generate_key(const std::string& prefix, int hex_len);

struct Telemetry {
    std::int64_t received_ms = 0;  // steady clock; 0 = never
    std::optional<double> cpu_load, gpu_load, cpu_temp, gpu_temp, vram_used_gb, vram_total_gb, rx_bps, tx_bps;
    std::vector<std::string> loaded_models;
};

struct Flow {
    std::atomic<std::uint64_t> from_backend{0}, to_client{0};
};

struct BackendState {
    // Guarded by State::mutex
    bool probed = false, reachable = false;
    std::set<std::string> models, loaded;
    std::map<std::string, double> model_size_gb;
    Telemetry telemetry;
    int inflight = 0;
    std::uint64_t requests = 0, errors = 0;
    std::uint64_t last_from = 0, last_to = 0;
    double from_bps = 0, to_bps = 0;
    std::deque<double> from_history, to_history;
    // Lock free
    Flow flow;
};

struct Decision {
    std::int64_t at_unix = 0;
    std::string model, chosen;
    std::vector<std::pair<std::string, std::string>> notes;  // backend id -> score or exclusion reason
};

struct State {
    std::mutex mutex;
    std::shared_ptr<const Config> config;
    std::map<std::string, std::shared_ptr<BackendState>> backends;
    std::deque<Decision> decisions;
    std::deque<double> total_history;
    double total_bps = 0;

    std::shared_ptr<const Config> cfg();
    void apply(Config next);
    std::shared_ptr<BackendState> backend(const std::string& id);  // caller holds mutex
};

std::int64_t now_ms();
std::string model_key(Protocol p, const std::string& model);

struct Selection {
    std::vector<Backend> ordered;  // best first
    int status = 0;                // set when ordered is empty
    std::string error;
};
// `allowed` lists the protocols able to serve this request; `pin` forces one backend id.
Selection select_backends(State& state, const std::string& model, const std::set<Protocol>& allowed,
                          const std::string& pin, bool passthrough_only);

void probe_backends(State& state);  // one round, in parallel
void sample_flows(State& state);    // call once per second
bool ingest_telemetry(State& state, const json::Value& body, std::string& error);
json::Value telemetry_json(const Telemetry& t, const Config& c);
json::Value state_json(State& state);

}  // namespace router
