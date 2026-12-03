const $ = (id) => document.getElementById(id);

let activeDeviceId = "esp-mosaico-1";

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
  if (!res.ok) {
    throw new Error(data.detail || `Erro ${res.status}`);
  }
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

async function loadDevices() {
  const { devices } = await api("/api/devices");
  const pill = $("header-device-pill");
  const info = $("device-info");
  if (!devices || devices.length === 0) {
    pill.textContent = "Nenhuma placa online";
    pill.className = "pill offline";
    info.textContent = "Aguardando conexão WebSocket da ESP-Mosaico...";
    return;
  }
  const d = devices[0];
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

async function loadConfig() {
  const cfg = await api("/api/config");
  $("cfg-meta").textContent = `v${cfg.version} · ${fmtTime(cfg.updated_at)}`;
  $("cfg-llm-url").value = cfg.llm_base_url || "";
  $("cfg-llm-model").value = cfg.llm_model || "";
  $("cfg-llm-key").value = "";
  $("cfg-key-hint").textContent = cfg.has_llm_api_key ? "(configurada)" : "(vazia)";
  $("cfg-tts-voice").value = cfg.tts_voice || "alloy";
  $("cfg-ui-theme").value = cfg.ui_theme || "xiaozhi";
  $("cfg-wake-word").checked = Boolean(cfg.wake_word_enabled);
  $("cfg-system-prompt").value = cfg.system_prompt || "";
  $("cfg-mcp-servers").value = JSON.stringify(cfg.upstream_mcp_servers || [], null, 2);
  $("ctrl-vol").value = cfg.audio_volume ?? 75;
  $("ctrl-vol-val").textContent = $("ctrl-vol").value;
  $("ctrl-bri").value = cfg.screen_brightness ?? 80;
  $("ctrl-bri-val").textContent = $("ctrl-bri").value;
}

async function loadHistoryAndMemories() {
  const [hist, mem] = await Promise.all([
    api(`/api/history?device_id=${encodeURIComponent(activeDeviceId)}`),
    api(`/api/memories?device_id=${encodeURIComponent(activeDeviceId)}`),
  ]);
  const hEl = $("history-list");
  hEl.innerHTML = hist.messages.length
    ? hist.messages
        .map(
          (m) =>
            `<div class="feed-item"><strong>${m.role}</strong> <span class="muted">(${fmtTime(m.created_at)})</span><div>${m.content}</div></div>`
        )
        .join("")
    : '<div class="muted">Nenhuma conversa registrada ainda.</div>';

  const mEl = $("memory-list");
  mEl.innerHTML = mem.memories.length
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
  await Promise.all([loadDevices(), loadConfig(), loadHistoryAndMemories(), loadLogs()]);
}

async function sendDeviceAction(tool, args = {}) {
  try {
    const res = await api("/api/devices/action", {
      method: "POST",
      body: JSON.stringify({ device_id: activeDeviceId, tool, arguments: args }),
    });
    showToast(`Comando ${tool} executado!`);
    return res;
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

document.querySelectorAll(".tab").forEach((btn) => {
  btn.addEventListener("click", () => {
    document.querySelectorAll(".tab").forEach((b) => b.classList.remove("active"));
    document.querySelectorAll(".tab-panel").forEach((p) => p.classList.remove("active"));
    btn.classList.add("active");
    $(`tab-${btn.dataset.tab}`).classList.add("active");
  });
});

$("config-form").addEventListener("submit", async (e) => {
  e.preventDefault();
  try {
    const servers = JSON.parse($("cfg-mcp-servers").value || "[]");
    const patch = {
      llm_base_url: $("cfg-llm-url").value.trim(),
      llm_model: $("cfg-llm-model").value.trim(),
      tts_voice: $("cfg-tts-voice").value.trim(),
      ui_theme: $("cfg-ui-theme").value,
      wake_word_enabled: $("cfg-wake-word").checked,
      system_prompt: $("cfg-system-prompt").value,
      upstream_mcp_servers: servers,
    };
    const keyVal = $("cfg-llm-key").value.trim();
    if (keyVal && keyVal !== "***") {
      patch.llm_api_key = keyVal;
    }
    const res = await api("/api/config", { method: "PUT", body: JSON.stringify(patch) });
    showToast(`Configuração salva! Enviada para ${res.pushed_to_devices} placa(s).`);
    await loadConfig();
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

document.querySelectorAll("[data-open-app]").forEach((btn) => {
  btn.addEventListener("click", () => sendDeviceAction("ui.open_app", { app: btn.dataset.openApp }));
});

(async () => {
  try {
    await api("/api/me");
    showApp();
    await refreshAll();
  } catch {
    showLogin();
  }
})();
