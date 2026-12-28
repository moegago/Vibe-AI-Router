#!/usr/bin/env python3
"""Web UI backend for ai-router. Standard library only.

The router API key stays on this server; browsers authenticate with a UI password.
"""
import argparse
import base64
import copy
import hmac
import http.client
import json
import os
import re
import secrets
import sys
import tempfile
import threading
import time
from http import HTTPStatus
from http.cookies import SimpleCookie
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlsplit

import terminal

STATIC = os.path.join(os.path.dirname(os.path.abspath(__file__)), "static")
ASSETS = {
    "": ("index.html", "text/html; charset=utf-8"),
    "app.js": ("app.js", "text/javascript; charset=utf-8"),
    "style.css": ("style.css", "text/css; charset=utf-8"),
    "vendor/xterm.js": ("vendor/xterm.js", "text/javascript; charset=utf-8"),
    "vendor/xterm.css": ("vendor/xterm.css", "text/css; charset=utf-8"),
}
KEEP = "__KEEP__"
SESSION_TTL = 12 * 3600
MAX_BODY = 4 * 1024 * 1024
USER_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_.\\-]{0,63}$")


def flag(value, default=False):
    """Accepts true/false as well as y/n style switches."""
    if value is None:
        return default
    if isinstance(value, str):
        return value.strip().lower() in ("y", "yes", "true", "on", "1")
    return bool(value)


class Config:
    def __init__(self, path):
        self.path = os.path.abspath(path)
        self.lock = threading.RLock()
        self._stamp = None
        self._data = None
        self.load()

    def load(self):
        with self.lock:
            stamp = os.stat(self.path).st_mtime_ns
            if stamp != self._stamp:
                try:
                    with open(self.path, encoding="utf-8-sig") as f:
                        data = json.load(f)
                    self._data, self._stamp = data, stamp
                except ValueError:
                    if self._data is None:
                        raise
            return self._data

    def redacted(self):
        data = copy.deepcopy(self.load())
        for section in ("router", "telemetry"):
            auth = data.get(section, {}).get("auth", {})
            if "api_keys" in auth:
                auth["api_keys"] = [f"{KEEP}:{i}" for i in range(len(auth["api_keys"]))]
        for backend in data.get("router", {}).get("backends", []):
            if backend.get("internal_api_key"):
                backend["internal_api_key"] = KEEP
        if data.get("web_ui", {}).get("access_password"):
            data["web_ui"]["access_password"] = KEEP
        return data

    def save(self, new):
        with self.lock:
            old = self.load()
            restore_secrets(new, old)
            validate(new)
            fd, tmp = tempfile.mkstemp(dir=os.path.dirname(self.path), suffix=".tmp")
            try:
                with os.fdopen(fd, "w", encoding="utf-8") as f:
                    json.dump(new, f, indent=2)
                    f.write("\n")
                os.replace(tmp, self.path)  # atomic: the router never reads a half written file
            finally:
                if os.path.exists(tmp):
                    os.unlink(tmp)
            self._stamp = None


def restore_secrets(new, old):
    for section in ("router", "telemetry"):
        auth = new.get(section, {}).get("auth", {})
        previous = old.get(section, {}).get("auth", {}).get("api_keys", [])
        restored = []
        for key in auth.get("api_keys", []):
            if isinstance(key, str) and key.startswith(KEEP + ":"):
                index = key.split(":", 1)[1]
                if not index.isdigit() or int(index) >= len(previous):
                    raise ValueError("unknown key placeholder")
                key = previous[int(index)]
            restored.append(key)
        if "api_keys" in auth:
            auth["api_keys"] = restored
    old_keys = {b.get("id"): b.get("internal_api_key", "") for b in old.get("router", {}).get("backends", [])}
    for backend in new.get("router", {}).get("backends", []):
        if backend.get("internal_api_key") == KEEP:
            backend["internal_api_key"] = old_keys.get(backend.get("id"), "")
    if new.get("web_ui", {}).get("access_password") == KEEP:
        new["web_ui"]["access_password"] = old.get("web_ui", {}).get("access_password", "")


