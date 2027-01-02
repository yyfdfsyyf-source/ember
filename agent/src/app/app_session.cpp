#include "agent/app.hpp"
#include "agent/background.hpp"
#include "agent/http.hpp"
#include "agent/loop.hpp"
#include "agent/metrics.hpp"
#include "agent/mode.hpp"
#include "agent/prompts.hpp"
#include "agent/session.hpp"
#include "agent/usage.hpp"
#include "agent/version.hpp"
#include "tui/utf8.hpp"
#include "wcwidth.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

#include "../app_internal.hpp"

namespace agent {
using namespace app_detail;

bool App::init(AppConfig const& cfg) {
  cfg_ = cfg;
  // Apply the theme before restoreSession()/fillConvoFromMessages() render
  // markdown runs: otherwise the restore path stamps runs with a zero theme
  // (attrs only, no fg/bg) and previously md-formatted text comes back plain.
  applyTheme(cfg_.theme, cfg_.themeOverride);
  registerBuiltinTools(tools_);
  if (!cfg_.shellEnabled) tools_.setEnabled("shell_exec", false);
  // Workspace wiring: absolutize the file-ish settings paths BEFORE any
  // chdir, then make the active workspace the process CWD and install the
  // out-of-bounds approval guard on the registry (covers every tool,
  // run_code steps and sub-agents alike).
  {
    auto absArg = [](std::string& s) {
      if (s.empty()) return;
      std::error_code ec;
      std::filesystem::path p(s);
      if (p.is_relative()) {
        auto a = std::filesystem::absolute(p, ec);
        if (!ec) s = a.string();
      }
    };
    absArg(cfg_.settingsPath);
    absArg(cfg_.tracePath);
    absArg(cfg_.rulesPath);
    absArg(cfg_.pluginsDir);
  }
  tools_.setGuard([this](std::string const& t, std::string const& a) {
    return workspaceGuard(t, a);
  });
  applyActiveWorkspace();
  if (cfg_.defaultBaseUrl.empty()) {
    cfg_.defaultBaseUrl = cfg_.baseUrl;  // remember the pristine connection
    cfg_.defaultApiKey = cfg_.apiKey;
  }
  applyProviderForModel(cfg_.model);  // grouped model: its provider wins at startup
  if (!client_.configure(cfg_.baseUrl, cfg_.apiKey)) return false;
  setAskUserCallback([this](std::string const& q) { return askUser(q); });
  setSubagentCallback([this](std::string const& d, std::string const& p) {
    return runSubagent(d, p);
  });
  setSubagentParallelCallback([this](std::string const& tasksJson) {
    return runSubagentsParallel(tasksJson);
  });
  // Mirror sub-agent tool activity into the main event queue (TUI/serve/
  // trajectory all consume from there). pushEvent is mutex-guarded, so the
  // parallel worker threads are safe.
  setSubagentEventCallback([this](StreamEvent const& ev, int id) {
    StreamEvent copy = ev;
    copy.subagent = id;
    pushEvent(copy);
  });
  // Creator-mode introspection tools (advertised/run only in creator mode).
  tools_.add({.name = "list_tools",
              .description = "List every currently registered tool (name, enabled, "
                             "description). Use in creator mode to inspect the runtime.",
              .parameters = mini::Value::makeObject(),
              .run = [this](std::string const&) {
                mini::Value arr = mini::Value::makeArray();
                for (auto const& nm : tools_.names()) {
                  Tool const* t = tools_.find(nm);
                  mini::Value o = mini::Value::makeObject();
                  o.set("name", mini::Value::makeString(nm));
                  o.set("enabled", mini::Value::makeBool(t && t->enabled));
                  if (t) o.set("description", mini::Value::makeString(t->description));
                  arr.arr.push_back(std::move(o));
                }
                return mini::dump(arr);
              }});
  tools_.add({.name = "get_config",
              .description = "Return the current runtime configuration (model, base URL, "
                             "budget, theme, mode, plugin/session paths, cost estimates). "
                             "Use in creator mode to see how the agent is composed.",
              .parameters = mini::Value::makeObject(),
              .run = [this](std::string const&) {
                mini::Value o = mini::Value::makeObject();
                o.set("model", mini::Value::makeString(cfg_.model));
                o.set("base_url", mini::Value::makeString(cfg_.baseUrl));
                o.set("mode", mini::Value::makeString(cfg_.mode));
                o.set("direction", mini::Value::makeString(cfg_.direction));
                o.set("active_scenario", mini::Value::makeString(modeToString(activeScenario_)));
                o.set("active_direction", mini::Value::makeString(directionToString(activeDirection_)));
                o.set("budget_tokens", mini::Value::makeInt((int64_t)cfg_.budgetTokens));
                o.set("tool_result_cap", mini::Value::makeInt((int64_t)cfg_.toolResultCap));
                o.set("shell_enabled", mini::Value::makeBool(cfg_.shellEnabled));
                o.set("theme", mini::Value::makeString(cfg_.theme));
                o.set("plugins_dir", mini::Value::makeString(cfg_.pluginsDir));
                o.set("mcp_servers", mini::Value::makeInt((int64_t)cfg_.mcpServers.size()));
                o.set("rules_path", mini::Value::makeString(cfg_.rulesPath));
                o.set("session_dir", mini::Value::makeString(cfg_.sessionDir));
                {
                  std::error_code ec;
                  o.set("cwd", mini::Value::makeString(
                                   std::filesystem::current_path(ec).string()));
                  mini::Value ws = mini::Value::makeArray();
                  for (auto const& w : cfg_.workspaces)
                    ws.arr.push_back(mini::Value::makeString(w));
                  o.set("workspaces", std::move(ws));
                  o.set("active_workspace", mini::Value::makeInt((int64_t)cfg_.activeWorkspace));
                  o.set("workspace_guard", mini::Value::makeBool(cfg_.workspaceGuard));
                }
                o.set("cost_in_per_m", mini::Value::makeDouble(cfg_.costInPerM));
                o.set("cost_out_per_m", mini::Value::makeDouble(cfg_.costOutPerM));
                o.set("cost_budget_usd", mini::Value::makeDouble(cfg_.costBudgetUsd));
                return mini::dump(o);
              }});
  backgroundRunner().setNotifier(
      [this](std::string const& id, int exitCode, bool timedOut,
             std::string const& tail) {
        std::string note = exitCode == 0
                               ? "后台任务 " + id + " 已完成 (exit 0)"
                               : "后台任务 " + id + " 已结束 (exit " +
                                     std::to_string(exitCode) +
                                     (timedOut ? ", 超时自动终止" : "") + ")";
        std::string full = note;
        if (!tail.empty()) full += "\n最新输出:\n" + tail;
        StreamEvent ev;
        ev.kind = StreamKind::Background;
        ev.text = full;
        pushEvent(ev);
        std::lock_guard lk(bgMutex_);
        std::string owner;
        auto oit = bgOwners_.find(id);
        if (oit != bgOwners_.end()) owner = oit->second;
        if (owner.empty() || owner == bgCurrentSession_)
          bgNotes_.push_back(full);
        else
          bgNotesBySession_[owner].push_back(full);
      });
  // Snapshot the always-available tool set; plugin/MCP tools registered below
  // are auto-advertised in makeToolSubset from the start.
  builtinNames_ = tools_.names();
  loadPlugins();
  for (auto const& ms : cfg_.mcpServers) {
    if (!ms.enabled || ms.name.empty() || ms.command.empty()) continue;
    auto m = std::make_unique<PluginProcess>();
    std::string e = m->startMcp(ms);
    if (!e.empty()) {
      setStatus("mcp " + ms.name + ": " + e);
      continue;
    }
    e = m->registerTools(tools_, ms.name + "_");
    if (!e.empty()) {
      setStatus("mcp " + ms.name + ": " + e);
      continue;
    }
    mcp_.push_back(std::move(m));
  }
  if (cfg_.sessionPath.empty() && cfg_.sessionDir.empty()) {
    traj_.open(cfg_.tracePath);
    return true;
  }
  restoreSession();
  traj_.open(cfg_.tracePath);
  return true;
}

// Rebuild the conversation pane from `messages_` (used by restore/switch).
void App::fillConvoFromMessages() {
  convo_.clear();
  for (auto const& m : messages_) {
    if (m.role == "user") {
      convo_.append("", stAssistant());
      appendUserCard(toPlainText(m.content));
    } else if (m.role == "assistant") {
      for (auto const& tc : m.toolCalls) {
        convo_.append("   \xE2\x9A\x99 " + tc.name + " " + excerpt(tc.arguments, 80) + "\n",
                      stTool());
      }
      if (!m.content.empty()) {
        convo_.append("", stAssistant());
        convo_.appendMarkdown(m.content, mdTheme());
      }
    } else if (m.role == "tool") {
      convo_.append("    \xE2\x86\xB3 " + excerpt(toPlainText(m.content), 120) + "\n",
                    stToolResult());
    }
  }
  scrollAnchor_ = -1;
}

void App::restoreSession() {
  if (cfg_.sessionPath.empty() && cfg_.sessionDir.empty()) return;
  std::vector<Message> msgs;
  std::string model;
  std::vector<agent::SessionInfo> list;
  std::string target;
  if (!cfg_.sessionPath.empty()) {
    // Legacy single-file mode.
    target = cfg_.sessionPath;
  } else {
    // Multi-session dir: resume the most recently saved session, if any.
    agent::listSessions(cfg_.sessionDir, list);
    if (list.empty()) return;
    for (auto const& s : list) {
      if (s.msgCount > 0 && s.savedAt > 0) {
        target = s.path;
        break;
      }
    }
    if (target.empty()) return;
  }
  int lr = loadSession(target, msgs, model);
  if (lr <= 0) {
    std::string why = lr == 0 ? "file not found"
                     : lr == -1 ? "JSON parse failed"
                                : "messages field missing";
    appendError("session resume failed: " + target + " (" + why + ")");
    return;
  }
  {
    std::lock_guard lk(msgsMutex_);
    messages_ = std::move(msgs);
  }
  fillConvoFromMessages();
  if (!model.empty() && model != cfg_.model) cfg_.model = model;
  if (cfg_.sessionDir.empty()) {
    setStatus("resumed session: " + target);
  } else {
    for (auto const& s : list) {
      if (s.path == target) {
        curSessId_ = s.id;
        curSessTitle_ = s.title;
        break;
      }
    }
    std::string name = curSessTitle_.empty() ? curSessId_ : curSessTitle_;
    if (curSessId_.empty()) curSessId_ = agent::makeSessionId();
    {
      std::lock_guard lk(bgMutex_);
      bgCurrentSession_ = curSessId_;
    }
    setStatus("resumed session: " + name);
  }
}

void App::persistSession(bool force) {
  if (cfg_.sessionPath.empty() && cfg_.sessionDir.empty()) return;
  // Turn-end saves are throttled: rewriting the whole session file every turn
  // is O(n^2) in total bytes for long conversations. Explicit actions
  // (/save, /new, /clear, exit) always persist.
  if (!force) {
    auto now = std::chrono::steady_clock::now();
    if (now - lastPersist_ < std::chrono::seconds(30)) return;
    lastPersist_ = now;
  }
  std::vector<Message> snapshot;
  {
    std::lock_guard lk(msgsMutex_);
    snapshot = messages_;
  }
  std::string title = curSessTitle_;
  if (title.empty()) {
    // Derive a default title from the first user message.
    for (auto const& m : snapshot) {
      if (m.role != "user") continue;
      std::string line = toPlainText(m.content);
      for (auto& ch : line)
        if (ch == '\n' || ch == '\r') ch = ' ';
      title = excerpt(line, 42);
      break;
    }
  }
  if (!cfg_.sessionPath.empty()) {
    if (!saveSession(cfg_.sessionPath, snapshot, cfg_.model, title)) {
      appendError("failed to save session to " + cfg_.sessionPath);
    }
    return;
  }
  // Multi-session dir: place the conversation in its own file.
  if (curSessId_.empty()) {
    curSessId_ = agent::makeSessionId();
    std::lock_guard lk(bgMutex_);
    bgCurrentSession_ = curSessId_;
  }
  std::string path = cfg_.sessionDir + "/" + curSessId_ + ".json";
  if (!saveSession(path, snapshot, cfg_.model, title)) {
    appendError("failed to save session to " + path);
  }
  curSessTitle_ = title;
}

std::string App::askUser(std::string const& question) {
  auto req = std::make_shared<AskRequest>();
  {
    std::lock_guard lk(askMutex_);
    req->id = askNextId_++;
    req->question = question;
    askPending_.push_back(req);
  }
  if (cfg_.serveMode) {
    // Headless: the question goes out as an event (with its id, so the client
    // can answer a specific request) and the frontend answers with
    // {"type":"answer","id":N,"text":...}; never hang on a frontend that went
    // away.
    mini::Value q = serveEvent("ask");
    q.set("id", mini::Value::makeInt(req->id));
    q.set("question", mini::Value::makeString(question));
    serveEmit(q);
  }
  std::unique_lock lk(askMutex_);
  auto done = [&req] { return req->answered; };
  if (cfg_.serveMode) {
    req->cv.wait_for(lk, std::chrono::minutes(5), done);
  } else {
    // Poll instead of waiting forever: a cancelled parent turn or app shutdown
    // must be able to abandon the approval instead of parking the worker.
    while (!req->answered) {
      if (cancelFlag_ && cancelFlag_->load(std::memory_order_relaxed)) break;
      if (!running_) break;
      req->cv.wait_for(lk, std::chrono::milliseconds(100));
    }
  }
  std::string ans = req->answered ? req->answer : std::string();
  askPending_.erase(std::remove(askPending_.begin(), askPending_.end(), req),
                    askPending_.end());
  return ans;
}

void App::answerAsk(std::string const& answer, int id) {
  std::shared_ptr<AskRequest> req;
  {
    std::lock_guard lk(askMutex_);
    if (askPending_.empty()) return;
    if (id <= 0) {
      req = askPending_.front();
      askPending_.erase(askPending_.begin());
    } else {
      auto it = std::find_if(askPending_.begin(), askPending_.end(),
                             [id](std::shared_ptr<AskRequest> const& r) {
                               return r->id == id;
                             });
      if (it == askPending_.end()) return;
      req = *it;
      askPending_.erase(it);
    }
    req->answer = answer;
    req->answered = true;
  }
  req->cv.notify_all();
}

std::string App::currentAsk() const {
  std::lock_guard lk(askMutex_);
  return askPending_.empty() ? std::string() : askPending_.front()->question;
}

int App::currentAskId() const {
  std::lock_guard lk(askMutex_);
  return askPending_.empty() ? 0 : askPending_.front()->id;
}

bool App::asking() const {
  std::lock_guard lk(askMutex_);
  return !askPending_.empty();
}


void App::applyActiveWorkspace() {
  if (cfg_.workspaces.empty()) return;
  if (cfg_.activeWorkspace < 0 || cfg_.activeWorkspace >= (int)cfg_.workspaces.size())
    cfg_.activeWorkspace = 0;
  std::error_code ec;
  std::filesystem::current_path(cfg_.workspaces[(size_t)cfg_.activeWorkspace], ec);
  if (ec) setStatus("workspace chdir failed: " + ec.message());
}

std::string App::workspaceNote() const {
  if (cfg_.workspaces.empty()) return "";
  int idx = cfg_.activeWorkspace;
  if (idx < 0 || idx >= (int)cfg_.workspaces.size()) idx = 0;
  std::string s = "\n\n# Workspace\n";
  s += "Default working root (relative paths resolve here): " +
       cfg_.workspaces[(size_t)idx] + "\nRegistered roots:";
  for (auto const& w : cfg_.workspaces) s += "\n - " + w;
  if (cfg_.workspaceGuard)
    s += "\nAny file/shell operation touching paths outside these roots triggers an "
         "interactive approval prompt to the user and may be denied. Stay inside the "
         "active root unless the task clearly requires otherwise; never guess an "
         "out-of-workspace path without needing the approval.";
  else
    s += "\n(Workspace guard is currently OFF: outside paths are not prompted.)";
  return s;
}

bool App::requestOutsideAccess(std::string const& tool, std::string const& absPath) {
  std::string active = "(未设)";
  if (!cfg_.workspaces.empty()) {
    int i = cfg_.activeWorkspace;
    if (i < 0 || i >= (int)cfg_.workspaces.size()) i = 0;
    active = cfg_.workspaces[(size_t)i];
  }
  std::string q = "⚠ 工作区外操作申请\n  工具: " + tool + "\n  目标: " + absPath +
                  "\n  当前工作区: " + active +
                  "\n  回复 y=仅本次允许 · a=本会话允许该目录 · 其它/Esc=拒绝";
  std::string ans = trimStr(askUser(q));
  if (ans.empty()) return false;
  char c0 = (char)std::tolower((unsigned char)ans[0]);
  std::lock_guard lk(wsMu_);
  if (c0 == 'y') {
    wsApproved_.push_back(agent::normalizeWorkspacePath(absPath));
    return true;
  }
  if (c0 == 'a') {
    std::string parent = agent::normalizeWorkspacePath(
        std::filesystem::path(absPath).parent_path().string());
    wsApproved_.push_back(parent.empty() ? absPath : parent);
    return true;
  }
  return false;
}

ToolRegistry::GuardResult App::workspaceGuard(std::string const& tool,
                                              std::string const& argsJson) {
  ToolRegistry::GuardResult allow;
  if (!cfg_.workspaceGuard || cfg_.workspaces.empty()) return allow;
  // run_code sub-steps dispatch through run() and are guarded individually.
  if (tool == "run_code") return allow;
  std::vector<std::string> targets = agent::toolPathTargets(tool, argsJson);
  if (targets.empty()) return allow;
  std::vector<std::string> roots;
  for (auto const& w : cfg_.workspaces) roots.push_back(agent::normalizeWorkspacePath(w));
  for (auto const& raw : targets) {
    std::string n = agent::normalizeWorkspacePath(raw);
    bool ok = false;
    for (auto const& rr : roots)
      if (agent::pathWithinNormalizedRoot(rr, n)) { ok = true; break; }
    if (!ok) {
      std::lock_guard lk(wsMu_);
      for (auto const& ap : wsApproved_)
        if (agent::pathWithinNormalizedRoot(ap, n)) { ok = true; break; }
    }
    if (ok) continue;
    if (!requestOutsideAccess(tool, n)) {
      ToolRegistry::GuardResult deny;
      deny.verdict = ToolRegistry::GuardVerdict::Deny;
      std::string active;
      if (!cfg_.workspaces.empty()) {
        int i = cfg_.activeWorkspace;
        if (i < 0 || i >= (int)cfg_.workspaces.size()) i = 0;
        active = cfg_.workspaces[(size_t)i];
      }
      deny.message =
          "用户拒绝了工作区外访问: " + n + "（当前工作区: " + active +
          "）。请改用工作区内路径；确有需要请先征询用户或用 /ws add 登记该目录。";
      return deny;
    }
  }
  return allow;
}

void App::runWsCommand(std::string const& sub) {
  auto save = [&]() {
    if (!cfg_.settingsPath.empty()) saveSettingsFile(cfg_.settingsPath, cfg_);
  };
  if (sub.empty() || sub == "list") {
    if (convo_.streaming()) convo_.endStream();
    std::string head = "◍ workspace (" + std::to_string(cfg_.workspaces.size()) +
                       ")  guard=" + (cfg_.workspaceGuard ? "on" : "off") + "\n";
    if (cfg_.workspaces.empty())
      convo_.append(head + "  (未登记工作区：当前不限制路径边界)\n", stDim());
    else {
      convo_.append(head, stDim());
      for (size_t i = 0; i < cfg_.workspaces.size(); i++)
        convo_.append("  " + std::to_string(i + 1) + ".  " + cfg_.workspaces[i] +
                          ((int)i == cfg_.activeWorkspace ? "   ← active" : "") + "\n",
                      stAssistant());
      convo_.append("  /ws use N|PATH · /ws add PATH · /ws rm N · /ws on|off\n", stDim());
    }
    setStatus("/ws 管理工作区；文件与命令默认在 active 工作区内执行");
    return;
  }
  if (sub == "on" || sub == "off") {
    cfg_.workspaceGuard = (sub == "on");
    save();
    setStatus(cfg_.workspaceGuard ? "工作区审批: ON（越界操作需批准）"
                                  : "工作区审批: OFF（不再询问）");
    return;
  }
  if (sub.rfind("add ", 0) == 0) {
    std::string p = trimStr(sub.substr(4));
    if (p.empty()) { setStatus("用法: /ws add PATH"); return; }
    std::error_code ec;
    std::string abs = std::filesystem::absolute(p, ec).string();
    if (ec) { setStatus("无法解析路径: " + p); return; }
    std::string n = agent::normalizeWorkspacePath(abs);
    for (auto const& w : cfg_.workspaces)
      if (agent::normalizeWorkspacePath(w) == n) { setStatus("已是工作区: " + abs); return; }
    cfg_.workspaces.push_back(abs);
    bool first = cfg_.workspaces.size() == 1;
    save();
    if (first) applyActiveWorkspace();
    setStatus("已添加工作区: " + abs + " (共 " + std::to_string(cfg_.workspaces.size()) +
              (first ? ", 已切换)" : ")"));
    return;
  }
  if (sub.rfind("rm ", 0) == 0) {
    std::string arg = trimStr(sub.substr(3));
    int idx = -1;
    bool numeric = !arg.empty();
    for (char ch : arg) if (ch < '0' || ch > '9') numeric = false;
    if (numeric) {
      int i = std::atoi(arg.c_str());
      if (i >= 1 && i <= (int)cfg_.workspaces.size()) idx = i - 1;
    } else {
      std::string n = agent::normalizeWorkspacePath(arg);
      for (size_t i = 0; i < cfg_.workspaces.size(); i++)
        if (agent::normalizeWorkspacePath(cfg_.workspaces[i]) == n) { idx = (int)i; break; }
    }
    if (idx < 0) { setStatus("未找到工作区: " + arg + "（/ws 查看列表）"); return; }
    std::string gone = cfg_.workspaces[(size_t)idx];
    cfg_.workspaces.erase(cfg_.workspaces.begin() + idx);
    if (cfg_.activeWorkspace >= (int)cfg_.workspaces.size()) cfg_.activeWorkspace = 0;
    save();
    if (!cfg_.workspaces.empty()) applyActiveWorkspace();
    setStatus("已移除工作区: " + gone + " (剩 " + std::to_string(cfg_.workspaces.size()) + ")");
    return;
  }
  if (sub.rfind("use ", 0) == 0) {
    std::string arg = trimStr(sub.substr(4));
    int idx = -1;
    bool numeric = !arg.empty();
    for (char ch : arg) if (ch < '0' || ch > '9') numeric = false;
    if (numeric) {
      int i = std::atoi(arg.c_str());
      if (i >= 1 && i <= (int)cfg_.workspaces.size()) idx = i - 1;
    } else {
      std::string n = agent::normalizeWorkspacePath(arg);
      for (size_t i = 0; i < cfg_.workspaces.size(); i++)
        if (agent::normalizeWorkspacePath(cfg_.workspaces[i]) == n) { idx = (int)i; break; }
      if (idx < 0) {
        // not registered: adopt it (like add + use) if it exists as a directory
        std::error_code ec;
        auto abs = std::filesystem::absolute(arg, ec);
        if (!ec && std::filesystem::is_directory(abs, ec)) {
          cfg_.workspaces.push_back(abs.string());
          idx = (int)cfg_.workspaces.size() - 1;
        }
      }
    }
    if (idx < 0) { setStatus("未找到工作区: " + arg + "（/ws 查看列表，或 /ws add PATH）"); return; }
    cfg_.activeWorkspace = idx;
    applyActiveWorkspace();
    save();
    setStatus("工作区 → " + cfg_.workspaces[(size_t)idx]);
    return;
  }
  setStatus("用法: /ws [list|use N|PATH|add PATH|rm N|on|off]");
}

// ---------------------------------------------------------------------------
// Plugins: sources from cfg_.plugins (dir | git:URL) plus the legacy --plugins
// dir. Unloading reverts overrides and removes added tools so a reload cannot
// leave patched builtins behind.
// ---------------------------------------------------------------------------

void App::openSessions() {
  if (cfg_.sessionDir.empty()) {
    setStatus("multi-session disabled (no session dir; set AGENT_SESSIONS or --sessions)");
    return;
  }
  refreshSessList();
  sessPreviewIdx_ = -1;
  sessPreviewScroll_ = 0;
  input_.clear();
  sessOpen_ = true;
  forceFull_ = true;
  sessRenaming_ = false;
  setStatus("sessions: " + cfg_.sessionDir);
}

void App::closeSessions() {
  sessOpen_ = false;
  sessRenaming_ = false;
  // render() positions the prompt card from promptLayout() every frame, so no
  // box restore is needed here (the old fixed row would be wrong anyway).
}

void App::refreshSessList() {
  sessVisible_.clear();
  agent::listSessions(cfg_.sessionDir, sessVisible_);
  int prevSel = sessList_.selected();
  int width = std::max(10, cols_ - 2);
  std::vector<std::string> items;
  std::vector<tui::Style> styles;
  items.reserve(sessVisible_.size());
  styles.reserve(sessVisible_.size());
  for (size_t i = 0; i < sessVisible_.size(); i++) {
    agent::SessionInfo& s = sessVisible_[i];
    bool cur = s.id == curSessId_;
    s.current = cur;
    std::string line = cur ? "\xE2\x96\xB8 " : "   ";  // ▶ marker
    if (s.title.empty()) {
      line += "untitled";
    } else {
      line += s.title;
    }
    line += "  \xE2\x9A\xAB " + std::to_string(s.msgCount) + " msgs";
    std::time_t t = (std::time_t)s.savedAt;
    std::tm tmv{};
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    char tb[24];
    std::snprintf(tb, sizeof tb, "%02d-%02d %02d:%02d", tmv.tm_mon + 1, tmv.tm_mday,
                  tmv.tm_hour, tmv.tm_min);
    line += "  " + std::string(tb);
    if (!s.model.empty()) line += "  " + s.model;
    items.push_back(truncCols(line, width));
    styles.push_back(cur ? stBarAccent() : stDim());
  }
  if (items.empty()) {
    items.push_back(truncCols("(no sessions yet - press n to start one)", width));
    styles.push_back(stDim());
  }
  int sel = prevSel;
  if (sel < 0 || sel >= (int)items.size()) sel = 0;
  sessList_.setItems(std::move(items));
  sessList_.setItemStyles(std::move(styles));
  sessList_.setSelected(sel);
  sessPreviewIdx_ = -1;  // force preview rebuild on next render
}

void App::updateSessPreview() {
  int sel = sessList_.selected();
  if (sessVisible_.empty() || sel < 0 || sel >= (int)sessVisible_.size()) {
    sessPreview_.clear();
    sessPreviewIdx_ = -1;
    return;
  }
  if (sel == sessPreviewIdx_) return;  // unchanged
  agent::SessionInfo const& s = sessVisible_[sel];
  std::vector<Message> msgs;
  std::string model;
  sessPreview_.clear();
  int w = std::max(10, cols_ - 2);
  sessPreview_.setWidth(w);
  std::string head = s.title.empty() ? "(untitled)" : s.title;
  sessPreview_.append("  " + head, stHeader());
  sessPreview_.append("  id: " + s.id + "   " + std::to_string(s.msgCount) + " messages", stHeaderDim());
  sessPreview_.append("", stDim());
  if (s.id == curSessId_) {
    sessPreview_.append("  \xE2\x96\xB8 current session  (shown live in the chat)", stBarBusy());
    sessPreview_.append("", stDim());
  }
  if (agent::loadSession(s.path, msgs, model) <= 0) {
    sessPreview_.append("  (unreadable session file)", stError());
    sessPreviewIdx_ = sel;
    return;
  }
  if (!model.empty()) {
    sessPreview_.append("  model: " + model, stHeaderDim());
    sessPreview_.append("", stDim());
  }
  std::string promptText = "  \xE2\x9D\xAF ";
  std::string replyPrefix = "  \xE2\x97\x8E ";
  std::string toolPrefix = "    \xE2\x86\xB3 ";
  for (auto const& m : msgs) {
    if (m.role == "user") {
      sessPreview_.append(promptText + compressNewlines(toPlainText(m.content)), stUser());
    } else if (m.role == "assistant") {
      sessPreview_.append(replyPrefix + compressNewlines(toPlainText(m.content)), stAssistant());
    } else if (m.role == "tool") {
      std::string name = m.toolCallId;
      sessPreview_.append(toolPrefix + "tool " + (name.empty() ? "?" : name), stTool());
    }
    sessPreview_.append("", stDim());
  }
  sessPreviewIdx_ = sel;
  sessPreviewScroll_ = 0;
}

std::string App::compressNewlines(std::string s) const {
  size_t pos = 0;
  while ((pos = s.find('\n')) != std::string::npos) {
    size_t i = pos;
    while (i < s.size() && s[i] == '\n') i++;
    s.replace(pos, i - pos, " ");
  }
  return s;
}

void App::switchSession(int idx) {
  if (busy_) return;  // never swap the conversation mid-turn
  if (idx < 0 || idx >= (int)sessVisible_.size()) return;
  agent::SessionInfo const& s = sessVisible_[idx];
  std::vector<Message> msgs;
  std::string model;
  if (agent::loadSession(s.path, msgs, model) <= 0) {
    setStatus("session load failed: " + s.path);
    return;
  }
  // Save the current conversation before switching away.
  persistSession(true);
  {
    std::lock_guard lk(msgsMutex_);
    messages_ = std::move(msgs);
  }
  fillConvoFromMessages();
  curSessId_ = s.id;
  curSessTitle_ = s.title;
  // Pending background-task notices follow their session: stash the ones for
  // the session we are leaving, restore the target session's.
  {
    std::lock_guard lk(bgMutex_);
    if (!bgCurrentSession_.empty() && !bgNotes_.empty())
      bgNotesBySession_[bgCurrentSession_].insert(
          bgNotesBySession_[bgCurrentSession_].end(), bgNotes_.begin(),
          bgNotes_.end());
    bgNotes_.clear();
    auto it = bgNotesBySession_.find(s.id);
    if (it != bgNotesBySession_.end()) {
      bgNotes_ = std::move(it->second);
      bgNotesBySession_.erase(it);
    }
    bgCurrentSession_ = s.id;
  }
  setStatus("switched to session: " + (s.title.empty() ? s.id : s.title));
  closeSessions();
}

void App::cycleSession(int delta) {
  if (busy_) {
    setStatus("请求进行中,等它结束再切会话");
    return;
  }
  if (cfg_.sessionDir.empty()) {
    setStatus("未启用多会话(启动时加 --sessions DIR)");
    return;
  }
  persistSession(true);  // the live conversation must be resumable once we leave
  std::vector<agent::SessionInfo> list;
  agent::listSessions(cfg_.sessionDir, list);
  if (list.size() < 2) {
    setStatus("会话目录里只有当前这一个会话");
    return;
  }
  int cur = 0;
  for (size_t i = 0; i < list.size(); i++) {
    if (list[i].id == curSessId_) {
      cur = (int)i;
      break;
    }
  }
  int nxt = (cur + delta + (int)list.size()) % (int)list.size();
  sessVisible_ = list;  // switchSession indexes this
  switchSession(nxt);
}

void App::newSessionNow() {
  // Persist any in-progress conversation to its own file first.
  persistSession(true);
  {
    std::lock_guard lk(msgsMutex_);
    messages_.clear();
  }
  convo_.clear();
  {
    std::lock_guard lk(bgMutex_);
    if (!bgCurrentSession_.empty() && !bgNotes_.empty())
      bgNotesBySession_[bgCurrentSession_] = bgNotes_;
    bgNotes_.clear();
    bgCurrentSession_.clear();
  }
  curSessId_.clear();
  curSessTitle_.clear();
  setStatus("new session started");
  if (sessOpen_) {
    refreshSessList();
  }
}

void App::renameSelectedSession(std::string const& newTitle) {
  if (sessVisible_.empty()) return;
  agent::SessionInfo const& s = sessVisible_[sessList_.selected()];
  std::vector<Message> msgs;
  std::string model;
  if (agent::loadSession(s.path, msgs, model) <= 0) {
    setStatus("rename failed: cannot read " + s.path);
    return;
  }
  if (!saveSession(s.path, msgs, model, newTitle)) {
    setStatus("rename failed: cannot write " + s.path);
    return;
  }
  if (s.id == curSessId_) curSessTitle_ = newTitle;
  setStatus("renamed session: " + newTitle);
  refreshSessList();
  sessRenaming_ = false;
}


void App::deleteSelectedSession() {
  if (sessVisible_.empty()) return;
  agent::SessionInfo const& s = sessVisible_[sessList_.selected()];
  std::error_code ec;
  std::filesystem::remove(s.path, ec);
  if (ec) {
    setStatus("delete failed: " + ec.message());
    return;
  }
  bool wasCurrent = s.id == curSessId_;
  refreshSessList();
  if (wasCurrent) {
    // The active conversation just disappeared: fall back to a fresh session.
    {
      std::lock_guard lk(msgsMutex_);
      messages_.clear();
    }
    convo_.clear();
    curSessId_.clear();
    curSessTitle_.clear();
    std::lock_guard lk(bgMutex_);
    bgNotes_.clear();
    bgNotesBySession_.erase(s.id);
    bgCurrentSession_.clear();
    setStatus("deleted active session; started a fresh session");
  } else {
    {
      std::lock_guard lk(bgMutex_);
      bgNotesBySession_.erase(s.id);
    }
    setStatus("deleted session: " + (s.title.empty() ? s.id : s.title));
  }
}


}  // namespace agent
