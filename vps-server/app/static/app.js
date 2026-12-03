const $ = (id) => document.getElementById(id);

let activeDeviceId = "esp-mosaico-1";
let agentsCache = [];
let configCache = {};
let devicesCache = [];
let pairedDevicesCache = [];
let editingAgentId = null;

function showToast(msg, isError = false) {
  const el = $("toast");
  el.textContent = msg;
  el.style.borderColor = isError ? "rgba(239,68,68,0.5)" : "rgba(56,189,248,0.4)";
  el.classList.remove("hidden");
  setTimeout(() => el.classList.add("hidden"), 4000);
}

async function api(path, options = {}) {
  const res = await fetch(path, {
    credentials: "include",
    headers: { "Content-Type": "application/json", ...(options.headers || {}) },
    ...options,
  });
  if (res.status === 401 && path !== "/api/login") {
    showLogin();
    throw new Error("Sessão expirada");
  }
  const data = await res.json().catch(() => ({}));
  if (!res.ok) throw new Error(data.detail || `Erro ${res.status}`);
  return data;
}

function showLogin() {
  $("app-view").classList.add("hidden");
  $("login-view").classList.remove("hidden");
}

function showApp() {
  $("login-view").classList.add("hidden");
  $("app-view").classList.remove("hidden");
}

function fmtTime(ts) {
  if (!ts) return "-";
  return new Date(ts * 1000).toLocaleString("pt-BR");
}

function switchTab(tabName) {
  document.querySelectorAll(".nav-pill").forEach((b) => b.classList.toggle("active", b.dataset.tab === tabName));
  document.querySelectorAll(".tab-panel").forEach((p) => p.classList.toggle("active", p.id === `tab-${tabName}`));
}

function countAgentDevices(agentId) {
  const ids = new Set();
  for (const p of pairedDevicesCache) {
    if (p.agent_id === agentId) ids.add(p.device_id);
  }
  for (const d of devicesCache) {
    if (d.agent_id === agentId) ids.add(d.device_id);
  }
  return ids.size;
}

function renderAgents() {
  const q = ($("agent-search").value || "").toLowerCase();
  const filtered = agentsCache.filter(
    (a) => a.name.toLowerCase().includes(q) || (a.voice_id || "").toLowerCase().includes(q)
  );
  $("agents-count").textContent = `${filtered.length} agent${filtered.length === 1 ? "" : "s"}`;
  $("agents-grid").innerHTML = filtered
    .map((a) => {
      const devCount = countAgentDevices(a.id);
      return `
      <div class="card agent-card">
        <div class="row-between">
          <div class="row-actions">
            <div class="agent-avatar">${a.name.charAt(0).toUpperCase()}</div>
            <div>
              <strong>${a.name}</strong>
              <div class="muted">${a.language}</div>
            </div>
          </div>
        </div>
        <div class="agent-meta">
          <div><div class="muted">Role</div><div>${a.voice_id}</div></div>
          <div><div class="muted">Model</div><div>${a.llm_model || configCache.llm_model || "-"}</div></div>
          <div><div class="muted">Devices</div><div>${devCount}</div></div>
        </div>
        <div class="row-actions">
          <button class="btn secondary" data-cfg-agent="${a.id}" type="button">Configure</button>
          <button class="btn ghost" data-go-tab="memory" type="button">History</button>
          <button class="btn ghost" data-go-tab="control" type="button">Devices (${devCount})</button>
        </div>
      </div>`;
    })
    .join("");

  document.querySelectorAll("[data-cfg-agent]").forEach((btn) =>
    btn.addEventListener("click", () => openAgentModal(btn.dataset.cfgAgent))
  );
  document.querySelectorAll("[data-go-tab]").forEach((btn) =>
    btn.addEventListener("click", () => switchTab(btn.dataset.goTab))
  );
}

