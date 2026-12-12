#pragma once

#include <string_view>

namespace alchemy::ui_detail {

// Self-contained macOS-inspired dark desktop UI for `alchemy ui`.
// __ALCHEMY_TOKEN__ is replaced at serve time with the per-session CSRF token.
inline constexpr std::string_view ui_html = R"ALCHEMY_UI(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Alchemy — macOS ARM64 Runner</title>
<style>
:root{
  --bg:#0b0d13;--bg2:#12151f;--card:#171b27;--card-hover:#1e2333;
  --border:rgba(255,255,255,.08);--border-hi:rgba(130,145,255,.35);
  --text:#eef1f8;--muted:#8d96ad;--accent:#7683ff;--accent2:#a475ff;
  --green:#3ddc97;--amber:#ffb84d;--red:#ff6370;--radius:14px;
}
*{box-sizing:border-box;margin:0;padding:0}
body{
  font-family:-apple-system,BlinkMacSystemFont,"SF Pro Display","Segoe UI",Inter,system-ui,sans-serif;
  background:radial-gradient(1200px 600px at 15% -10%,rgba(118,131,255,.16),transparent 60%),
             radial-gradient(900px 500px at 90% 0%,rgba(164,117,255,.12),transparent 55%),var(--bg);
  color:var(--text);height:100vh;display:flex;overflow:hidden;font-size:14px;
}
.sidebar{
  width:258px;flex-shrink:0;background:rgba(18,21,31,.88);backdrop-filter:blur(20px);
  border-right:1px solid var(--border);display:flex;flex-direction:column;padding:20px 14px;gap:16px;
}
.brand{display:flex;align-items:center;gap:11px;padding:4px 8px}
.logo{
  width:34px;height:34px;border-radius:10px;
  background:linear-gradient(135deg,var(--accent),var(--accent2));
  display:grid;place-items:center;font-weight:800;font-size:17px;color:#fff;
  box-shadow:0 6px 20px rgba(118,131,255,.35);
}
.brand h1{font-size:16px;font-weight:700;letter-spacing:-.2px}
.brand p{font-size:11px;color:var(--muted)}
.nav{display:flex;flex-direction:column;gap:4px}
.nav button{
  display:flex;align-items:center;justify-content:space-between;width:100%;
  background:transparent;border:none;color:var(--muted);padding:10px 12px;border-radius:10px;
  font:inherit;font-weight:500;cursor:pointer;transition:.15s;text-align:left;
}
.nav button:hover{background:rgba(255,255,255,.05);color:var(--text)}
.nav button.active{background:rgba(118,131,255,.16);color:#fff}
.badge{
  background:rgba(255,255,255,.1);color:var(--text);font-size:11px;
  padding:2px 7px;border-radius:999px;font-weight:600;
}
.badge.green{background:rgba(61,220,151,.18);color:var(--green)}
.badge.amber{background:rgba(255,184,77,.18);color:var(--amber)}
.update-banner{
  background:rgba(118,131,255,.14);border:1px solid var(--border-hi);border-radius:10px;
  padding:10px 12px;font-size:12px;display:flex;flex-direction:column;gap:6px;
}
.update-banner.hidden{display:none}
.update-banner a{color:#b8c1ff;font-weight:600;text-decoration:none}
.update-banner a:hover{text-decoration:underline}
.bottle-box{
  margin-top:auto;background:rgba(255,255,255,.03);border:1px solid var(--border);
  border-radius:12px;padding:12px;display:flex;flex-direction:column;gap:8px;
}
.bottle-box label{font-size:11px;color:var(--muted);text-transform:uppercase;letter-spacing:.6px}
.bottle-path{font-size:11px;color:var(--text);word-break:break-all;font-family:ui-monospace,Consolas,monospace;opacity:.85}
.main{flex:1;display:flex;flex-direction:column;overflow:hidden}
.topbar{
  height:62px;padding:0 24px;border-bottom:1px solid var(--border);
  display:flex;align-items:center;justify-content:space-between;gap:14px;
  background:rgba(11,13,19,.6);backdrop-filter:blur(12px);
}
.search{
  flex:1;max-width:420px;background:var(--bg2);border:1px solid var(--border);
  border-radius:10px;padding:8px 14px;color:var(--text);font:inherit;outline:none;
}
.search:focus{border-color:var(--border-hi)}
.btn{
  background:rgba(255,255,255,.07);border:1px solid var(--border);color:var(--text);
  padding:8px 14px;border-radius:10px;font:inherit;font-weight:600;cursor:pointer;transition:.15s;
}
.btn:hover{background:rgba(255,255,255,.12)}
.btn.primary{background:linear-gradient(135deg,var(--accent),var(--accent2));border:none;color:#fff}
.btn.primary:hover{filter:brightness(1.08)}
.btn.success{background:rgba(61,220,151,.18);border-color:rgba(61,220,151,.35);color:var(--green)}
.btn.danger{background:rgba(255,99,112,.14);border-color:rgba(255,99,112,.35);color:var(--red)}
.btn.sm{padding:6px 10px;font-size:12px;border-radius:8px}
.workspace{flex:1;display:flex;overflow:hidden}
.content{flex:1;overflow-y:auto;padding:24px}
.section-head{display:flex;align-items:center;justify-content:space-between;margin-bottom:18px}
.section-head h2{font-size:20px;font-weight:700;letter-spacing:-.3px}
.grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(240px,1fr));gap:16px}
.card{
  background:var(--card);border:1px solid var(--border);border-radius:var(--radius);
  padding:16px;display:flex;flex-direction:column;gap:14px;cursor:pointer;transition:.18s;
}
.card:hover{background:var(--card-hover);border-color:var(--border-hi);transform:translateY(-2px)}
.card.selected{border-color:var(--accent);box-shadow:0 0 0 1px rgba(118,131,255,.4)}
.card-top{display:flex;align-items:center;gap:13px}
.icon-wrap{
  width:54px;height:54px;border-radius:13px;background:rgba(255,255,255,.05);
  display:grid;place-items:center;overflow:hidden;flex-shrink:0;border:1px solid var(--border);
}
.icon-wrap img{width:100%;height:100%;object-fit:contain}
.monogram{
  font-size:21px;font-weight:800;
  background:linear-gradient(135deg,var(--accent),var(--accent2));
  -webkit-background-clip:text;color:transparent;
}
.app-meta{min-width:0;flex:1}
.app-name{font-size:15px;font-weight:700;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.app-sub{font-size:11.5px;color:var(--muted);white-space:nowrap;overflow:hidden;text-overflow:ellipsis;margin-top:2px}
.card-foot{display:flex;align-items:center;justify-content:space-between;gap:8px}
.pill{
  font-size:11px;padding:3px 8px;border-radius:999px;background:rgba(255,255,255,.06);color:var(--muted);
}
.pill.live{background:rgba(61,220,151,.16);color:var(--green)}
.pill.verified{background:rgba(61,220,151,.14);color:var(--green)}
.pill.playable{background:rgba(118,131,255,.16);color:#b8c1ff}
.pill.experimental{background:rgba(255,184,77,.16);color:var(--amber)}
.inspector{
  width:410px;flex-shrink:0;border-left:1px solid var(--border);background:rgba(18,21,31,.9);
  display:flex;flex-direction:column;overflow-y:auto;padding:20px;gap:14px;
}
.inspector.hidden{display:none}
.recipe-box{
  background:rgba(118,131,255,.08);border:1px solid rgba(118,131,255,.25);
  border-radius:10px;padding:11px 12px;display:flex;flex-direction:column;gap:6px;font-size:12px;
}
.field{display:flex;flex-direction:column;gap:6px}
.field label{font-size:11.5px;color:var(--muted);font-weight:600}
.field input,.field select,.field textarea{
  background:var(--bg);border:1px solid var(--border);border-radius:9px;
  padding:8px 11px;color:var(--text);font:inherit;outline:none;
}
.field textarea{font-family:ui-monospace,Consolas,monospace;font-size:12px;min-height:66px;resize:vertical}
.field input:focus,.field select:focus,.field textarea:focus{border-color:var(--border-hi)}
.logbox{
  background:#07090d;border:1px solid var(--border);border-radius:10px;padding:12px;
  font-family:ui-monospace,Consolas,monospace;font-size:11.5px;line-height:1.45;
  color:#cbd5e1;white-space:pre-wrap;word-break:break-word;max-height:240px;overflow-y:auto;
}
.dropzone{
  border:2px dashed rgba(118,131,255,.4);border-radius:16px;padding:34px 24px;text-align:center;
  background:rgba(118,131,255,.05);transition:.18s;cursor:pointer;
}
.dropzone.over{background:rgba(118,131,255,.15);border-color:var(--accent)}
.table{width:100%;border-collapse:collapse;background:var(--card);border-radius:12px;overflow:hidden;border:1px solid var(--border)}
.table th,.table td{padding:11px 14px;text-align:left;border-bottom:1px solid var(--border);font-size:13px}
.table th{color:var(--muted);font-size:11.5px;text-transform:uppercase;letter-spacing:.5px;background:rgba(255,255,255,.02)}
.row{display:flex;gap:8px;align-items:center}
.toast{
  position:fixed;right:22px;bottom:22px;background:#1e2436;border:1px solid var(--border-hi);
  color:#fff;padding:10px 16px;border-radius:10px;box-shadow:0 12px 30px rgba(0,0,0,.45);
  font-size:13px;opacity:0;pointer-events:none;transition:.2s;z-index:50;
}
.toast.show{opacity:1}
.empty{
  padding:48px 24px;text-align:center;color:var(--muted);border:1px dashed var(--border);border-radius:16px;
}
</style>
</head>
<body>
<aside class="sidebar">
  <div class="brand">
    <div class="logo">A</div>
    <div><h1>Alchemy <span id="verTag" style="font-size:11px;font-weight:500;color:var(--muted)"></span></h1><p id="hostTag">macOS ARM64 Runner</p></div>
  </div>
  <nav class="nav">
    <button class="active" data-tab="library"><span>Applications</span><span class="badge" id="appCount">0</span></button>
    <button data-tab="install"><span>Install Package</span><span class="badge">.dmg / .zip</span></button>
    <button data-tab="running"><span>Running &amp; Logs</span><span class="badge green" id="runCount">0</span></button>
    <button data-tab="env"><span>Environment</span><span class="badge" id="envCount">0</span></button>
  </nav>
  <div class="update-banner hidden" id="updateBanner"></div>
  <div class="bottle-box">
    <label>Active Bottle (Root)</label>
    <div class="bottle-path" id="rootPath">Loading...</div>
    <div class="row">
      <button class="btn sm" style="flex:1" id="switchRootBtn">Switch Bottle…</button>
      <button class="btn sm" id="updateBtn" title="Check GitHub Releases for updates">Updates</button>
    </div>
    <div class="row">
      <button class="btn sm" style="flex:1" id="diagBtn" title="Download system & app diagnostics">Diagnostics</button>
      <button class="btn danger sm" id="quitBtn" title="Stop Alchemy Desktop UI">Quit</button>
    </div>
  </div>
</aside>

<div class="main">
  <header class="topbar">
    <input class="search" id="searchInput" placeholder="Filter installed macOS apps…">
    <div class="row">
      <button class="btn" id="refreshBtn">Refresh</button>
      <button class="btn primary" id="quickInstallBtn">+ Install App</button>
    </div>
  </header>

  <div class="workspace">
    <section class="content" id="viewArea"></section>
    <aside class="inspector hidden" id="inspector"></aside>
  </div>
</div>
<div class="toast" id="toast"></div>
)ALCHEMY_UI";

inline constexpr std::string_view ui_html_script = R"ALCHEMY_UI(
<script>
const TOKEN = "__ALCHEMY_TOKEN__";
const state = {
  tab: "library", apps: [], procs: [], env: [], status: {}, selected: null,
  search: "", doctor: null, activeLogId: null, openedInitial: false, prefillPath: ""
};

async function api(path, opts = {}) {
  const headers = Object.assign({}, opts.headers || {});
  if (opts.method && opts.method !== "GET") headers["X-Alchemy-Token"] = TOKEN;
  const res = await fetch(path, Object.assign({}, opts, { headers }));
  const txt = await res.text();
  let data = {};
  try { data = txt ? JSON.parse(txt) : {}; } catch { data = { raw: txt }; }
  if (!res.ok) throw new Error(data.error || ("HTTP " + res.status));
  return data;
}

function toast(msg) {
  const el = document.getElementById("toast");
  el.textContent = msg;
  el.classList.add("show");
  clearTimeout(el._t);
  el._t = setTimeout(() => el.classList.remove("show"), 3200);
}

function esc(s) {
  return String(s ?? "").replace(/[&<>"]/g, c => ({ "&":"&amp;","<":"&lt;",">":"&gt;","\"":"&quot;" }[c]));
}

async function refreshAll() {
  const [status, apps, procs, env] = await Promise.all([
    api("/api/status"), api("/api/apps"), api("/api/processes"), api("/api/env")
  ]);
  state.status = status;
  state.apps = apps.apps || [];
  state.procs = procs.processes || [];
  state.env = env.entries || [];
  document.getElementById("rootPath").textContent = status.root || "";
  document.getElementById("verTag").textContent = status.version ? ("v" + status.version) : "";
  document.getElementById("hostTag").textContent = (status.host || "Host") + " · " + (status.runtime_dirs || 0) + " runtimes";
  document.getElementById("appCount").textContent = state.apps.length;
  document.getElementById("runCount").textContent = state.procs.filter(p => p.running).length;
  document.getElementById("envCount").textContent = state.env.length;
  if (!state.openedInitial && status.initial_install_path) {
    state.openedInitial = true;
    state.prefillPath = status.initial_install_path;
    state.tab = "install";
  }
  render();
}

function runningProcFor(app) {
  return state.procs.find(p => p.running && p.bundle_name === app.bundle_name);
}

function render() {
  document.querySelectorAll(".nav button").forEach(b => b.classList.toggle("active", b.dataset.tab === state.tab));
  const area = document.getElementById("viewArea");
  if (state.tab === "library") renderLibrary(area);
  else if (state.tab === "install") renderInstall(area);
  else if (state.tab === "running") renderRunning(area);
  else if (state.tab === "env") renderEnv(area);
  renderInspector();
}

function renderLibrary(area) {
  const q = state.search.trim().toLowerCase();
  const list = state.apps.filter(a => !q || a.display_name.toLowerCase().includes(q) || a.bundle_name.toLowerCase().includes(q) || a.identifier.toLowerCase().includes(q));
  if (!list.length) {
    area.innerHTML = `<div class="section-head"><h2>Installed macOS Applications</h2></div>
      <div class="empty"><p style="font-size:15px;color:#fff;margin-bottom:8px">No applications in this bottle yet</p>
      <p style="margin-bottom:16px">Install a macOS ARM64 .dmg, .zip, .pkg, or .app bundle to get started.</p>
      <button class="btn primary" onclick="switchTab('install')">Install Package</button></div>`;
    return;
  }
  area.innerHTML = `<div class="section-head"><h2>Installed macOS Applications</h2><span class="pill">${list.length} apps</span></div>
    <div class="grid">${list.map(a => {
      const live = runningProcFor(a);
      const sel = state.selected && state.selected.bundle_name === a.bundle_name;
      const mono = esc((a.display_name || a.bundle_name || "?").slice(0, 2).toUpperCase());
      const rBadge = a.recipe ? `<span class="pill ${esc(a.recipe.tier)}">${esc(a.recipe.tier)}</span>` : "";
      return `<div class="card ${sel ? "selected" : ""}" onclick="selectApp('${esc(a.bundle_name)}')">
        <div class="card-top">
          <div class="icon-wrap"><img src="/api/icon?app=${encodeURIComponent(a.bundle_name)}" onerror="this.style.display='none';this.nextElementSibling.style.display='block'"><span class="monogram" style="display:none">${mono}</span></div>
          <div class="app-meta">
            <div class="app-name">${esc(a.display_name || a.bundle_name)}</div>
            <div class="app-sub">${esc(a.identifier || a.bundle_name)}</div>
          </div>
        </div>
        <div class="card-foot">
          <div class="row" style="gap:6px;flex-wrap:wrap">
            <span class="pill ${live ? "live" : ""}">${live ? "Running · PID " + live.pid : (a.version ? "v" + esc(a.version) : "ARM64")}</span>
            ${rBadge}
          </div>
          ${live
            ? `<button class="btn danger sm" onclick="event.stopPropagation();stopProc('${esc(live.id)}')">Stop</button>`
            : `<button class="btn primary sm" onclick="event.stopPropagation();launchApp('${esc(a.bundle_name)}')">Launch</button>`}
        </div>
      </div>`;
    }).join("")}</div>`;
}
)ALCHEMY_UI";

inline constexpr std::string_view ui_html_script_2 = R"ALCHEMY_UI(
function renderInspector() {
  const el = document.getElementById("inspector");
  if (!state.selected || state.tab !== "library") { el.classList.add("hidden"); return; }
  const app = state.apps.find(a => a.bundle_name === state.selected.bundle_name);
  if (!app) { el.classList.add("hidden"); return; }
  el.classList.remove("hidden");
  const live = runningProcFor(app);
  const doc = state.doctor && state.doctor.app === app.bundle_name ? state.doctor : null;
  const prof = app.profile || { preset: "auto", args: "", env_text: "", use_recipe: true, customized: false };
  const effectivePreset = prof.customized ? prof.preset : ((app.recipe && prof.use_recipe && app.recipe.recommended_preset) || prof.preset || "auto");
  const recipeHtml = app.recipe ? `
    <div class="recipe-box">
      <div class="row" style="justify-content:space-between">
        <b>Compatibility Preset · ${esc(app.recipe.name)}</b>
        <span class="pill ${esc(app.recipe.tier)}">${esc(app.recipe.tier)}</span>
      </div>
      <div style="color:var(--muted);line-height:1.4">${esc(app.recipe.notes)}</div>
      <label class="row" style="font-size:12px;color:var(--text);margin-top:2px">
        <input type="checkbox" id="useRecipeChk" ${prof.use_recipe ? "checked" : ""}> Apply built-in recipe defaults
      </label>
    </div>` : "";
  el.innerHTML = `
    <div class="row" style="justify-content:space-between">
      <div style="font-size:17px;font-weight:700">${esc(app.display_name || app.bundle_name)}</div>
      <button class="btn sm" onclick="state.selected=null;renderInspector()">✕</button>
    </div>
    <div class="app-sub" style="white-space:normal">${esc(app.guest_path)} · ${app.link_count} links ${prof.customized ? "· Saved profile" : ""}</div>
    ${recipeHtml}
    <div class="field">
      <label>Graphics / Renderer Preset</label>
      <select id="presetSel">
        <option value="auto" ${effectivePreset === "auto" ? "selected" : ""}>Automatic (Default Metal / Vulkan / GL)</option>
        <option value="opengl" ${effectivePreset === "opengl" ? "selected" : ""}>Force SDL OpenGL (SDL_RENDER_DRIVER=opengl)</option>
        <option value="vulkan" ${effectivePreset === "vulkan" ? "selected" : ""}>Prefer Vulkan / MoltenVK (--rendering-driver vulkan / --graphics=vulkan)</option>
      </select>
    </div>
    <div class="field">
      <label>Extra Launch Arguments</label>
      <input id="extraArgs" value="${esc(prof.args)}" placeholder="e.g. --window --project-manager">
    </div>
    <div class="field">
      <label>Per-App Environment Overrides (KEY=VALUE per line)</label>
      <textarea id="appEnvText" placeholder="SDL_RENDER_DRIVER=opengl">${esc(prof.env_text)}</textarea>
    </div>
    <div class="row">
      <button class="btn sm" style="flex:1" onclick="saveProfile('${esc(app.bundle_name)}')">Save Profile</button>
      <button class="btn sm" onclick="resetProfile('${esc(app.bundle_name)}')">Reset</button>
      <button class="btn sm" onclick="createShortcut('${esc(app.bundle_name)}')">${app.has_shortcut ? "Update Shortcut" : "Add Shortcut"}</button>
    </div>
    <div class="row">
      ${live
        ? `<button class="btn danger" style="flex:1" onclick="stopProc('${esc(live.id)}')">Stop (PID ${live.pid})</button>`
        : `<button class="btn primary" style="flex:1" onclick="launchApp('${esc(app.bundle_name)}',true)">Launch App</button>`}
      <button class="btn" onclick="runDoctor('${esc(app.bundle_name)}')">Doctor</button>
      <button class="btn" onclick="downloadDiagnostics('${esc(app.bundle_name)}')" title="Export diagnostics report">Diag</button>
      <button class="btn danger" onclick="uninstallApp('${esc(app.bundle_name)}')">Remove</button>
    </div>
    <div class="field">
      <label>Doctor Health Report</label>
      <div class="logbox">${doc ? esc(doc.summary) : "Click Doctor to inspect Mach-O dependencies & symbols."}</div>
    </div>
    ${live ? `<div class="field"><label>Live Output (PID ${live.pid})</label><div class="logbox" id="liveLogBox">Loading…</div></div>` : ""}
  `;
  if (live) loadLogInto(live.id, "liveLogBox");
}

function renderInstall(area) {
  area.innerHTML = `
    <div class="section-head"><h2>Install macOS ARM64 Package</h2></div>
    <div class="dropzone" id="dropzone">
      <div style="font-size:17px;font-weight:700;margin-bottom:6px">Drop a .dmg, .zip, or .pkg file here</div>
      <div style="color:var(--muted);margin-bottom:14px">or use the native browser below to pick a package file or extracted .app folder</div>
      <input type="file" id="filePick" accept=".dmg,.zip,.pkg" style="display:none">
      <div class="row" style="justify-content:center">
        <button class="btn primary" onclick="browseForInstall('package')">Browse Package…</button>
        <button class="btn" onclick="browseForInstall('app')">Browse .app Folder…</button>
        <button class="btn" onclick="document.getElementById('filePick').click()">Upload File…</button>
      </div>
    </div>
    <div style="margin-top:20px;background:var(--card);border:1px solid var(--border);border-radius:14px;padding:18px;display:flex;flex-direction:column;gap:12px">
      <div class="field"><label>Install from Local Host Path (.app, .dmg, .zip, .pkg)</label>
        <input id="localPath" placeholder="C:\\path\\to\\Game.dmg or /home/user/Game.zip"></div>
      <div class="row">
        <label class="row" style="color:var(--muted);font-size:13px"><input type="checkbox" id="optReplace"> Replace if installed</label>
        <label class="row" style="color:var(--muted);font-size:13px"><input type="checkbox" id="optShortcut" checked> Create desktop shortcut</label>
        <button class="btn primary" style="margin-left:auto" onclick="installLocal()">Install Now</button>
      </div>
      <div class="logbox" id="installLog">Ready to install.</div>
    </div>`;
  const dz = document.getElementById("dropzone");
  const fp = document.getElementById("filePick");
  const lp = document.getElementById("localPath");
  if (lp && state.prefillPath) {
    lp.value = state.prefillPath;
    state.prefillPath = "";
  }
  dz.ondragover = e => { e.preventDefault(); dz.classList.add("over"); };
  dz.ondragleave = () => dz.classList.remove("over");
  dz.ondrop = e => { e.preventDefault(); dz.classList.remove("over"); if (e.dataTransfer.files[0]) uploadPackage(e.dataTransfer.files[0]); };
  fp.onchange = () => { if (fp.files[0]) uploadPackage(fp.files[0]); };
}

function renderRunning(area) {
  area.innerHTML = `<div class="section-head"><h2>Running &amp; Recent Launches</h2></div>` +
    (state.procs.length ? `<table class="table"><thead><tr><th>App</th><th>PID</th><th>Status</th><th>Actions</th></tr></thead><tbody>
      ${state.procs.map(p => `<tr>
        <td><b>${esc(p.display_name || p.bundle_name)}</b></td>
        <td>${p.pid}</td>
        <td><span class="pill ${p.running ? "live" : ""}">${p.running ? "Running" : "Exited (" + p.exit_code + ")"}</span></td>
        <td class="row">
          <button class="btn sm" onclick="viewLog('${esc(p.id)}')">View Log</button>
          ${p.running ? `<button class="btn danger sm" onclick="stopProc('${esc(p.id)}')">Stop</button>` : ""}
        </td></tr>`).join("")}
    </tbody></table>
    <div style="margin-top:16px" class="field"><label>Console Output</label><div class="logbox" id="procLogBox" style="max-height:360px">Select a process to view output.</div></div>`
    : `<div class="empty">No apps launched in this session yet.</div>`);
  if (state.activeLogId) loadLogInto(state.activeLogId, "procLogBox");
}

function renderEnv(area) {
  area.innerHTML = `<div class="section-head"><h2>Bottle Environment Variables</h2></div>
    <div class="row" style="margin-bottom:14px">
      <input class="search" id="envKey" placeholder="KEY (e.g. SDL_RENDER_DRIVER)">
      <input class="search" id="envVal" placeholder="VALUE (e.g. opengl)">
      <button class="btn primary" onclick="setEnv()">Set Variable</button>
    </div>
    ${state.env.length ? `<table class="table"><thead><tr><th>Variable</th><th>Value</th><th></th></tr></thead><tbody>
      ${state.env.map(e => `<tr><td><code>${esc(e.key)}</code></td><td><code>${esc(e.value)}</code></td>
        <td style="text-align:right"><button class="btn danger sm" onclick="unsetEnv('${esc(e.key)}')">Unset</button></td></tr>`).join("")}
    </tbody></table>` : `<div class="empty">No per-bottle environment overrides configured.</div>`}`;
}

function switchTab(t) { state.tab = t; render(); }
)ALCHEMY_UI";

