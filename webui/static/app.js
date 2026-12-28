"use strict";
(() => {
  const demo = window.DemoApi; // only defined in the preview build
  const $ = (id) => document.getElementById(id);
  const SVG = "http://www.w3.org/2000/svg";
  let state = null;
  let timer = 0;

  // ---- DOM helpers (text is always set as text, never parsed as HTML) -------
  function el(tag, props = {}, ...children) {
    const node = document.createElement(tag);
    for (const [k, v] of Object.entries(props)) {
      if (k === "class") node.className = v;
      else if (k.startsWith("on")) node.addEventListener(k.slice(2), v);
      else node[k] = v;
    }
    node.append(...children.filter((c) => c !== null && c !== false));
    return node;
  }
  function svg(tag, attrs = {}, text) {
    const node = document.createElementNS(SVG, tag);
    for (const [k, v] of Object.entries(attrs)) node.setAttribute(k, v);
    if (text !== undefined) node.textContent = text;
    return node;
  }
  function rate(bps) {
    if (bps === null || bps === undefined) return "–";
    const units = ["b/s", "kb/s", "Mb/s", "Gb/s"];
    let i = 0;
    while (bps >= 1000 && i < units.length - 1) { bps /= 1000; i++; }
    return `${bps.toFixed(i ? 1 : 0)} ${units[i]}`;
  }
  function options(select, list, keep = select.value) {
    const key = JSON.stringify(list);
    if (select.dataset.key === key) return;
    select.dataset.key = key;
    select.replaceChildren(...list.map(([value, label]) => el("option", { value, textContent: label })));
    if (list.some(([value]) => value === keep)) select.value = keep;
  }

  // ---- API -------------------------------------------------------------------
  async function api(method, path, body) {
    if (demo) return demo.request(method, path, body);
    const res = await fetch(`api/${path}`, {
      method,
      headers: method === "GET" ? {} : { "Content-Type": "application/json" },
      body: method === "GET" ? undefined : JSON.stringify(body || {}),
    });
    const data = await res.json().catch(() => ({}));
    if (res.status === 401 && path !== "login") showLogin();
    if (!res.ok) throw new Error(data.error?.message || data.error || `HTTP ${res.status}`);
    return data;
  }

  // ---- session ---------------------------------------------------------------
  function showLogin() {
    clearTimeout(timer);
    $("app").hidden = true;
    $("login").hidden = false;
    $("password").focus();
  }
  $("login").addEventListener("submit", async (event) => {
    event.preventDefault();
    try {
      await api("POST", "login", { password: $("password").value });
      $("password").value = "";
      $("login-error").textContent = "";
      start();
    } catch (e) {
      $("login-error").textContent = e.message;
    }
  });
  $("logout").addEventListener("click", async () => {
    closeTerminal();
    await api("POST", "logout").catch(() => {});
    showLogin();
  });

  function start() {
    $("login").hidden = true;
    $("app").hidden = false;
    $("demo-banner").hidden = !demo;
    $("logout").hidden = !!demo;
    refresh();
  }

  async function refresh() {
    clearTimeout(timer);
    try {
      state = await api("GET", "state");
      render();
    } catch (e) {
      $("status").textContent = "web UI offline";
      $("status").className = "pill bad";
      if ($("app").hidden) return;
    }
    timer = setTimeout(refresh, state?.refresh_interval_ms || 2000);
  }

  // ---- tabs ------------------------------------------------------------------
  $("tabs").addEventListener("click", (event) => {
    const tab = event.target.dataset.tab;
    if (tab) openTab(tab);
  });
  function openTab(tab) {
    for (const b of $("tabs").children) b.classList.toggle("active", b.dataset.tab === tab);
    for (const s of document.querySelectorAll(".tab")) s.hidden = s.id !== `tab-${tab}`;
    if (tab === "config" && !draft) loadConfig();
  }

  // ---- dashboard -------------------------------------------------------------
  function render() {
    const f = state.features || {};
    const servers = state.servers || [];
    $("status").textContent = state.router_online ? "router online" : "router offline";
    $("status").className = `pill ${state.router_online ? "good" : "bad"}`;
    $("tabs").querySelector('[data-tab="chat"]').hidden = !f.enable_model_chat;
    $("tabs").querySelector('[data-tab="terminal"]').hidden = !state.ssh?.enabled;

    const alerts = [];
    if (!state.router_online) alerts.push(state.router_error || "The router is not reachable.");
    for (const s of servers) {
      if (s.overheating) alerts.push(`OVERHEATING: ${s.name} is at ${s.overheat_reason}. New requests are routed elsewhere.`);
      else if (s.enabled && !s.reachable) alerts.push(`${s.name} is unreachable.`);
    }
    $("alerts").replaceChildren(...alerts.map((text) => el("div", { class: "alert", textContent: `⚠ ${text}` })));

    const active = servers.filter((s) => s.reachable);
    const models = new Set(active.flatMap((s) => s.models.map((m) => m.name)));
    const stat = (value, label) => el("div", { class: "stat" }, el("b", { textContent: value }), el("span", { textContent: label }));
    $("stats").replaceChildren(
      stat(`${active.length} / ${servers.length}`, "servers online"),
      stat(f.show_models ? models.size : "–", "models available"),
      stat(servers.reduce((n, s) => n + s.inflight, 0), "requests in flight"),
      f.show_outgoing_client_data_flow ? stat(rate(state.outgoing?.bps || 0), "outgoing to clients") : "",
    );

    $("flow-panel").hidden = !f.show_per_server_data_flow && !f.show_outgoing_client_data_flow;
    renderFlow(servers, f);
    $("servers").hidden = !f.show_servers;
    $("servers").replaceChildren(...servers.map((s) => card(s, f)));
    renderDecisions();

    options($("chat-model"), [...models].sort().map((m) => [m, m]));
    options($("chat-server"), [["", "Automatic (router decides)"], ...active.map((s) => [s.id, s.name])]);
    options($("ssh-host"), (state.ssh?.hosts || []).map((h) => [h, h]));
    if (!$("ssh-user").value) $("ssh-user").value = state.ssh?.default_user || "";
  }

  function meter(label, value, max, unit, limit) {
    const known = value !== null && value !== undefined;
    const bar = el("u", { class: !known ? "" : value >= limit ? "bad" : value >= limit * 0.85 ? "warn" : "" });
    bar.style.width = `${known ? Math.min(100, (value / max) * 100) : 0}%`;
    return el("div", { class: "meter" }, el("span", { class: "muted", textContent: label }), el("i", {}, bar),
      el("em", { textContent: known ? `${Math.round(value)}${unit}` : "n/a" }));
  }

  function sparkline(values, color, label) {
    const node = svg("svg", { class: "spark", viewBox: "0 0 59 30", preserveAspectRatio: "none", role: "img", "aria-label": label });
    const max = Math.max(1, ...values);
    const points = values.map((v, i) => `${59 - values.length + 1 + i},${29 - (v / max) * 27}`).join(" ");
    node.append(svg("polyline", { points, fill: "none", stroke: color, "stroke-width": 1.5, "vector-effect": "non-scaling-stroke" }));
    return node;
  }

  function card(s, f) {
    const t = s.telemetry || {};
    const limits = state.thresholds || {};
    const live = (v) => (t.fresh ? v : null);
    const badge = !s.enabled ? ["disabled", ""] : s.overheating ? ["overheating", "bad"] : !s.reachable ? ["offline", "bad"] : ["online", "good"];
    const node = el("article", { class: `card${s.overheating ? " hot" : ""}${s.enabled ? "" : " off"}` },
      el("div", { class: "row" }, el("h3", { textContent: s.name }), el("span", { class: `pill ${badge[1]}`, textContent: badge[0] })),
      el("div", { class: "muted", textContent: `${s.id} · ${s.protocol} · ${s.specs.gpu_name || "no GPU"} ${s.specs.vram_gb} GB · ${s.specs.cpu_cores} cores · ${s.specs.ram_gb} GB RAM · tier ${s.specs.compute_tier}` }));
    if (f.show_temperatures) {
      node.append(meter("GPU temp", live(t.gpu_temp_c), 110, " °C", limits.max_gpu_temp_c),
        meter("CPU temp", live(t.cpu_temp_c), 110, " °C", limits.max_cpu_temp_c));
    }
    if (f.show_cpu_gpu_load) {
      node.append(meter("GPU load", live(t.gpu_load_percent), 100, "%", limits.max_load_percent),
        meter("CPU load", live(t.cpu_load_percent), 100, "%", limits.max_load_percent));
      if (t.fresh && t.vram_total_gb) {
        node.append(meter("VRAM", (t.vram_used_gb / t.vram_total_gb) * 100, 100, "%", 100));
      }
    }
    if (s.enabled && !t.fresh) node.append(el("div", { class: "muted", textContent: "No recent telemetry from this server." }));
    if (f.show_per_server_data_flow) {
      node.append(el("div", { class: "row muted" },
        el("span", { textContent: `Response data ${rate(s.flow.from_server_bps)}` }),
        el("span", { textContent: `NIC ↓ ${rate(live(t.net_rx_bps))} ↑ ${rate(live(t.net_tx_bps))}` })),
      sparkline(s.flow.from_server_history, "#6ea8ff", "Data from this server, last 60 seconds"));
    }
    if (f.show_models) {
      node.append(el("div", { class: "chips" }, ...s.models.map((m) => el("button", {
        type: "button", class: `chip${m.loaded ? " loaded" : ""}`, textContent: `${m.loaded ? "● " : "○ "}${m.name}`,
        title: m.loaded ? "Loaded in memory. Click to chat." : "Available, not loaded. Click to chat.",
        onclick: () => {
          if (!f.enable_model_chat) return;
          $("chat-model").value = m.name;
          $("chat-server").value = s.id;
          openTab("chat");
        },
      }))));
    }
    return node;
  }

  // The diagram is built once per server list so its animation is not restarted on refresh.
  let flowKey = "";
  let flowParts = null;
  function renderFlow(servers, f) {
    const key = servers.map((s) => s.id + s.name).join("|") + f.show_per_server_data_flow + f.show_outgoing_client_data_flow;
    if (key !== flowKey) {
      flowKey = key;
      const root = $("flow");
      const height = Math.max(160, servers.length * 74 + 16);
      const mid = height / 2;
      root.setAttribute("viewBox", `0 0 960 ${height}`);
      root.replaceChildren();
      const box = (x, y, w, title, sub) => {
        const rect = svg("rect", { x, y, width: w, height: 54, rx: 10 });
        const text = svg("text", { x: x + 14, y: y + 23 }, title);
        const small = svg("text", { x: x + 14, y: y + 42, class: "sub" }, sub);
        root.append(rect, text, small);
        return { rect, small };
      };
      const top = (height - servers.length * 74 + 20) / 2;
      const rows = servers.map((s, i) => {
        const y = top + i * 74;
        const path = svg("path", { d: `M250 ${y + 27} C 340 ${y + 27}, 330 ${mid}, 420 ${mid}` });
        const label = svg("text", { x: 262, y: y + 20, class: "sub" });
        if (f.show_per_server_data_flow) root.append(path, label);
        return { path, label, ...box(20, y, 230, s.name, s.protocol) };
      });
      const out = svg("path", { d: `M580 ${mid} L 750 ${mid}`, class: "out" });
      const outLabel = svg("text", { x: 620, y: mid - 10, class: "sub" });
      if (f.show_outgoing_client_data_flow) {
        root.append(out, outLabel);
        box(750, mid - 27, 190, "Clients", "API and web chat");
      }
      const router = box(420, mid - 27, 160, "AI Router", "");
      flowParts = { rows, out, outLabel, router };
    }
    servers.forEach((s, i) => {
      const row = flowParts.rows[i];
      row.path.classList.toggle("active", s.flow.from_server_bps > 0);
      row.rect.classList.toggle("hot", s.overheating);
      row.label.textContent = rate(s.flow.from_server_bps);
      row.small.textContent = s.overheating ? "OVERHEATING" : s.reachable ? `${s.protocol} · ${s.inflight} active` : "offline";
    });
    const out = state.outgoing?.bps || 0;
    flowParts.out.classList.toggle("active", out > 0);
    flowParts.outLabel.textContent = rate(out);
    flowParts.router.small.textContent = state.router_online ? "weighted routing" : "offline";
  }

  function renderDecisions() {
    const rows = (state.decisions || []).slice(0, 8).map((d) => el("tr", {},
      el("td", { textContent: new Date(d.at * 1000).toLocaleTimeString() }),
      el("td", { textContent: d.model }),
      el("td", { textContent: d.chosen || "rejected" }),
      el("td", { class: "muted", textContent: d.candidates.map((c) => `${c.server}: ${c.note}`).join(" · ") })));
    if (!rows.length) rows.push(el("tr", {}, el("td", { colSpan: 4, class: "muted", textContent: "No requests yet." })));
    $("decisions").replaceChildren(...rows);
  }

  // ---- chat ------------------------------------------------------------------
  let history = [];
  let abort = null;

  $("chat-input").addEventListener("keydown", (event) => {
    if (event.key === "Enter" && !event.shiftKey && !event.isComposing) {
      event.preventDefault();
      $("chat-form").requestSubmit();
    }
  });
  $("chat-clear").addEventListener("click", () => {
    abort?.abort();
    history = [];
    $("messages").replaceChildren();
  });
  $("chat-form").addEventListener("submit", async (event) => {
    event.preventDefault();
    if (abort) return abort.abort(); // the button reads "Stop" while streaming
    const text = $("chat-input").value.trim();
    const model = $("chat-model").value;
    if (!text || !model) return;
    $("chat-input").value = "";
    const list = $("messages");
    const bubble = (role, content) => {
      const node = el("div", { class: `message ${role}`, textContent: content });
      list.append(node);
      list.scrollTop = list.scrollHeight;
      return node;
    };
    const messages = [...history, { role: "user", content: text }];
    bubble("user", text);
    const reply = bubble("assistant", "…");
    abort = new AbortController();
    $("chat-send").textContent = "Stop";
    let answer = "";
    let server = "";
    let failure = "";
    const onDelta = (delta) => {
      answer += delta;
      reply.textContent = answer;
      list.scrollTop = list.scrollHeight;
    };
    try {
      const request = { model, messages, server: $("chat-server").value };
      server = demo ? await demo.chat(request, onDelta, abort.signal) : await streamChat(request, onDelta, abort.signal);
      history = [...messages, { role: "assistant", content: answer }];
    } catch (e) {
      failure = e.name === "AbortError" ? "stopped" : e.message;
    }
    reply.textContent = answer || "(no text)";
    reply.append(el("small", { class: failure ? "bad" : "", textContent: failure || `${model} on ${server}` }));
    abort = null;
    $("chat-send").textContent = "Send";
  });

  async function streamChat(request, onDelta, signal) {
    const res = await fetch("api/chat", {
      method: "POST", signal,
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(request),
    });
    if (!res.ok) {
      const data = await res.json().catch(() => ({}));
      if (res.status === 401) showLogin();
      throw new Error(data.error?.message || data.error || `HTTP ${res.status}`);
    }
    const reader = res.body.getReader();
    const decoder = new TextDecoder();
    let buffer = "";
    let finished = false;
    for (;;) {
      const { done, value } = await reader.read();
      if (done) break;
      buffer += decoder.decode(value, { stream: true });
      const lines = buffer.split("\n");
      buffer = lines.pop();
      for (const line of lines) {
        if (!line.startsWith("data:")) continue;
        const data = line.slice(5).trim();
        if (data === "[DONE]") { finished = true; continue; }
        let json;
        try { json = JSON.parse(data); } catch { continue; }
        if (json.error) throw new Error(json.error.message || "stream error");
        const delta = json.choices?.[0]?.delta?.content;
        if (delta) onDelta(delta);
      }
    }
    if (!finished) throw new Error("the stream was cut off");
    return res.headers.get("X-Router-Backend") || "unknown server";
  }

  // ---- SSH terminal ----------------------------------------------------------
  let term = null;
  let sshId = null;
  let sendQueue = Promise.resolve();

  function closeTerminal() {
    if (sshId) api("POST", `ssh/${sshId}/close`).catch(() => {});
    sshId = null;
  }
  $("ssh-close").addEventListener("click", () => {
    closeTerminal();
    term?.write("\r\n[disconnected]\r\n");
  });
  $("ssh-form").addEventListener("submit", async (event) => {
    event.preventDefault();
    closeTerminal();
    term?.dispose();
    const cols = Math.max(40, Math.floor(($("terminal").clientWidth - 30) / 9));
    const rows = 28;
    term = new window.Terminal({ cols, rows, cursorBlink: true, fontSize: 14 });
    term.open($("terminal"));
    term.focus();
    if (demo) return demo.terminal(term, $("ssh-host").value, $("ssh-user").value);
    try {
      const { id } = await api("POST", "ssh", {
        host: $("ssh-host").value, user: $("ssh-user").value, port: Number($("ssh-port").value), cols, rows,
      });
      sshId = id;
      term.onData((data) => {
        // Keystrokes are sent strictly in order.
        sendQueue = sendQueue.then(() => (sshId === id ? api("POST", `ssh/${id}/input`, { data }) : null)).catch(() => {});
      });
      readTerminal(id, term);
    } catch (e) {
      term.write(`\r\n${e.message}\r\n`);
    }
  });
  async function readTerminal(id, target) {
    try {
      while (sshId === id) {
        const { data, closed } = await api("GET", `ssh/${id}/output`);
        if (data) target.write(Uint8Array.from(atob(data), (c) => c.charCodeAt(0)));
        if (closed) break;
      }
    } catch (e) {
      target.write(`\r\n${e.message}\r\n`);
    }
    if (sshId === id) {
      sshId = null;
      target.write("\r\n[session closed]\r\n");
    }
  }

  // ---- configuration ---------------------------------------------------------
  let draft = null;
  let editable = false;

  async function loadConfig() {
    try {
      const data = await api("GET", "config");
      draft = data.config;
      editable = data.editable;
      buildForm();
      $("config-status").textContent = editable ? "" : "Editing is disabled (web_ui.backend.allow_config_editing).";
    } catch (e) {
      $("config-status").textContent = e.message;
    }
    $("config-save").disabled = !editable;
  }
  const syncRaw = () => { $("config-raw").value = JSON.stringify(draft, null, 2); };

  // One labelled input bound to obj[key].
  function field(obj, key, label, kind = "text", choices) {
    let input;
    if (choices) {
      input = el("select", {}, ...choices.map((c) => el("option", { value: c, textContent: c })));
      input.value = obj[key];
    } else {
      input = el("input", { type: kind });
      if (kind === "checkbox") input.checked = obj[key] === true || obj[key] === "y";
      else input.value = obj[key] ?? "";
      if (kind === "number") input.step = "any";
    }
    input.addEventListener("change", () => {
      obj[key] = kind === "checkbox" ? input.checked : kind === "number" ? Number(input.value) : input.value;
      syncRaw();
    });
    return kind === "checkbox" ? el("label", { class: "check" }, input, label) : el("label", {}, label, input);
  }
  const panel = (title, ...children) => el("div", { class: "panel" }, el("h2", { textContent: title }), ...children);
  const fields = (...children) => el("div", { class: "fields" }, ...children);

  function buildForm() {
    const r = draft.router;
    const web = draft.web_ui;
    r.listen ||= {}; r.auth ||= {}; r.routing ||= {}; r.backends ||= [];
    r.routing.weights ||= {}; r.routing.thresholds ||= {}; r.routing.streaming ||= {};
    web.features ||= {}; web.ssh ||= {};

    const servers = r.backends.map((b, i) => {
      b.specs ||= {};
      return el("div", { class: "server-form" },
        fields(field(b, "enabled", "Enabled", "checkbox"), field(b, "id", "ID"), field(b, "name", "Name"),
          field(b, "protocol", "Protocol", "text", ["ollama", "openai", "anthropic"]), field(b, "base_url", "Base URL"),
          field(b, "internal_api_key", "Internal API key", "password"), field(b.specs, "gpu_name", "GPU"),
          field(b.specs, "vram_gb", "VRAM GB", "number"), field(b.specs, "ram_gb", "RAM GB", "number"),
          field(b.specs, "cpu_cores", "CPU cores", "number"), field(b.specs, "compute_tier", "Compute tier", "number")),
        el("button", { type: "button", class: "ghost", textContent: "Remove server", onclick: () => { r.backends.splice(i, 1); buildForm(); } }));
    });
    const addServer = el("button", {
      type: "button", textContent: "Add server",
      onclick: () => {
        r.backends.push({ id: `node-${Date.now().toString(36)}`, name: "New server", protocol: "ollama", base_url: "http://127.0.0.1:11434", internal_api_key: "", enabled: true, specs: { cpu_cores: 8, ram_gb: 32, gpu_name: "", vram_gb: 0, compute_tier: 1 } });
        buildForm();
      },
    });
    const addKey = el("button", {
      type: "button", class: "ghost", textContent: "Generate new API key",
      onclick: () => {
        const bytes = crypto.getRandomValues(new Uint8Array(Math.ceil(r.auth.key_hex_length / 2)));
        const hex = [...bytes].map((b) => b.toString(16).padStart(2, "0")).join("").slice(0, r.auth.key_hex_length);
        const key = r.auth.key_prefix + hex;
        r.auth.api_keys.push(key);
        syncRaw();
        $("new-key").textContent = `Copy this key now, then save: ${key}`;
      },
    });
    const w = r.routing.weights;
    const t = r.routing.thresholds;
    $("config-form").replaceChildren(
      panel("Servers", ...servers, addServer),
      panel("Routing", fields(
        field(r.routing, "prefer_loaded_model", "Prefer servers with the model loaded", "checkbox"),
        field(r.routing.streaming, "enabled", "Allow streaming", "checkbox"),
        field(w, "model_already_loaded", "Weight: model loaded", "number"), field(w, "load", "Weight: load", "number"),
        field(w, "temperature", "Weight: temperature", "number"), field(w, "pc_specs", "Weight: PC specs", "number"),
        field(t, "max_gpu_temp_c", "Max GPU °C", "number"), field(t, "max_cpu_temp_c", "Max CPU °C", "number"),
        field(t, "max_load_percent", "Max load %", "number"), field(t, "telemetry_stale_seconds", "Telemetry stale after (s)", "number"))),
      panel("API keys", fields(field(r.auth, "key_prefix", "Key prefix"), field(r.auth, "key_hex_length", "Hex characters", "number"),
        field(r.auth, "allow_passthrough_keys", "Allow passthrough keys", "checkbox")),
      el("p", { class: "muted", textContent: "Changing the prefix or length invalidates existing keys, so generate a new one." }),
      addKey, el("p", { id: "new-key", class: "chips" })),
      panel("Telemetry", fields(field(draft.telemetry, "enabled", "Telemetry enabled", "checkbox"),
        field(draft.telemetry.transmitter, "poll_interval_ms", "Poll interval (ms)", "number"))),
      panel("Web UI", fields(field(web, "enabled", "Web UI enabled", "checkbox"), field(web.ssh, "enabled", "SSH terminal", "checkbox"),
        ...Object.keys(web.features).map((k) => field(web.features, k, k.replaceAll("_", " "), "checkbox")),
        field(web, "refresh_interval_ms", "Refresh interval (ms)", "number"))),
    );
    syncRaw();
  }

  $("config-raw").addEventListener("change", () => {
    try {
      draft = JSON.parse($("config-raw").value);
      buildForm();
      $("config-status").textContent = "";
    } catch (e) {
      $("config-status").textContent = `Invalid JSON: ${e.message}`;
    }
  });
  $("config-reload").addEventListener("click", loadConfig);
  $("config-save").addEventListener("click", async () => {
    if (draft.web_ui.enabled === false && !confirm("This turns the web UI off and you will be locked out. Continue?")) return;
    try {
      const raw = JSON.parse($("config-raw").value);
      await api("PUT", "config", { config: raw });
      await loadConfig();
      $("config-status").textContent = "Saved.";
    } catch (e) {
      $("config-status").textContent = `Not saved: ${e.message}`;
    }
  });

  // ---- boot ------------------------------------------------------------------
  if (demo) start();
  else api("GET", "state").then(start).catch(showLogin);
})();
