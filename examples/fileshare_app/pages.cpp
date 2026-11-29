#include "pages.hpp"

#include "hs/utils/strings.hpp"

#include <array>
#include <utility>

namespace fileshare {

namespace {

constexpr std::string_view kCss = R"CSS(
* { margin: 0; padding: 0; box-sizing: border-box; }
body { font-family: "Segoe UI", Tahoma, Geneva, Verdana, sans-serif; background: #f3f6fa; color: #222; min-height: 100vh; }
[hidden] { display: none !important; }

/* login */
body.login { background: #eef2ff; color: #111827; display: flex; justify-content: center; align-items: center; padding: 24px; }
.login-card { width: min(520px, 100%); background: white; border-radius: 24px; box-shadow: 0 25px 60px rgba(15, 23, 42, 0.12); padding: 36px; }
.logo { font-size: 28px; font-weight: 700; color: #1e293b; margin-bottom: 20px; }
.subtitle { color: #475569; margin-bottom: 32px; line-height: 1.6; }
.field { margin-bottom: 20px; }
label { display: block; margin-bottom: 10px; font-size: 14px; color: #475569; }
input, select { width: 100%; border: 1px solid #e2e8f0; border-radius: 14px; padding: 14px 16px; font-size: 15px; color: #0f172a; background: #f8fafc; }
input:focus, select:focus { outline: none; border-color: #6366f1; background: white; }
.primary { width: 100%; padding: 14px 16px; border-radius: 14px; border: none; background: #4f46e5; color: white; font-size: 15px; font-weight: 700; cursor: pointer; box-shadow: 0 12px 30px rgba(79, 70, 229, 0.18); }
.primary:hover { background: #4338ca; }
.help-text { margin-top: 18px; font-size: 13px; color: #64748b; text-align: center; }
.error { margin-bottom: 20px; padding: 14px 16px; border-radius: 14px; background: #fee2e2; color: #b91c1c; border: 1px solid #fecaca; }

/* app shell */
body.app { display: flex; flex-direction: column; }
.topbar { height: 60px; background: #1e293b; color: white; display: flex; align-items: center; justify-content: space-between; padding: 0 24px; font-size: 20px; font-weight: 600; box-shadow: 0 2px 10px rgba(0,0,0,0.15); }
.topbar .mark { color: #38bdf8; margin-right: 10px; }
.topbar button { border: none; background: #e2e8f0; color: #1e293b; border-radius: 14px; padding: 10px 16px; cursor: pointer; }
.topbar button:hover { background: #cbd5e1; }
.container { display: flex; flex: 1; padding: 24px; gap: 20px; }
.sidebar { width: 240px; background: white; border-radius: 20px; border: 1px solid #e2e8f0; padding: 24px; box-shadow: 0 10px 20px rgba(0,0,0,0.05); }
.sidebar h3 { font-size: 14px; text-transform: uppercase; color: #666; margin-bottom: 15px; }
.sidebar ul { list-style: none; }
.sidebar li { padding: 12px 14px; border-radius: 12px; margin-bottom: 8px; color: #334155; }
.sidebar li:hover, .sidebar li.active { background: #e8f0fe; color: #1a73e8; font-weight: 600; }
.sidebar a { color: inherit; text-decoration: none; display: block; }
.content { flex: 1; background: white; border-radius: 20px; padding: 28px; box-shadow: 0 10px 20px rgba(0,0,0,0.05); }
.breadcrumb { font-size: 14px; color: #666; margin-bottom: 20px; }
.section-header { display: flex; align-items: center; justify-content: space-between; margin-bottom: 20px; }
.section-header h2 { font-size: 24px; color: #111827; }
.section-header p, .count { font-size: 14px; color: #475569; }
.files-grid { display: grid; grid-template-columns: repeat(auto-fill, minmax(180px, 1fr)); gap: 18px; }
.file-card { background: #f8fafc; border-radius: 16px; padding: 18px; text-align: center; box-shadow: 0 8px 16px rgba(15,23,42,0.05); display: flex; flex-direction: column; align-items: center; }
.file-card:hover { transform: translateY(-4px); }
.file-icon { font-size: 40px; margin-bottom: 14px; }
.file-name { font-size: 16px; font-weight: 700; margin-bottom: 6px; color: #0f172a; word-break: break-all; }
.file-meta { font-size: 13px; color: #64748b; }
.file-actions { display: flex; justify-content: center; gap: 10px; margin-top: 14px; }
.action-button { padding: 8px 12px; border-radius: 999px; border: 1px solid #cbd5e1; background: white; color: #1e293b; font-size: 13px; text-decoration: none; }
.action-button:hover { background: #e8f0fe; border-color: #a5b4fc; color: #1d4ed8; }
.empty-state { color: #475569; font-size: 15px; padding: 20px; text-align: center; border: 1px dashed #cbd5e1; border-radius: 16px; background: #f8fafc; }
.footer { background: white; border-top: 1px solid #e2e8f0; padding: 16px 24px; font-size: 13px; color: #64748b; margin: 0 24px 24px; border-radius: 0 0 20px 20px; }

/* holidays */
.card { max-width: 720px; margin: 0 auto; }
.row { display: flex; gap: 10px; align-items: center; }
.row button { width: auto; }
.small { font-size: 13px; color: #64748b; margin-top: 6px; }
.result { margin-top: 16px; padding: 12px; background: #f8fafc; border-radius: 8px; line-height: 1.7; }
)CSS";

constexpr std::string_view kLoginJs = R"JS('use strict';
const params = new URLSearchParams(window.location.search);
if (params.get('error') === 'invalid') {
  const el = document.getElementById('errorMessage');
  el.textContent = 'Invalid username or password. Please try again.';
  el.hidden = false;
}
)JS";

// Shared by the two signed-in pages: session info (incl. the CSRF token) and logout.
constexpr std::string_view kCommonJs = R"JS(
async function loadSession() {
  const r = await fetch('/api/session', { credentials: 'same-origin' });
  if (r.status === 401) { window.location.href = '/login'; return null; }
  if (!r.ok) throw new Error('HTTP ' + r.status);
  return r.json();
}
function wireLogout(csrf) {
  document.getElementById('logoutButton').addEventListener('click', async () => {
    await fetch('/logout', { method: 'POST', headers: { 'X-CSRF-Token': csrf }, credentials: 'same-origin' });
    window.location.href = '/login';
  });
}
)JS";

constexpr std::string_view kDashboardJs = R"JS('use strict';
function fileCard(entry) {
  const card = document.createElement('div');
  card.className = 'file-card';
  const icon = document.createElement('div');
  icon.className = 'file-icon';
  icon.textContent = entry.folder ? '\u{1F4C2}' : entry.name.endsWith('.html') ? '\u{1F310}' : '\u{1F4C4}';
  const name = document.createElement('div');
  name.className = 'file-name';
  name.textContent = entry.name;                 // textContent: a file name is data, never markup
  const meta = document.createElement('div');
  meta.className = 'file-meta';
  meta.textContent = entry.folder ? 'Folder' : formatSize(entry.size);
  card.append(icon, name, meta);
  if (!entry.folder) {
    const actions = document.createElement('div');
    actions.className = 'file-actions';
    const view = document.createElement('a');
    view.className = 'action-button';
    view.href = '/files/' + encodeURIComponent(entry.name);
    view.target = '_blank';
    view.rel = 'noopener';
    view.textContent = 'View';
    const download = document.createElement('a');
    download.className = 'action-button';
    download.href = '/download/' + encodeURIComponent(entry.name);
    download.textContent = 'Download';
    actions.append(view, download);
    card.append(actions);
  }
  return card;
}
function formatSize(n) {
  if (n < 1024) return n + ' B';
  if (n < 1024 * 1024) return (n / 1024).toFixed(1) + ' KB';
  return (n / 1024 / 1024).toFixed(1) + ' MB';
}
async function main() {
  const grid = document.getElementById('filesGrid');
  try {
    const data = await loadSession();
    if (!data) return;
    wireLogout(data.csrf);
    document.getElementById('folderName').textContent = 'Folder: ' + data.user;
    const n = data.entries.length;
    document.getElementById('fileCount').textContent = n + (n === 1 ? ' item' : ' items');
    grid.replaceChildren();
    if (n === 0) {
      const empty = document.createElement('div');
      empty.className = 'empty-state';
      empty.textContent = 'Your folder is empty. Refresh after adding files.';
      grid.append(empty);
      return;
    }
    for (const entry of data.entries) grid.append(fileCard(entry));
  } catch (e) {
    const err = document.createElement('div');
    err.className = 'empty-state';
    err.textContent = 'Could not load your folder. Refresh the page or try again later.';
    grid.replaceChildren(err);
  }
}
main();
)JS";

constexpr std::string_view kHolidayJs = R"JS('use strict';
let csrf = '';
const $ = (id) => document.getElementById(id);
function show(lines) {                      // lines: [label, value] pairs, rendered as text
  const out = $('output');
  out.replaceChildren();
  for (const [label, value] of lines) {
    const row = document.createElement('div');
    const strong = document.createElement('strong');
    strong.textContent = label + ': ';
    row.append(strong, document.createTextNode(String(value)));
    out.append(row);
  }
  out.hidden = false;
}
function daysBetween(a, b) {
  const ms = 24 * 60 * 60 * 1000;
  return Math.round((Date.UTC(b.getUTCFullYear(), b.getUTCMonth(), b.getUTCDate()) -
                     Date.UTC(a.getUTCFullYear(), a.getUTCMonth(), a.getUTCDate())) / ms);
}
async function refreshKeyStatus() {
  const r = await fetch('/api/holiday/key', { credentials: 'same-origin' });
  if (!r.ok) return;
  const j = await r.json();
  $('keyStatus').textContent = j.configured ? 'A key is saved (' + (j.hint || 'set') + '). Enter a new one to replace it.'
                                            : 'No key saved yet.';
}
async function checkHoliday() {
  $('output').hidden = true;
  $('status').textContent = 'Checking...';
  const params = new URLSearchParams({ country: $('country').value.trim() || 'US', year: $('yearSelect').value });
  if ($('asOfDate').value) params.set('as_of', $('asOfDate').value);
  try {
    const r = await fetch('/api/holiday/next?' + params.toString(), { credentials: 'same-origin' });
    const j = await r.json();
    if (!r.ok || j.error) { show([['Error', j.error || ('HTTP ' + r.status)]]); $('status').textContent = ''; return; }
    const ref = $('asOfDate').value ? new Date($('asOfDate').value + 'T00:00:00Z') : new Date();
    show([['Next holiday', j.name], ['Date', j.date], ['Days from the reference date', daysBetween(ref, new Date(j.date + 'T00:00:00Z'))]]);
    $('status').textContent = 'Done';
  } catch (e) { show([['Error', 'network error']]); $('status').textContent = ''; }
}
async function saveKey() {
  const key = $('apiKey').value.trim();
  if (!key) { $('status').textContent = 'Enter a key to save'; return; }
  $('status').textContent = 'Saving...';
  const r = await fetch('/api/holiday/key', {
    method: 'POST', credentials: 'same-origin',
    headers: { 'Content-Type': 'application/json', 'X-CSRF-Token': csrf },
    body: JSON.stringify({ api_key: key }),   // in the body, never in a URL
  });
  $('apiKey').value = '';
  $('status').textContent = r.ok ? 'Saved' : 'Save failed';
  refreshKeyStatus();
}
function updateAsOfBounds() {
  const y = $('yearSelect').value;
  const a = $('asOfDate');
  a.min = y + '-01-01';
  a.max = y + '-12-31';
  if (a.value && (a.value < a.min || a.value > a.max)) a.value = '';
}
async function main() {
  const s = await loadSession();
  if (!s) return;
  csrf = s.csrf;
  wireLogout(csrf);
  $('check').addEventListener('click', checkHoliday);
  $('save').addEventListener('click', saveKey);
  $('yearSelect').addEventListener('change', updateAsOfBounds);
  updateAsOfBounds();
  refreshKeyStatus();
}
main();
)JS";

// The shared page chrome for signed-in pages.
std::string appShell(std::string_view title, std::string_view active, std::string_view mainHtml,
                     std::string_view script) {
    std::string page = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>)HTML";
    page += title;
    page += R"HTML(</title>
<link rel="stylesheet" href="/assets/app.css">
</head>
<body class="app">
<div class="topbar">
  <div><span class="mark">&#128193;</span> Aaron's File Explorer</div>
  <button id="logoutButton" type="button">Log out</button>
</div>
<div class="container">
  <nav class="sidebar">
    <h3>Quick Access</h3>
    <ul>
      <li)HTML";
    page += active == "home" ? R"( class="active")" : "";
    page += R"HTML(><a href="/dashboard">Home</a></li>
      <li)HTML";
    page += active == "holiday" ? R"( class="active")" : "";
    page += R"HTML(><a href="/holiday">Holidays (API)</a></li>
    </ul>
  </nav>
  <main class="content">
)HTML";
    page += mainHtml;
    page += R"HTML(
  </main>
</div>
<div class="footer">This page shows only the contents of your own folder.</div>
<script src="/assets/common.js"></script>
<script src="/assets/)HTML";
    page += script;
    page += R"HTML("></script>
</body>
</html>
)HTML";
    return page;
}

}  // namespace

std::optional<Asset> asset(std::string_view name) {
    static constexpr std::array<std::pair<std::string_view, Asset>, 5> kAssets = {{
        {"app.css", {kCss, "text/css; charset=utf-8"}},
        {"login.js", {kLoginJs, "text/javascript; charset=utf-8"}},
        {"common.js", {kCommonJs, "text/javascript; charset=utf-8"}},
        {"dashboard.js", {kDashboardJs, "text/javascript; charset=utf-8"}},
        {"holiday.js", {kHolidayJs, "text/javascript; charset=utf-8"}},
    }};
    for (const auto& [n, a] : kAssets) {
        if (n == name) return a;
    }
    return std::nullopt;
}

std::string loginPage(std::string_view csrfToken) {
    std::string page = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Login - Aaron File Directory</title>
<link rel="stylesheet" href="/assets/app.css">
</head>
<body class="login">
<div class="login-card">
  <div class="logo">Aaron's File Directory</div>
  <div class="subtitle">Enter the username and password provided by Aaron to access your private folder.</div>
  <div id="errorMessage" class="error" hidden></div>
  <form method="POST" action="/login">
    <input type="hidden" name="csrf" value=")HTML";
    page += hs::utils::htmlEscape(csrfToken);
    page += R"HTML(">
    <div class="field">
      <label for="username">Username</label>
      <input id="username" name="username" type="text" autocomplete="username" required>
    </div>
    <div class="field">
      <label for="password">Password</label>
      <input id="password" name="password" type="password" autocomplete="current-password" required>
    </div>
    <button class="primary" type="submit">Sign In</button>
  </form>
  <div class="help-text">Only preconfigured accounts can sign in. Contact the administrator for credentials.</div>
</div>
<script src="/assets/login.js"></script>
</body>
</html>
)HTML";
    return page;
}

std::string dashboardPage() {
    return appShell("Aaron File Directory", "home",
                    R"HTML(<div class="breadcrumb">Home / Web Server / Your Folder</div>
    <div class="section-header">
      <div>
        <h2>Your personal folder</h2>
        <p id="folderName">Loading your folder...</p>
      </div>
      <div id="fileCount" class="count"></div>
    </div>
    <div class="files-grid" id="filesGrid"></div>)HTML",
                    "dashboard.js");
}

std::string holidayPage() {
    return appShell("Holiday Checker", "holiday", R"HTML(<div class="card">
    <div class="section-header"><h2>Holiday Checker</h2></div>
    <div class="field">
      <label for="apiKey">Festivo API key</label>
      <input id="apiKey" type="password" autocomplete="off" placeholder="tok_v3_...">
      <div id="keyStatus" class="small"></div>
    </div>
    <div class="field">
      <label for="country">Country (ISO)</label>
      <input id="country" value="US" maxlength="3">
    </div>
    <div class="field">
      <label for="yearSelect">Year (archival)</label>
      <select id="yearSelect">
        <option value="2025">2025</option><option value="2024">2024</option><option value="2023">2023</option>
        <option value="2022">2022</option><option value="2021">2021</option>
      </select>
      <div class="small">This server provides archival holiday data only (2021-2025).</div>
    </div>
    <div class="field">
      <label for="asOfDate">As-of date (optional, within the selected year)</label>
      <input id="asOfDate" type="date">
    </div>
    <div class="row">
      <button id="check" class="primary" type="button">Check Next Holiday</button>
      <button id="save" class="primary" type="button">Save API Key</button>
      <div id="status" class="small"></div>
    </div>
    <div id="output" class="result" hidden></div>
  </div>)HTML",
                    "holiday.js");
}

}  // namespace fileshare