inline constexpr std::string_view ui_html_script_3 = R"ALCHEMY_UI(
function selectApp(bundle) { state.selected = state.apps.find(a => a.bundle_name === bundle) || null; render(); }

async function saveProfile(bundle) {
  const preset = document.getElementById("presetSel")?.value || "auto";
  const args = document.getElementById("extraArgs")?.value || "";
  const env_text = document.getElementById("appEnvText")?.value || "";
  const chk = document.getElementById("useRecipeChk");
  const use_recipe = chk ? chk.checked : true;
  try {
    await api("/api/profile", { method:"POST", headers:{"Content-Type":"application/json"},
      body:JSON.stringify({ app:bundle, preset, args, env_text, use_recipe }) });
    toast("Saved profile for " + bundle);
    await refreshAll();
  } catch (e) { toast("Save failed: " + e.message); }
}

async function resetProfile(bundle) {
  try {
    await api("/api/profile", { method:"POST", headers:{"Content-Type":"application/json"},
      body:JSON.stringify({ app:bundle, reset:true }) });
    toast("Reset profile for " + bundle);
    await refreshAll();
  } catch (e) { toast("Reset failed: " + e.message); }
}

async function createShortcut(bundle) {
  try {
    const res = await api("/api/shortcut", { method:"POST", headers:{"Content-Type":"application/json"},
      body:JSON.stringify({ app:bundle }) });
    toast("Shortcut created: " + (res.shortcut || bundle));
    await refreshAll();
  } catch (e) { toast("Shortcut failed: " + e.message); }
}