def validate(data):
    for section in ("router", "telemetry", "web_ui"):
        if not isinstance(data.get(section), dict):
            raise ValueError(f'missing "{section}" section')
    auth = data["router"].get("auth", {})
    prefix, length = auth.get("key_prefix", "moeg-"), auth.get("key_hex_length", 128)
    pattern = re.compile(re.escape(prefix) + "[0-9a-fA-F]{%d}" % int(length))
    if not any(pattern.fullmatch(str(k)) for k in auth.get("api_keys", [])):
        raise ValueError(f"router.auth needs at least one key: '{prefix}' + {length} hex characters")
    ids = set()
    for backend in data["router"].get("backends", []):
        bid = backend.get("id")
        if not bid or bid in ids:
            raise ValueError("every backend needs a unique id")
        ids.add(bid)
        if backend.get("protocol") not in ("openai", "anthropic", "ollama"):
            raise ValueError(f"{bid}: protocol must be openai, anthropic or ollama")
        if not str(backend.get("base_url", "")).startswith("http://"):
            raise ValueError(f"{bid}: base_url must start with http://")


class App:
    def __init__(self, config):
        self.config = config
        self.sessions = {}
        self.failures = {}
        self.lock = threading.Lock()
        self.generated_password = secrets.token_urlsafe(12)
        self.terminals = terminal.Manager()

    def web(self):
        return self.config.load().get("web_ui", {})

    def password(self):
        return os.environ.get("AI_ROUTER_UI_PASSWORD") or self.web().get("access_password") or self.generated_password

    def features(self):
        return {k: flag(v) for k, v in self.web().get("features", {}).items()}

    def router_connection(self, timeout):
        listen = self.config.load()["router"].get("listen", {})
        host = listen.get("host", "127.0.0.1")
        host = {"0.0.0.0": "127.0.0.1", "": "127.0.0.1", "::": "::1"}.get(host, host)
        return http.client.HTTPConnection(host, int(listen.get("port", 8080)), timeout=timeout)

    def router_key(self):
        if flag(self.web().get("backend", {}).get("read_api_key_from_config"), True):
            auth = self.config.load()["router"].get("auth", {})
            prefix, length = auth.get("key_prefix", "moeg-"), int(auth.get("key_hex_length", 128))
            valid = re.compile(re.escape(prefix) + "[0-9a-fA-F]{%d}" % length)
            return next((k for k in auth.get("api_keys", []) if valid.fullmatch(str(k))), "")
        return os.environ.get("AI_ROUTER_API_KEY", "")

    def ssh_hosts(self):
        data = self.config.load()
        hosts = [urlsplit(b.get("base_url", "")).hostname for b in data["router"].get("backends", [])]
        hosts += self.web().get("ssh", {}).get("extra_hosts", [])
        return sorted({h for h in hosts if h and not h.startswith("-")})


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "ai-router-ui"
    timeout = 60
    app = None  # set in main()

    def log_message(self, fmt, *args):
        pass

    # ---- helpers -------------------------------------------------------------
    def send(self, status, body=b"", content_type="application/json", headers=()):
        if isinstance(body, (dict, list)):
            body = json.dumps(body).encode()
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("X-Frame-Options", "DENY")
        self.send_header("Referrer-Policy", "no-referrer")
        for name, value in headers:
            self.send_header(name, value)
        self.end_headers()
        self.wfile.write(body)

    def error(self, status, message):
        self.close_connection = True
        self.send(status, {"error": message})

    def token(self):
        cookie = SimpleCookie(self.headers.get("Cookie", ""))
        return cookie["air_session"].value if "air_session" in cookie else ""

    def authenticated(self):
        with self.app.lock:
            return self.app.sessions.get(self.token(), 0) > time.time()

    def body(self):
        length = int(self.headers.get("Content-Length") or 0)
        if length < 0 or length > MAX_BODY:
            raise ValueError("request too large")
        data = json.loads(self.rfile.read(length) or b"{}")
        if not isinstance(data, dict):
            raise ValueError("expected a JSON object")
        return data

    # ---- routing -------------------------------------------------------------
    def do_GET(self):
        self.dispatch("GET")

    def do_POST(self):
        self.dispatch("POST")

    def do_PUT(self):
        self.dispatch("PUT")

    def dispatch(self, method):
        try:
            web = self.app.web()
            base = "/" + web.get("listen", {}).get("base_path", "/ui").strip("/")
            base = "" if base == "/" else base
            path = urlsplit(self.path).path
            if not flag(web.get("enabled"), True):
                return self.error(503, "web UI is disabled in the configuration")
            if base and path in ("/", base):
                return self.send(HTTPStatus.FOUND, headers=[("Location", base + "/")])
            if not path.startswith(base + "/"):
                return self.error(404, "not found")
            path = path[len(base) + 1:]
            if path.startswith("api/"):
                if method != "GET" and not self.same_origin():
                    return self.error(403, "cross origin request refused")
                return self.api(method, path[4:])
            if method == "GET" and path in ASSETS:
                name, content_type = ASSETS[path]
                with open(os.path.join(STATIC, name), "rb") as f:
                    return self.send(200, f.read(), content_type)
            self.error(404, "not found")
        except (BrokenPipeError, ConnectionResetError):
            self.close_connection = True
        except ValueError as e:
            self.error(400, str(e))
        except Exception as e:  # keep the server alive; report without a traceback to the client
            print(f"[webui] {type(e).__name__}: {e}", file=sys.stderr)
            try:
                self.error(500, "internal error")
            except OSError:
                pass

    def same_origin(self):
        if "application/json" not in self.headers.get("Content-Type", ""):
            return False
        origin = self.headers.get("Origin")
        return not origin or urlsplit(origin).netloc == self.headers.get("Host")

    def api(self, method, path):
        if path == "login" and method == "POST":
            return self.login()
        if not self.authenticated():
            return self.error(401, "login required")
        if path == "logout" and method == "POST":
            with self.app.lock:
                self.app.sessions.pop(self.token(), None)
            return self.send(200, {})
        if path == "state" and method == "GET":
            return self.state()
        if path == "chat" and method == "POST":
            return self.chat()
        if path == "config":
            return self.config_api(method)
        if path == "ssh" and method == "POST":
            return self.ssh_open()
        match = re.fullmatch(r"ssh/([\w-]+)/(output|input|resize|close)", path)
        if match:
            return self.ssh_session(method, *match.groups())
        self.error(404, "not found")

    def login(self):
        ip = self.client_address[0]
        with self.app.lock:
            count, since = self.app.failures.get(ip, (0, time.time()))
            if time.time() - since > 300:
                count, since = 0, time.time()
        if count >= 10:
            return self.error(429, "too many attempts, wait a few minutes")
        given = str(self.body().get("password", ""))
        if not hmac.compare_digest(given.encode(), self.app.password().encode()):
            with self.app.lock:
                self.app.failures[ip] = (count + 1, since)
            time.sleep(0.5)
            return self.error(401, "wrong password")
        token = secrets.token_urlsafe(32)
        with self.app.lock:
            now = time.time()
            self.app.sessions = {t: e for t, e in self.app.sessions.items() if e > now}
            self.app.sessions[token] = now + SESSION_TTL
        cookie = f"air_session={token}; HttpOnly; SameSite=Strict; Path=/; Max-Age={SESSION_TTL}"
        self.send(200, {}, headers=[("Set-Cookie", cookie)])

    def state(self):
        web = self.app.web()
        out = {
            "features": self.app.features(),
            "refresh_interval_ms": max(500, int(web.get("refresh_interval_ms", 1500))),
            "allow_config_editing": flag(web.get("backend", {}).get("allow_config_editing")),
            "ssh": {
                "enabled": flag(web.get("ssh", {}).get("enabled"), True),
                "default_user": web.get("ssh", {}).get("default_user", ""),
                "hosts": self.app.ssh_hosts(),
            },
            "router_online": False,
        }
        conn = self.app.router_connection(5)
        try:
            conn.request("GET", "/router/state", headers={"Authorization": "Bearer " + self.app.router_key()})
            res = conn.getresponse()
            data = res.read()
            if res.status == 200:
                out.update(json.loads(data), router_online=True)
            else:
                out["router_error"] = f"router answered HTTP {res.status}; check the API key"
        except (OSError, http.client.HTTPException, ValueError) as e:
            out["router_error"] = f"router unreachable: {e}"
        finally:
            conn.close()
        self.send(200, out)

    def chat(self):
        if not self.app.features().get("enable_model_chat"):
            return self.error(403, "model chat is disabled")
        body = self.body()
        payload = json.dumps({"model": body.get("model"), "messages": body.get("messages"), "stream": True})
        headers = {"Authorization": "Bearer " + self.app.router_key(), "Content-Type": "application/json"}
        if body.get("server"):
            headers["X-Router-Backend"] = str(body["server"])
        streaming = self.app.config.load()["router"].get("routing", {}).get("streaming", {})
        if not flag(streaming.get("enabled"), True):
            return self.error(400, "streaming is disabled on the router")
        conn = self.app.router_connection(int(streaming.get("idle_timeout_seconds", 120)) + 10)
        try:
            try:
                conn.request("POST", "/v1/chat/completions", payload, headers)
                res = conn.getresponse()
            except (OSError, http.client.HTTPException) as e:
                return self.error(502, f"router unreachable: {e}")
            if res.status != 200:
                return self.send(res.status, res.read(), res.getheader("Content-Type", "application/json"))
            self.close_connection = True
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-store")
            self.send_header("X-Router-Backend", res.getheader("X-Router-Backend", ""))
            self.send_header("Connection", "close")
            self.end_headers()
            try:
                while True:
                    chunk = res.read1(4096)
                    if not chunk:
                        break
                    self.wfile.write(chunk)
                    self.wfile.flush()
            except (OSError, http.client.HTTPException):
                pass  # either side went away; closing the router connection cancels generation
        finally:
            conn.close()

    def config_api(self, method):
        editable = flag(self.app.web().get("backend", {}).get("allow_config_editing"))
        if method == "GET":
            return self.send(200, {"config": self.app.config.redacted(), "editable": editable})
        if method == "PUT":
            if not editable:
                return self.error(403, "config editing is disabled (web_ui.backend.allow_config_editing)")
            new = self.body().get("config")
            if not isinstance(new, dict):
                raise ValueError("missing config object")
            try:
                self.app.config.save(new)
            except (AttributeError, TypeError, KeyError):
                raise ValueError("the configuration has an unexpected structure")
            return self.send(200, {"ok": True})
        self.error(405, "method not allowed")

    def ssh_open(self):
        ssh = self.app.web().get("ssh", {})
        if not flag(ssh.get("enabled"), True):
            return self.error(403, "the SSH terminal is disabled")
        body = self.body()
        host, user = str(body.get("host", "")), str(body.get("user", ""))
        if host not in self.app.ssh_hosts():
            return self.error(403, "host is not a configured server (see web_ui.ssh.extra_hosts)")
        if not USER_RE.match(user):
            return self.error(400, "invalid user name")
        port = int(body.get("port", 22))
        if not 0 < port < 65536:
            return self.error(400, "invalid port")
        cols, rows = terminal_size(body)
        try:
            session = self.app.terminals.open(host, user, port, cols, rows)
        except (RuntimeError, OSError) as e:
            return self.error(503, str(e))
        self.send(200, {"id": session.id})

    def ssh_session(self, method, sid, action):
        session = self.app.terminals.get(sid)
        if not session:
            return self.error(404, "terminal session not found")
        if action == "output" and method == "GET":
            data, closed = session.poll()
            self.send(200, {"data": base64.b64encode(data).decode(), "closed": closed})
            if closed:
                self.app.terminals.close(sid)
            return
        if method != "POST":
            return self.error(405, "method not allowed")
        body = self.body()
        if action == "input":
            try:
                session.write(str(body.get("data", "")))
            except OSError:
                pass
        elif action == "resize":
            session.resize(*terminal_size(body))
        else:
            self.app.terminals.close(sid)
        self.send(200, {})


def terminal_size(body):
    return (min(500, max(20, int(body.get("cols", 100)))), min(200, max(5, int(body.get("rows", 28)))))


def main():
    parser = argparse.ArgumentParser(description="ai-router web UI")
    parser.add_argument("--config", default="config.json")
    args = parser.parse_args()
    app = App(Config(args.config))
    web = app.web()
    if not flag(web.get("enabled"), True):
        print("[webui] web_ui.enabled is off; not starting")
        return
    listen = web.get("listen", {})
    host, port = listen.get("host", "0.0.0.0"), int(listen.get("port", 8081))
    Handler.app = app
    server = ThreadingHTTPServer((host, port), Handler)
    server.daemon_threads = True
    print(f"[webui] http://{host}:{port}{listen.get('base_path', '/ui')}", flush=True)
    if app.password() == app.generated_password:
        print(f"[webui] one-time password (set web_ui.access_password to keep one): {app.generated_password}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