function openAgentModal(agentId) {
  const ag = agentsCache.find((a) => a.id === agentId) || {
    id: "",
    name: "Novo Agente",
    language: "pt-BR",
    voice_id: "pt-BR-AntonioNeural",
    role_prompt: "",
    llm_base_url: configCache.llm_base_url || "",
    llm_model: configCache.llm_model || "",
    wake_word_enabled: true,
  };
  editingAgentId = ag.id || null;
  $("modal-title").textContent = `${ag.name} - Configure`;
  $("ag-name").value = ag.name;
  $("ag-lang").value = ag.language || "pt-BR";
  $("ag-voice").value = ag.voice_id || "pt-BR-AntonioNeural";
  $("ag-prompt").value = ag.role_prompt || "";
  $("role-token-count").textContent = `${$("ag-prompt").value.length} / 2000 chars`;
  $("ag-llm-preset").value = "custom";
  $("ag-llm-url").value = ag.llm_base_url || configCache.llm_base_url || "";
  $("ag-llm-model").value = ag.llm_model || configCache.llm_model || "";
  $("ag-llm-key").value = "";
  $("ag-key-hint").textContent = configCache.has_llm_api_key ? "(configurada)" : "(vazia)";
  $("ag-wake-word").checked = Boolean(ag.wake_word_enabled);
  $("ag-mcp-servers").value = JSON.stringify(configCache.upstream_mcp_servers || [], null, 2);
  $("ag-device-tools").textContent =
    devicesCache[0]?.tools?.join(", ") || "Nenhuma placa conectada no momento";
  const delBtn = $("btn-delete-agent");
  if (editingAgentId) {
    delBtn.classList.remove("hidden");
    delBtn.disabled = agentsCache.length <= 1;
    delBtn.title =
      agentsCache.length <= 1 ? "Mantenha pelo menos 1 agente ativo." : "Excluir este agente";
  } else {
    delBtn.classList.add("hidden");
  }
  $("agent-modal").classList.remove("hidden");
}

async function loadDevices() {
  const { devices, paired_devices } = await api("/api/devices");
  devicesCache = devices || [];
  pairedDevicesCache = paired_devices || [];
  const pill = $("header-device-pill");
  const info = $("device-info");
  if (!devicesCache.length) {
    pill.textContent = "Nenhuma placa online";
    pill.className = "pill offline";
    info.textContent = "Aguardando conexão WebSocket da ESP-Mosaico...";
    return;
  }
  const d = devicesCache[0];
  activeDeviceId = d.device_id;
  pill.textContent = `${d.device_id} · Online`;
  pill.className = "pill online";
  info.innerHTML = `
    <div><strong>ID:</strong> ${d.device_id}</div>
    <div><strong>Firmware:</strong> ${d.firmware_version || "esp-mosaico-claw"}</div>
    <div><strong>Último sinal:</strong> ${fmtTime(Math.floor(d.last_seen))}</div>
    <div><strong>Tools MCP (${d.tools_count}):</strong> <span class="mono">${(d.tools || []).join(", ")}</span></div>
  `;
}

async function loadConfigAndAgents() {
  const [cfg, ag] = await Promise.all([api("/api/config"), api("/api/agents")]);
  configCache = cfg;
  agentsCache = ag.agents || [];
  $("ctrl-vol").value = cfg.audio_volume ?? 75;
  $("ctrl-vol-val").textContent = $("ctrl-vol").value;
  $("ctrl-bri").value = cfg.screen_brightness ?? 80;
  $("ctrl-bri-val").textContent = $("ctrl-bri").value;
  renderAgents();
}

async function loadHistoryAndMemories() {
  const [hist, mem] = await Promise.all([
    api(`/api/history?device_id=${encodeURIComponent(activeDeviceId)}`),
    api(`/api/memories?device_id=${encodeURIComponent(activeDeviceId)}`),
  ]);
  $("history-list").innerHTML = hist.messages.length
    ? hist.messages
        .map(
          (m) =>
            `<div class="feed-item"><strong>${m.role}</strong> <span class="muted">(${fmtTime(m.created_at)})</span><div>${m.content}</div></div>`
        )
        .join("")
    : '<div class="muted">Nenhuma conversa registrada ainda.</div>';

  $("memory-list").innerHTML = mem.memories.length
    ? mem.memories
        .map(
          (m) =>
            `<div class="feed-item"><strong>${m.key}</strong><div>${m.value}</div><div class="muted">${fmtTime(m.updated_at)}</div></div>`
        )
        .join("")
    : '<div class="muted">Nenhuma memória salva no SQLite ainda.</div>';
}