function downloadDiagnostics(bundle = "") {
  const url = "/api/diagnostics" + (bundle ? ("?app=" + encodeURIComponent(bundle)) : "");
  window.location.href = url;
  toast("Exporting diagnostics report…");
}

async function browseForInstall(mode) {
  try {
    const res = await api("/api/browse", { method:"POST", headers:{"Content-Type":"application/json"},
      body:JSON.stringify({ mode }) });
    if (!res.cancelled && res.path) {
      const lp = document.getElementById("localPath");
      if (lp) lp.value = res.path;
      toast("Selected " + res.path);
    }
  } catch (e) {
    if (mode === "package") document.getElementById("filePick")?.click();
    else toast("Native folder picker unavailable — paste the path below");
  }
}

async function checkUpdates(manual = false) {
  try {
    const res = await api("/api/updates" + (manual ? "?force=1" : ""));
    const banner = document.getElementById("updateBanner");
    if (res.update_available && res.latest) {
      banner.innerHTML = `<div><b>Update available:</b> ${esc(res.latest)} (current v${esc(res.current)})</div>
        <a href="${esc(res.url)}" target="_blank" rel="noopener">Open GitHub Release →</a>`;
      banner.classList.remove("hidden");
      if (manual) toast("Update available: " + res.latest);
    } else if (manual) {
      toast(res.checked ? ("Up to date (v" + res.current + ")") : (res.error || "Could not check updates"));
    }
  } catch (e) {
    if (manual) toast("Update check failed: " + e.message);
  }
}

