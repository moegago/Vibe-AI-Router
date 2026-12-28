# ai-router

Load, temperature and hardware aware router for OpenAI, Anthropic and Ollama APIs.

| Part | Language | Folder |
|---|---|---|
| Router and telemetry API | C++20, no third-party libraries | `router/` |
| Telemetry transmitter (separate app) | C11 | `telemetry/` |
| Web UI | Python 3 (standard library) + HTML/CSS/JS | `webui/` |

## Quick start

1. Install a C++20 compiler, CMake 3.16+, Python 3.8+ and an OpenSSH client.
   - Debian/Ubuntu: `apt install g++ cmake python3 openssh-client`
   - Fedora/RHEL: `dnf install gcc-c++ cmake python3 openssh-clients`
   - Arch: `pacman -S gcc cmake python openssh`
   - FreeBSD: `pkg install cmake python3`
   - Windows: Visual Studio Build Tools (or MinGW-w64), CMake, Python
2. Edit `config.json` (backend addresses, keys, `web_ui.access_password`).
3. Replace the public example keys: `build/ai-router --genkey` and `--gen-telemetry-key`.
4. Run `./start.sh` (Linux, FreeBSD) or `start.bat` (Windows).
5. Open `http://<router-ip>:8081/ui`. Without `access_password`, a one-time password is printed in the console.

On each model server build only the transmitter:

    cmake -S telemetry -B build-tm && cmake --build build-tm
    ./build-tm/ai-telemetry --config config.json --node-id node-gpu-01 \
        --ingest-url http://<router-ip>:9100/v1/telemetry --backend-url http://127.0.0.1:11434

`--once` prints one sample without sending it.

## API

Router (port 8080), key via `Authorization: Bearer` or `x-api-key`:

- OpenAI: `/v1/chat/completions`, `/v1/completions`, `/v1/embeddings`, `/v1/models`
- Anthropic: `/v1/messages`, `/v1/messages/count_tokens`
- Ollama: `/api/chat`, `/api/generate`, `/api/embed`, `/api/tags`, `/api/ps`, `/api/show`
- `/router/state`; optional request header `X-Router-Backend: <id>` pins a server

Telemetry (port 9100, `TM-` key): `POST /v1/telemetry`, `GET /v1/telemetry[/<node>]`, `GET /v1/models`.
It is served by the router, as `router_ingest_url` in the config points at it.

### Protocol translation

When client and server speak the same protocol (or OpenAI to Ollama), the request is forwarded unchanged.
Otherwise **plain text chat** is translated, streaming included. Requests with tools, images or
structured output are only sent to a server that speaks the client's protocol.

## Routing

Servers that are disabled, unreachable, lack the model, are too hot or too loaded are excluded.
The rest are scored:

    score = w_loaded*loaded + w_load*free_capacity + w_temp*temp_headroom + w_specs*specs

Requests in flight count as extra load. Telemetry older than `telemetry_stale_seconds` is ignored
(neutral score), so a server without a transmitter is still usable but not protected from overheating.
If a server refuses the connection, the next one is tried.

## Configuration

One `config.json`. Servers, keys and routing reload live; ports and `telemetry.enabled` need a restart.
Optional additions to the base schema:

- `web_ui.access_password` - UI login (or env `AI_ROUTER_UI_PASSWORD`)
- `web_ui.ssh` - `enabled`, `default_user`, `extra_hosts` (backend hosts are always allowed)
- `telemetry.transmitter.local_backend_url` - model server address as seen from the node

`web_ui.enabled` accepts `true`/`false` or `"y"`/`"n"`.
`allow_passthrough_keys` forwards unknown keys, only to servers that have no `internal_api_key`.

## Security

Everything is plain HTTP. Keep it on a trusted LAN or VPN, or put a TLS reverse proxy in front.
Anyone with the UI password can use the models, edit the configuration and open SSH logins.
Set `allow_config_editing` or `ssh.enabled` to `false` if you do not need them.
Backend `base_url` must be `http://`; HTTPS upstreams are not supported.

## Platform notes

- Tested on Debian 12. Windows was cross-compiled with MinGW-w64 but not run; MSVC and FreeBSD are untested.
- CPU temperature: Linux (hwmon), FreeBSD (load `coretemp` or `amdtemp`); not available on Windows.
- GPU metrics: NVIDIA through `nvidia-smi`; AMD through sysfs on Linux only.
- Web terminal on Windows: `pip install pywinpty` for password logins, otherwise key logins only.

## Tests

    cmake -S . -B build && cmake --build build && python3 tests/integration.py build