async function loadLogs() {
  const { logs } = await api("/api/logs");
  $("logs-tbody").innerHTML = logs.length
    ? logs
        .map(
          (l) => `<tr>
            <td>${fmtTime(l.created_at)}</td>
            <td class="mono">${l.direction}</td>
            <td>${l.device_id}</td>
            <td class="mono">${l.tool_name || l.method}</td>
            <td>${l.status}</td>
          </tr>`
        )
        .join("")
    : '<tr><td colspan="5" class="muted">Sem chamadas MCP registradas ainda.</td></tr>';
}

async function refreshAll() {
  await loadDevices();
  await Promise.all([loadConfigAndAgents(), loadHistoryAndMemories(), loadLogs()]);
}

async function sendDeviceAction(tool, args = {}) {
  try {
    await api("/api/devices/action", {
      method: "POST",
      body: JSON.stringify({ device_id: activeDeviceId, tool, arguments: args }),
    });
    showToast(`Comando ${tool} executado!`);
  } catch (err) {
    showToast(err.message, true);
  }
}

$("login-form").addEventListener("submit", async (e) => {
  e.preventDefault();
  $("login-error").classList.add("hidden");
  try {
    await api("/api/login", {
      method: "POST",
      body: JSON.stringify({ username: $("login-user").value.trim(), password: $("login-pass").value }),
    });
    showApp();
    await refreshAll();
  } catch (err) {
    $("login-error").textContent = err.message;
    $("login-error").classList.remove("hidden");
  }
});

$("logout-btn").addEventListener("click", async () => {
  await api("/api/logout", { method: "POST" }).catch(() => {});
  showLogin();
});

$("refresh-all-btn").addEventListener("click", () => refreshAll().then(() => showToast("Atualizado!")));
$("agent-search").addEventListener("input", renderAgents);
$("btn-new-agent").addEventListener("click", () => openAgentModal(null));
$("btn-add-device").addEventListener("click", () => {
  $("pair-error").classList.add("hidden");
  $("pair-code").value = "";
  $("pair-agent").innerHTML = agentsCache
    .map((a) => `<option value="${a.id}">${a.name} (${a.voice_id})</option>`)
    .join("");
  $("device-modal").classList.remove("hidden");
});
$("dev-modal-close").addEventListener("click", () => $("device-modal").classList.add("hidden"));

$("pair-form").addEventListener("submit", async (e) => {
  e.preventDefault();
  $("pair-error").classList.add("hidden");
  try {
    const res = await api("/api/pair/confirm", {
      method: "POST",
      body: JSON.stringify({
        code: $("pair-code").value.trim(),
        agent_id: $("pair-agent").value,
      }),
    });
    $("device-modal").classList.add("hidden");
    showToast(`Placa ${res.device_id} vinculada com sucesso! Aguardando conexão...`);
    setTimeout(refreshAll, 2500);
  } catch (err) {
    $("pair-error").textContent = err.message;
    $("pair-error").classList.remove("hidden");
  }
});
$("modal-close").addEventListener("click", () => $("agent-modal").classList.add("hidden"));
$("modal-cancel").addEventListener("click", () => $("agent-modal").classList.add("hidden"));
$("btn-delete-agent").addEventListener("click", async () => {
  if (!editingAgentId) return;
  if (agentsCache.length <= 1) {
    showToast("Não é possível excluir o único agente ativo.", true);
    return;
  }
  const name = ($("ag-name").value || editingAgentId).trim();
  if (!confirm(`Excluir o agente "${name}"? Esta ação não pode ser desfeita.`)) return;
  try {
    await api(`/api/agents/${encodeURIComponent(editingAgentId)}`, { method: "DELETE" });
    $("agent-modal").classList.add("hidden");
    showToast(`Agente "${name}" excluído.`);
    await loadConfigAndAgents();
  } catch (err) {
    showToast(err.message, true);
  }
});

document.querySelectorAll(".nav-pill").forEach((btn) =>
  btn.addEventListener("click", () => switchTab(btn.dataset.tab))
);

document.querySelectorAll(".mtab").forEach((btn) =>
  btn.addEventListener("click", () => {
    document.querySelectorAll(".mtab").forEach((b) => b.classList.remove("active"));
    document.querySelectorAll(".mtab-panel").forEach((p) => p.classList.remove("active"));
    btn.classList.add("active");
    $(`mtab-${btn.dataset.mtab}`).classList.add("active");
  })
);