async function launchApp(bundle, fromInspector = false) {
  const payload = { app: bundle };
  if (fromInspector) {
    payload.preset = document.getElementById("presetSel")?.value || "auto";
    payload.args = document.getElementById("extraArgs")?.value || "";
  }
  try {
    const res = await api("/api/launch", { method:"POST", headers:{"Content-Type":"application/json"}, body:JSON.stringify(payload) });
    state.activeLogId = res.id;
    toast("Launched " + bundle + " (PID " + res.pid + ")");
    await refreshAll();
  } catch (e) { toast("Launch failed: " + e.message); }
}

async function stopProc(id) {
  try { await api("/api/stop", { method:"POST", headers:{"Content-Type":"application/json"}, body:JSON.stringify({ id }) }); toast("Stopped process"); await refreshAll(); }
  catch (e) { toast("Stop failed: " + e.message); }
}

async function runDoctor(bundle) {
  state.doctor = { app: bundle, summary: "Running dependency & symbol audit…" };
  renderInspector();
  try {
    const res = await api("/api/doctor?app=" + encodeURIComponent(bundle));
    const missingDeps = [];
    const badImports = [];
    const reqs = [];
    for (const img of (res.images || [])) {
      for (const d of (img.dependencies || [])) {
        if (d.status === "missing" && !d.weak) missingDeps.push(d.identity);
      }
      for (const imp of (img.imports || [])) {
        if ((imp.status === "unresolved" || imp.status === "unsupported") && !imp.weak) {
          badImports.push((imp.library ? (imp.library + ":") : "") + imp.symbol);
        }
      }
      for (const r of (img.requirements || [])) reqs.push(r);
    }
    const uniq = arr => [...new Set(arr)];
    const uDeps = uniq(missingDeps), uImps = uniq(badImports), uReqs = uniq(reqs);
    const lines = [];
    if (res.supported) {
      lines.push("HEALTHY (" + (res.images || []).length + " images checked, 0 missing deps, 0 unresolved symbols)");
    } else {
      lines.push("ISSUES DETECTED (" + uDeps.length + " missing deps, " + uImps.length + " unresolved/unsupported symbols)");
      if (uReqs.length) lines.push("\nRequirements:\n  - " + uReqs.slice(0, 12).join("\n  - "));
      if (uDeps.length) lines.push("\nMissing libraries:\n  - " + uDeps.slice(0, 12).join("\n  - "));
      if (uImps.length) lines.push("\nUnresolved/unsupported symbols:\n  - " + uImps.slice(0, 15).join("\n  - "));
    }
    state.doctor = { app: bundle, summary: lines.join("\n") };
    renderInspector();
  } catch (e) {
    state.doctor = { app: bundle, summary: "Doctor error: " + e.message };
    renderInspector();
  }
}

