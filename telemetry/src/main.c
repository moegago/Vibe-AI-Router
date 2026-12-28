/* ai-telemetry: runs on each model server and pushes its health to the router. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "platform.h"
#include "tjson.h"

typedef struct {
    char node_id[128], ingest_url[512], api_key[600], backend_url[512], backend_key[512], protocol[16];
    int enabled, interval_ms, cpu_temp, gpu_temp, cpu_load, gpu_load, models, flow;
} settings;

static char *read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    char *data;
    size_t n;
    if (!f) return NULL;
    data = malloc(1 << 20);
    if (!data) {
        fclose(f);
        return NULL;
    }
    n = fread(data, 1, (1 << 20) - 1, f);
    data[n] = '\0';
    fclose(f);
    return data;
}

static int load_settings(const char *path, const char *node_override, settings *s) {
    char *doc = read_file(path);
    const char *tm, *tx, *b;
    if (!doc) {
        fprintf(stderr, "cannot open %s\n", path);
        return 0;
    }
    memset(s, 0, sizeof *s);
    tm = tj_get(doc, "telemetry");
    tx = tj_get(tm, "transmitter");
    if (!tx) {
        fprintf(stderr, "%s: missing telemetry.transmitter section\n", path);
        free(doc);
        return 0;
    }
    s->enabled = tj_bool(tj_get(tm, "enabled"), 0);
    tj_string(tj_get(tx, "node_id"), s->node_id, sizeof s->node_id);
    if (node_override) snprintf(s->node_id, sizeof s->node_id, "%s", node_override);
    tj_string(tj_get(tx, "router_ingest_url"), s->ingest_url, sizeof s->ingest_url);
    tj_string(tj_first(tj_get(tj_get(tm, "auth"), "api_keys")), s->api_key, sizeof s->api_key);
    s->interval_ms = (int)tj_number(tj_get(tx, "poll_interval_ms"), 2000);
    if (s->interval_ms < 250) s->interval_ms = 250;
    s->cpu_temp = tj_bool(tj_get(tx, "collect_cpu_temp"), 1);
    s->gpu_temp = tj_bool(tj_get(tx, "collect_gpu_temp"), 1);
    s->cpu_load = tj_bool(tj_get(tx, "collect_cpu_load"), 1);
    s->gpu_load = tj_bool(tj_get(tx, "collect_gpu_load"), 1);
    s->models = tj_bool(tj_get(tx, "collect_loaded_models"), 1);
    s->flow = tj_bool(tj_get(tx, "collect_data_flow_bps"), 1);

    /* The model server on this machine is described by the router backend with the same id. */
    for (b = tj_first(tj_get(tj_get(doc, "router"), "backends")); b; b = tj_next(b)) {
        char id[128] = "";
        tj_string(tj_get(b, "id"), id, sizeof id);
        if (strcmp(id, s->node_id) != 0) continue;
        tj_string(tj_get(b, "base_url"), s->backend_url, sizeof s->backend_url);
        tj_string(tj_get(b, "internal_api_key"), s->backend_key, sizeof s->backend_key);
        tj_string(tj_get(b, "protocol"), s->protocol, sizeof s->protocol);
    }
    tj_string(tj_get(tx, "local_backend_url"), s->backend_url, sizeof s->backend_url);
    free(doc);
    return 1;
}

static void append(char *out, size_t size, const char *fmt, const char *a, double v) {
    size_t n = strlen(out);
    if (n + 1 >= size) return;
    if (a) snprintf(out + n, size - n, fmt, a);
    else snprintf(out + n, size - n, fmt, v);
}

static void number_field(char *out, size_t size, const char *name, int wanted, double v) {
    append(out, size, ",\"%s\":", name, 0);
    if (wanted && v >= 0) append(out, size, "%.1f", NULL, v);
    else append(out, size, "%s", "null", 0);
}

static void escape(const char *in, char *out, size_t size) {
    size_t n = 0;
    for (; *in && n + 2 < size; in++) {
        if (*in == '"' || *in == '\\') out[n++] = '\\';
        if ((unsigned char)*in >= 0x20) out[n++] = *in;
    }
    out[n] = '\0';
}

static void loaded_models(const settings *s, char *out, size_t size) {
    static char body[65536];
    int ollama = strcmp(s->protocol, "openai") != 0 && strcmp(s->protocol, "anthropic") != 0;
    const char *m;
    int first = 1;
    append(out, size, "%s", ",\"loaded_models\":[", 0);
    if (s->models && s->backend_url[0] &&
        plat_http(s->backend_url, "GET", ollama ? "/api/ps" : "/v1/models", s->backend_key, NULL, body,
                  sizeof body) == 200) {
        for (m = tj_first(tj_get(body, ollama ? "models" : "data")); m; m = tj_next(m)) {
            char name[200], safe[420];
            if (!tj_string(tj_get(m, ollama ? "name" : "id"), name, sizeof name)) continue;
            escape(name, safe, sizeof safe);
            if (!first) append(out, size, "%s", ",", 0);
            append(out, size, "\"%s\"", safe, 0);
            first = 0;
        }
    }
    append(out, size, "%s", "]", 0);
}