$("ag-prompt").addEventListener("input", () => {
  $("role-token-count").textContent = `${$("ag-prompt").value.length} / 2000 chars`;
});

$("ag-llm-preset").addEventListener("change", (e) => {
  const v = e.target.value;
  if (v === "ollama") {
    $("ag-llm-url").value = "http://ollama:11434/v1";
    $("ag-llm-model").value = "qwen2.5:3b";
  } else if (v === "deepseek") {
    $("ag-llm-url").value = "https://api.deepseek.com/v1";
    $("ag-llm-model").value = "deepseek-chat";
  } else if (v === "openai") {
    $("ag-llm-url").value = "https://api.openai.com/v1";
    $("ag-llm-model").value = "gpt-4o-mini";
  }
});

$("btn-test-voice").addEventListener("click", async () => {
  try {
    const agentName = ($("ag-name").value || "Zé").trim();
    const res = await fetch("/api/tts/preview", {
      method: "POST",
      credentials: "include",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({
        voice: $("ag-voice").value,
        provider: $("ag-voice").value.endsWith("Neural") ? "edge" : "openai",
        text: `Olá! Eu sou ${agentName}, seu assistente pessoal na ESP-Mosaico.`,
      }),
    });
    if (!res.ok) throw new Error("Falha ao sintetizar voz");
    const blob = await res.blob();
    const audio = $("voice-preview-audio");
    audio.src = URL.createObjectURL(blob);
    audio.play();
  } catch (err) {
    showToast(err.message, true);
  }
});

$("agent-form").addEventListener("submit", async (e) => {
  e.preventDefault();
  try {
    const servers = JSON.parse($("ag-mcp-servers").value || "[]");
    const body = {
      id: editingAgentId || $("ag-name").value.trim().toLowerCase().replace(/\s+/g, "-"),
      name: $("ag-name").value.trim(),
      language: $("ag-lang").value,
      voice_provider: $("ag-voice").value.endsWith("Neural") ? "edge" : "openai",
      voice_id: $("ag-voice").value,
      role_prompt: $("ag-prompt").value,
      llm_base_url: $("ag-llm-url").value.trim(),
      llm_model: $("ag-llm-model").value.trim(),
      wake_word_enabled: $("ag-wake-word").checked,
      upstream_mcp_servers: servers,
    };
    const k = $("ag-llm-key").value.trim();
    if (k && k !== "***") body.llm_api_key = k;
    const res = await api("/api/agents", { method: "POST", body: JSON.stringify(body) });
    $("agent-modal").classList.add("hidden");
    showToast(`Agente salvo e sincronizado com ${res.pushed_to_devices} placa(s)!`);
    await loadConfigAndAgents();
  } catch (err) {
    showToast(err.message, true);
  }
});

$("btn-speak").addEventListener("click", () => {
  const text = $("tts-text").value.trim();
  if (text) sendDeviceAction("audio.speak", { text });
});
$("btn-get-status").addEventListener("click", () => sendDeviceAction("system.get_status"));
$("btn-capture-cam").addEventListener("click", () => sendDeviceAction("camera.capture"));
$("btn-reboot").addEventListener("click", () => {
  if (confirm("Reiniciar a ESP-Mosaico agora?")) sendDeviceAction("system.reboot");
});
$("ctrl-vol").addEventListener("input", () => ($("ctrl-vol-val").textContent = $("ctrl-vol").value));
$("ctrl-vol").addEventListener("change", () =>
  sendDeviceAction("audio.set_volume", { volume: Number($("ctrl-vol").value) })
);
$("ctrl-bri").addEventListener("input", () => ($("ctrl-bri-val").textContent = $("ctrl-bri").value));
$("ctrl-bri").addEventListener("change", () =>
  sendDeviceAction("ui.set_brightness", { brightness: Number($("ctrl-bri").value) })
);
document.querySelectorAll("[data-open-app]").forEach((btn) =>
  btn.addEventListener("click", () => sendDeviceAction("ui.open_app", { app: btn.dataset.openApp }))
);

(async () => {
  try {
    await api("/api/me");
    showApp();
    await refreshAll();
  } catch {
    showLogin();
  }
})();