async function uninstallApp(bundle) {
  if (!confirm("Uninstall " + bundle + " from this bottle?")) return;
  try {
    await api("/api/uninstall", { method:"POST", headers:{"Content-Type":"application/json"}, body:JSON.stringify({ app:bundle }) });
    state.selected = null;
    toast("Uninstalled " + bundle);
    await refreshAll();
  } catch (e) { toast("Uninstall failed: " + e.message); }
}

async function installLocal() {
  const p = document.getElementById("localPath").value.trim();
  if (!p) return toast("Enter a package path first");
  const log = document.getElementById("installLog");
  log.textContent = "Installing " + p + " …";
  try {
    const res = await api("/api/install", { method:"POST", headers:{"Content-Type":"application/json"},
      body:JSON.stringify({ path:p, replace:document.getElementById("optReplace").checked, shortcut:document.getElementById("optShortcut").checked }) });
    log.textContent = res.log || ("Installed to " + res.destination);
    toast("Installed successfully");
    await refreshAll();
  } catch (e) { log.textContent = "Error: " + e.message; toast("Install failed"); }
}

async function uploadPackage(file) {
  const log = document.getElementById("installLog");
  log.textContent = "Uploading & installing " + file.name + " (" + (file.size / 1048576).toFixed(1) + " MB)…";
  try {
    const replace = document.getElementById("optReplace").checked ? "1" : "0";
    const res = await api("/api/upload?filename=" + encodeURIComponent(file.name) + "&replace=" + replace, { method:"POST", body:file });
    log.textContent = res.log || ("Installed to " + res.destination);
    toast("Installed " + file.name);
    await refreshAll();
  } catch (e) { log.textContent = "Error: " + e.message; toast("Upload install failed"); }
}