int main(int argc, char **argv) {
    const char *config = "config.json", *node = NULL, *ingest = NULL, *backend = NULL;
    unsigned long long rx = 0, tx = 0, prev_rx = 0, prev_tx = 0;
    double prev_time = 0;
    int once = 0, i, last_status = 0;
    settings s;
    static char payload[32768];

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--config") && i + 1 < argc) config = argv[++i];
        else if (!strcmp(argv[i], "--node-id") && i + 1 < argc) node = argv[++i];
        else if (!strcmp(argv[i], "--ingest-url") && i + 1 < argc) ingest = argv[++i];
        else if (!strcmp(argv[i], "--backend-url") && i + 1 < argc) backend = argv[++i];
        else if (!strcmp(argv[i], "--once")) once = 1;
        else {
            printf("usage: ai-telemetry [--config FILE] [--node-id ID] [--ingest-url URL] [--backend-url URL] [--once]\n");
            return strcmp(argv[i], "--help") ? 2 : 0;
        }
    }
    if (!load_settings(config, node, &s)) return 1;
    if (ingest) snprintf(s.ingest_url, sizeof s.ingest_url, "%s", ingest);
    if (backend) snprintf(s.backend_url, sizeof s.backend_url, "%s", backend);
    if (getenv("TM_API_KEY")) snprintf(s.api_key, sizeof s.api_key, "%s", getenv("TM_API_KEY"));
    if (!s.enabled && !once) {
        fprintf(stderr, "telemetry.enabled is false; nothing to do\n");
        return 0;
    }
    if (!once && (!s.node_id[0] || !s.api_key[0] || strncmp(s.ingest_url, "http://", 7))) {
        fprintf(stderr, "node_id, an api key and an http:// router_ingest_url are required\n");
        return 1;
    }

    plat_init();
    plat_cpu_load(); /* prime the delta counters */
    if (plat_net_bytes(&prev_rx, &prev_tx)) prev_time = plat_now_s();
    plat_sleep_ms(500);
    if (!once) fprintf(stderr, "[telemetry] %s -> %s every %d ms\n", s.node_id, s.ingest_url, s.interval_ms);

    for (;;) {
        gpu_info gpu = {-1, -1, -1, -1};
        double rx_bps = -1, tx_bps = -1, cpu = plat_cpu_load(), now;
        char safe_id[260];
        int status;

        if (s.gpu_load || s.gpu_temp) plat_gpu(&gpu);
        if (plat_net_bytes(&rx, &tx)) {
            now = plat_now_s();
            if (prev_time > 0 && now > prev_time && rx >= prev_rx && tx >= prev_tx) {
                rx_bps = (double)(rx - prev_rx) * 8.0 / (now - prev_time);
                tx_bps = (double)(tx - prev_tx) * 8.0 / (now - prev_time);
            }
            prev_rx = rx;
            prev_tx = tx;
            prev_time = now;
        }

        escape(s.node_id, safe_id, sizeof safe_id);
        snprintf(payload, sizeof payload, "{\"node_id\":\"%s\"", safe_id);
        number_field(payload, sizeof payload, "cpu_load_percent", s.cpu_load, cpu);
        number_field(payload, sizeof payload, "gpu_load_percent", s.gpu_load, gpu.load);
        number_field(payload, sizeof payload, "cpu_temp_c", s.cpu_temp, s.cpu_temp ? plat_cpu_temp() : -1);
        number_field(payload, sizeof payload, "gpu_temp_c", s.gpu_temp, gpu.temp);
        number_field(payload, sizeof payload, "vram_used_gb", 1, gpu.vram_used_gb);
        number_field(payload, sizeof payload, "vram_total_gb", 1, gpu.vram_total_gb);
        number_field(payload, sizeof payload, "net_rx_bps", s.flow, rx_bps);
        number_field(payload, sizeof payload, "net_tx_bps", s.flow, tx_bps);
        loaded_models(&s, payload, sizeof payload - 2);
        strcat(payload, "}");

        if (once) {
            puts(payload);
            return 0;
        }
        status = plat_http(s.ingest_url, "POST", "", s.api_key, payload, NULL, 0);
        if (status != last_status) { /* log changes only */
            if (status == 200) fprintf(stderr, "[telemetry] router accepted data\n");
            else fprintf(stderr, "[telemetry] send failed (status %d)\n", status);
            last_status = status;
        }
        plat_sleep_ms(s.interval_ms);
    }
}