async function loadLogInto(id, elemId) {
  try {
    const res = await api("/api/logs?id=" + encodeURIComponent(id));
    const el = document.getElementById(elemId);
    if (el) { el.textContent = res.log || "(no output yet)"; el.scrollTop = el.scrollHeight; }
  } catch {}
}
function viewLog(id) { state.activeLogId = id; loadLogInto(id, "procLogBox"); }

async function setEnv() {
  const key = document.getElementById("envKey").value.trim();
  const value = document.getElementById("envVal").value;
  if (!key) return toast("Enter a variable name");
  try {
    await api("/api/env", { method:"POST", headers:{"Content-Type":"application/json"}, body:JSON.stringify({ action:"set", key, value }) });
    toast("Saved " + key);
    await refreshAll();
  } catch (e) { toast(e.message); }
}
async function unsetEnv(key) {
  try {
    await api("/api/env", { method:"POST", headers:{"Content-Type":"application/json"}, body:JSON.stringify({ action:"unset", key }) });
    toast("Removed " + key);
    await refreshAll();
  } catch (e) { toast(e.message); }
}

document.querySelectorAll(".nav button").forEach(b => b.onclick = () => switchTab(b.dataset.tab));
document.getElementById("searchInput").oninput = e => { state.search = e.target.value; render(); };
document.getElementById("refreshBtn").onclick = refreshAll;
document.getElementById("quickInstallBtn").onclick = () => switchTab("install");
document.getElementById("updateBtn").onclick = () => checkUpdates(true);
document.getElementById("diagBtn").onclick = () => downloadDiagnostics(state.selected ? state.selected.bundle_name : "");
document.getElementById("switchRootBtn").onclick = async () => {
  let next = "";
  try {
    const res = await api("/api/browse", { method:"POST", headers:{"Content-Type":"application/json"},
      body:JSON.stringify({ mode:"folder", initial_dir: state.status.root || "" }) });
    if (res.cancelled) return;
    next = res.path || "";
  } catch {
    next = prompt("Enter path to an Alchemy bottle (root directory):", state.status.root || "") || "";
  }
  if (!next || next === state.status.root) return;
  try {
    await api("/api/root", { method:"POST", headers:{"Content-Type":"application/json"}, body:JSON.stringify({ root:next, create:true }) });
    state.selected = null;
    toast("Switched bottle to " + next);
    await refreshAll();
  } catch (e) { toast(e.message); }
};
document.getElementById("quitBtn").onclick = async () => {
  try { await api("/api/quit", { method:"POST" }); } catch {}
  toast("Alchemy closed");
  setTimeout(() => window.close(), 150);
};

refreshAll().then(() => checkUpdates(false));
setInterval(() => { if (state.procs.some(p => p.running)) refreshAll(); }, 3000);
</script>
</body>
</html>
)ALCHEMY_UI";

} // namespace alchemy::ui_detail
