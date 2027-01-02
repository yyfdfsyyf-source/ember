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

void App::runCommand(std::string const& line) {
  std::string rest = line.substr(1);
  if (rest == "clear") {
    if (busy_) return;
    {
      std::lock_guard lk(msgsMutex_);
      messages_.clear();
    }
    {
      std::lock_guard lk(toolsUsedMutex_);
      toolsUsed_.clear();
    }
    convo_.clear();
    setStatus("conversation cleared");
    persistSession(true);  // explicit action: bypass the save throttle
    return;
  }
  if (rest == "new") {
    if (busy_) return;
    newSessionNow();
    return;
  }
  if (rest == "sessions" || rest == "ls") {
    if (busy_) {
      setStatus("request in flight; open sessions when it finishes");
      return;
    }
    openSessions();
    return;
  }
  if (rest == "save") {
    // Persist the conversation right now (--session FILE, or the current
    // multi-session file). Safe during a turn: it snapshots under the lock.
    persistSession(true);
    std::string target = cfg_.sessionPath;
    if (target.empty() && !cfg_.sessionDir.empty()) {
      if (curSessId_.empty()) curSessId_ = agent::makeSessionId();
      target = cfg_.sessionDir + "/" + curSessId_ + ".json";
    }
    setStatus(target.empty() ? "no session file configured (--session/--sessions)"
                             : "saved: " + target);
    return;
  }
  if (rest == "compact") {
    if (busy_) return;
    setStatus("compacting...");
    std::vector<Message> snapshot;
    {
      std::lock_guard lk(msgsMutex_);
      snapshot = messages_;
    }
    busy_ = true;
    worker_ = std::thread([this, snapshot]() mutable {
      int rc = 0;
      try {
        ChatOptions copts;
        copts.model = cfg_.model;
        copts.stream = false;
        copts.thinking = cfg_.thinking;
        copts.thinkingStyle = cfg_.thinkingStyle;
        compactConversation(client_, snapshot, copts, cfg_.budgetTokens,
                            [this](std::string const& note) {
                              StreamEvent ev;
                              ev.kind = StreamKind::ToolResult;
                              ev.toolName = "context";
                              ev.toolResult = note;
                              pushEvent(ev);
                            });
      } catch (std::exception const& e) {
        StreamEvent err;
        err.kind = StreamKind::Error;
        err.error = std::string("compact exception: ") + e.what();
        pushEvent(err);
        rc = 1;
      } catch (...) {
        StreamEvent err;
        err.kind = StreamKind::Error;
        err.error = "compact exception (unknown)";
        pushEvent(err);
        rc = 1;
      }
      StreamEvent done;
      done.kind = StreamKind::TurnComplete;
      done.turnRc = rc;
      done.turnMessages = std::move(snapshot);
      pushEvent(done);
    });
    return;
  }
  if (rest == "json") {
    if (busy_) {
      setStatus("request in flight; toggle JSON mode when it finishes");
      return;
    }
    cfg_.jsonMode = !cfg_.jsonMode;
    setStatus(cfg_.jsonMode ? "JSON mode ON" : "JSON mode OFF");
    return;
  }
  if (rest == "stats") {
    agent::SessionUsage u = agent::snapshotUsage();
    std::string line = agent::formatUsage(u);
    if (convo_.streaming()) convo_.endStream();
    convo_.append("\xE2\x96\x88 " + line + "\n", stBarAccent());
    setStatus("/stats");
    return;
  }

  if (rest == "net" || rest == "net doctor") {
    // Connectivity doctor: one short GET against the configured endpoint.
    // Synchronous but time-boxed (3s connect / 8s total) because it is an
    // explicit diagnostic; the report names the failing layer instead of
    // leaving the user with a bare "network error".
    if (busy_) {
      setStatus("request in flight; run /net when it finishes");
      return;
    }
    std::string base = client_.baseUrl();
    std::string url = base;
    if (!url.empty() && url.back() != '/') url += '/';
    url += "models";
    HttpRequest req;
    req.url = url;
    req.method = "GET";
    req.connectTimeoutSec = 3;
    req.idleTimeoutSec = 5;
    req.totalTimeoutSec = 8;
    if (!client_.apiKey().empty())
      req.headers.push_back({"Authorization", "Bearer " + client_.apiKey()});
    setStatus("net doctor: probing " + url);
    auto t0 = std::chrono::steady_clock::now();
    HttpResponse hr = httpPerform(req, nullptr);
    long long ms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - t0)
                       .count();
    auto envOr = [](char const* a, char const* b) -> std::string {
      char const* v = std::getenv(a);
      if (!v || !*v) v = std::getenv(b);
      return v ? v : "";
    };
    std::string proxy = envOr("https_proxy", "HTTPS_PROXY");
    if (proxy.empty()) proxy = envOr("http_proxy", "HTTP_PROXY");
    std::string noProxy = envOr("no_proxy", "NO_PROXY");
    if (convo_.streaming()) convo_.endStream();
    convo_.append("\xE2\x96\x88 net doctor\n", stBarAccent());
    convo_.append("  base_url  " + base + "\n", stAssistant());
    convo_.append("  endpoint  " + url + "\n", stAssistant());
    convo_.append("  api_key   " + std::string(client_.apiKey().empty() ? "missing" : "set") + "\n",
                  stAssistant());
    convo_.append("  proxy     " + (proxy.empty() ? std::string("(none)") : proxy) +
                      (noProxy.empty() ? "" : "   no_proxy=" + noProxy) + "\n",
                  stAssistant());
    convo_.append("  result    " + std::string(netErrorName(hr.error)) + "  status=" +
                      std::to_string(hr.status) + "  " + std::to_string(ms) + "ms  " +
                      std::to_string(hr.bytes) + "B\n",
                  hr.error == NetError::None && hr.status < 400 ? stAssistant() : stError());
    if (!hr.errorDetail.empty())
      convo_.append("  detail    " + hr.errorDetail + "\n", stDim());
    setStatus("/net doctor");
    return;
  }
  if (rest == "usage" || rest == "cost") {
    usageOpen_ = true;
    forceFull_ = true;
    return;
  }
  if (rest == "metrics") {
    metricsOpen_ = true;
    forceFull_ = true;
    return;
  }
  if (rest == "tasks" || rest == "background") {
    openTasks();
    return;
  }
  if (rest == "plugin" || rest.rfind("plugin ", 0) == 0) {
    if (busy_) {
      setStatus("request in flight; manage plugins when it finishes");
      return;
    }
    runPluginCommand(rest == "plugin" ? "" : trimStr(rest.substr(7)));
    return;
  }
  if (rest == "ws" || rest.rfind("ws ", 0) == 0 || rest == "workspace" ||
      rest.rfind("workspace ", 0) == 0) {
    std::string sub;
    if (rest.rfind("ws ", 0) == 0) sub = trimStr(rest.substr(3));
    else if (rest.rfind("workspace ", 0) == 0) sub = trimStr(rest.substr(10));
    runWsCommand(sub);
    return;
  }
  if (rest == "model" || rest == "models") {
    std::vector<std::string> choices = modelChoices();
    if (!choices.empty()) {
      if (convo_.streaming()) convo_.endStream();
      convo_.append("◍ models (" + std::to_string(choices.size()) + ")\n", stDim());
      int num = 0;
      std::vector<std::string> listed;
      for (auto const& g : cfg_.groups) {
        bool known = g.provider.empty() || g.provider == "default";
        for (auto const& p : cfg_.providers)
          if (p.name == g.provider) known = true;
        convo_.append("  ▸ " + g.name + "  [" +
                          (g.provider.empty() ? std::string("default") : g.provider) +
                          (known ? "" : " 未知服务商!") + "]\n",
                      stBarAccent());
        for (auto const& m : g.models) {
          if (std::find(listed.begin(), listed.end(), m) != listed.end()) continue;
          listed.push_back(m);
          num++;
          std::string row = "    " + std::to_string(num) + ".  " + m;
          if (m == cfg_.model) row += "   ← current";
          convo_.append(row + "\n", stAssistant());
        }
      }
      bool defHeader = false;
      for (auto const& m : cfg_.models) {
        if (std::find(listed.begin(), listed.end(), m) != listed.end()) continue;
        if (!defHeader) {
          convo_.append("  ▸ default  [顶层默认连接]\n", stBarAccent());
          defHeader = true;
        }
        num++;
        std::string row = "    " + std::to_string(num) + ".  " + m;
        if (m == cfg_.model) row += "   ← current";
        convo_.append(row + "\n", stAssistant());
      }
      convo_.append("  切换: /model <编号|名称>（服务商随分组自动切换） · 增删: /model add NAME · /model rm NAME · 服务端列表: /model fetch\n",
                    stDim());
      setStatus("/model NAME 切换 · 前缀 + Tab 补全");
      return;
    }
    fetchModelList();
    return;
  }
  if (rest == "model fetch" || rest == "models fetch") {
    fetchModelList();
    return;
  }
  if (rest.rfind("model add ", 0) == 0) {
    std::string name = trimStr(rest.substr(10));
    if (name.empty()) { setStatus("用法: /model add NAME"); return; }
    for (auto const& m : cfg_.models)
      if (m == name) { setStatus("已在列表中: " + name); return; }
    cfg_.models.push_back(name);
    if (!cfg_.settingsPath.empty()) saveSettingsFile(cfg_.settingsPath, cfg_);
    setStatus("已添加: " + name + " (默认服务商 · 共 " +
              std::to_string(modelChoices().size()) + " 个模型)");
    return;
  }
  if (rest.rfind("model rm ", 0) == 0 || rest.rfind("model remove ", 0) == 0) {
    std::string name = rest.rfind("model rm ", 0) == 0 ? trimStr(rest.substr(9))
                                                      : trimStr(rest.substr(13));
    auto it = std::find(cfg_.models.begin(), cfg_.models.end(), name);
    if (it == cfg_.models.end()) { setStatus("不在列表中: " + name); return; }
    cfg_.models.erase(it);
    if (!cfg_.settingsPath.empty()) saveSettingsFile(cfg_.settingsPath, cfg_);
    setStatus("已移除: " + name + " (剩 " + std::to_string(cfg_.models.size()) + " 个)");
    return;
  }
  if (rest.rfind("model ", 0) == 0) {
    std::string name = trimStr(rest.substr(6));
    if (!name.empty()) {
      bool numeric = true;
      for (char ch : name)
        if (ch < '0' || ch > '9') { numeric = false; break; }
      if (numeric) {
        std::vector<std::string> choices = modelChoices();
        std::vector<std::string> const& lst = !choices.empty() ? choices : modelList_;
        if (!lst.empty()) {
          size_t idx = (size_t)std::atoi(name.c_str());
          if (idx >= 1 && idx <= lst.size()) name = lst[idx - 1];
          else {
            setStatus("无编号 #" + name + " (列表共 " + std::to_string(lst.size()) + " 个)");
            return;
          }
        }
      }
    }
    if (name.empty()) { setStatus("用法: /model NAME 或 /model <编号>"); return; }
    cfg_.model = name;
    std::string prov;
    int prc = applyProviderForModel(name, &prov);
    if (!cfg_.settingsPath.empty()) saveSettingsFile(cfg_.settingsPath, cfg_);
    std::string msg = "model: " + cfg_.model;
    if (prc == 1) msg += "  · 服务商: " + prov;
    else if (prc == 2) msg += "  · 警告: 分组服务商 '" + prov + "' 未定义";
    setStatus(msg +
              (cfg_.settingsPath.empty() ? "  (this session only)" : "  (saved)"));
    return;
  }
  if (rest.rfind("theme ", 0) == 0) {
    std::string name = rest.substr(6);
    if (name != "ember" && name != "ember-light" && name != "dark" &&
        name != "light" && name != "opencode" && name != "opencode-light" &&
        name != "terminal" && name != "nord" && name != "gruvbox" &&
        name != "dracula" && name != "solarized") {
      setStatus("theme: ember | ember-light | terminal | nord | gruvbox | dracula | solarized");
      return;
    }
    cfg_.theme = name;
    applyTheme(name, cfg_.themeOverride);
    if (!cfg_.settingsPath.empty()) saveSettingsFile(cfg_.settingsPath, cfg_);
    setStatus("theme: " + name +
              (cfg_.settingsPath.empty() ? "  (this session only)" : "  (saved)"));
    return;
  }
  if (rest == "mode") {
    setStatus(modeStatusLine() +
              "   (/mode auto|coder|office|design|plan|standard|minimal|ptc|creator)");
    return;
  }
  if (rest.rfind("mode ", 0) == 0) {
    std::string name = rest.substr(5);
    if (!isValidModeName(name)) {
      setStatus("mode: auto|coder|office|design|plan|standard|minimal|ptc|creator"
                "  (\xe5\x8f\xaf\xe7\x94\xa8\xe4\xb8\xad\xe6\x96\x87: \xe8\x87\xAA\xe5\x8A\xA8/\xe7\xBC\x96\xe7\xA0\x81/\xe5\x8A\x9E\xe5\x85\xAC/\xe8\xAE\xBE\xe8\xAE\xA1/\xe8\xA7\x84\xe5\x88\x92)");
      return;
    }
    cfg_.mode = modeToString(modeFromString(name));  // normalize alias
    resolveModeForTurn(std::string());               // reflect immediately
    if (!cfg_.settingsPath.empty()) saveSettingsFile(cfg_.settingsPath, cfg_);
    setStatus("mode: " + cfg_.mode +
              (cfg_.settingsPath.empty() ? "  (this session only)" : "  (saved)"));
    return;
  }
  if (rest == "direction") {
    setStatus("direction: " + cfg_.direction + "  (" + directionToString(activeDirection_) +
              " 本轮)   (/direction auto|explore|plan|build|review|deliver)");
    return;
  }
  if (rest.rfind("direction ", 0) == 0) {
    std::string name = rest.substr(10);
    if (!isValidDirectionName(name)) {
      setStatus("direction: auto|explore|plan|build|review|deliver"
                "  (\xe8\x87\xAA\xe5\x8A\xA8/\xe6\x8E\xA2\xE7\xB4\xA2/\xe8\xA7\x84\xE5\x88\x92/\xe6\x9E\x84\xE5\xBB\xBA/\xe5\xAE\xA1\xE6\x9F\xA5/\xe4\xBA\xA4\xE4\xBB\x98)");
      return;
    }
    cfg_.direction = directionToString(directionFromString(name));
    activeDirection_ = cfg_.direction == "auto" ? lastAuto_.direction
                                                : directionFromString(cfg_.direction);
    if (!cfg_.settingsPath.empty()) saveSettingsFile(cfg_.settingsPath, cfg_);
    setStatus("direction: " + cfg_.direction +
              (cfg_.settingsPath.empty() ? "  (this session only)" : "  (saved)"));
    return;
  }
  // Thinking strength: one global level, spelled per provider by thinking_style.
  if (rest == "think") {
    ChatOptions probe;
    probe.model = cfg_.model;
    applyThinking(probe);
    setStatus("thinking: " + thinkingLevelFromString(cfg_.thinking) +
              "  写法 " + thinkingStyleFromString(probe.thinkingStyle) +
              "   (/think auto | none | minimal | low | medium | high | max)");
    return;
  }
  if (rest.rfind("think ", 0) == 0) {
    std::string name = trimStr(rest.substr(6));
    std::string lvl = thinkingLevelFromString(name);
    if (lvl != name) {
      setStatus("thinking: auto | none | minimal | low | medium | high | max");
      return;
    }
    cfg_.thinking = lvl;
    if (!cfg_.settingsPath.empty()) saveSettingsFile(cfg_.settingsPath, cfg_);
    std::string msg = "thinking: " + lvl +
                      (cfg_.settingsPath.empty() ? "  (this session only)" : "  (saved)");
    ChatOptions probe;
    probe.model = cfg_.model;
    applyThinking(probe);
    std::string style = thinkingStyleFromString(probe.thinkingStyle);
    if (lvl != "auto" && style == "none")
      msg += "  注意: 当前服务商写法 none，不发参数，档位无效";
    else if (lvl != "auto" && thinkingStyleIsBinary(style))
      msg += "  注意: " + style + " 只分开关，low/high/max 都是 enabled";
    setStatus(msg);
    return;
  }
  if (rest == "mcp") {
    if (mcp_.empty()) {
      setStatus("mcp: no servers configured (add \"mcp_servers\" to settings.json)");
      return;
    }
    std::string out = "MCP servers:";
    for (auto const& m : mcp_) {
      out += "\n  " + m->name() +
             (m->running() ? " [connected, " : " [down, ") +
             std::to_string(m->toolCount()) + " tools]";
    }
    if (convo_.streaming()) convo_.endStream();
    convo_.append(out + "\n", stAssistant());
    return;
  }
  if (rest == "copy" || rest == "copy all") {
    // Copy the last assistant answer to the system clipboard (OSC52 / Win32).
    std::vector<Message> snapshot;
    {
      std::lock_guard lk(msgsMutex_);
      snapshot = messages_;
    }
    std::string out;
    for (auto it = snapshot.rbegin(); it != snapshot.rend(); ++it) {
      if (it->role == "assistant" && !it->content.empty()) {
        out = it->content;
        break;
      }
    }
    if (rest == "copy all") {
      // Whole conversation as a readable transcript.
      out.clear();
      for (auto const& m : snapshot) {
        if (m.role == "user") out += "user: " + toPlainText(m.content) + "\n";
        else if (m.role == "assistant") out += "assistant: " + toPlainText(m.content) + "\n";
        else if (m.role == "tool") out += "tool: " + toPlainText(m.content) + "\n";
      }
    }
    if (out.empty()) {
      setStatus("nothing to copy yet");
      return;
    }
    setStatus(tui::platform::copyClipboard(out)
                  ? "copied " + std::to_string(out.size()) + " chars to clipboard"
                  : "clipboard unavailable (needs a modern terminal)");
    return;
  }
  if (rest == "provider" || rest == "api") {
    if (busy_) {
      setStatus("request in flight; open provider setup when it finishes");
      return;
    }
    openProvider();
    return;
  }
  if (rest == "settings") {
    if (busy_) {
      setStatus("request in flight; open settings when it finishes");
      return;
    }
    openSettings();
    return;
  }
  if (rest == "trajectory" || rest == "trace") {
    openTrajectory();
    return;
  }
  if (rest == "help") {
    if (convo_.streaming()) convo_.endStream();
    printHelp(false);
    return;
  }
  setStatus("unknown command: " + line + "  (/help for list)");
}


void App::printWelcome() {
  // The home screen is painted by render(): an opencode wordmark above the
  // centered prompt. Nothing to seed into the transcript, otherwise the very
  // first frame would look like a resumed session and scroll the logo away.
}

void App::printHelp(bool firstRun) {
  auto head = [this](std::string const& t) {
    convo_.append("  " + t + "\n", stBarAccent());
  };
  auto line = [this](std::string const& t) {
    convo_.append("  " + t + "\n", stAssistant());
  };
  auto cmd = [this](std::string const& t) {
    convo_.append("  " + t + "\n", stPrompt());
  };
  auto rule = [this] {
    std::string bar = "\xE2\x94\x80";
    for (int i = 1; i < 30; i++) bar += "\xE2\x94\x80";
    convo_.append("  " + bar + "\n", stRule(), true);
  };

  if (firstRun) {
    head(std::string("\xE2\x96\x88 Ember v") + kVersion + " \xE2\x80\x94 欢迎 / 使用指引");
    line("首次启动:直接输入文字并按 Enter 即可与模型对话。下面是常用功能;");
    line("需要长任务时用 background_start 放到后台,模型完成时会收到通知。");
  } else {
    head(std::string("\xE2\x96\x88 Ember v") + kVersion + " \xE2\x80\x94 命令与提示");
  }
  rule();
  head("输入");
  line("  输入内容 + Enter 发送    Esc 清空输入");
  head("命令");
  cmd("  /help        本指引");
  cmd("  /clear       清空对话    /compact 压缩上下文    /new 新会话");
  cmd("  /json        切换 JSON 模式    /model NAME 切换模型");
  cmd("  /model       分组模型列表(settings.json 配 providers/groups)  /model add|rm NAME");
  cmd("  /theme NAME  主题 ember|ember-light|terminal|nord|gruvbox|dracula|solarized");
  cmd("  /mode NAME   模式 auto|coder|office|design|plan|standard|minimal|ptc|creator （中文: 自动/编码/办公/设计/规划）");
  cmd("  /direction   方向 auto|explore|plan|build|review|deliver（自动搭配场景，与 /mode 正交）");
  cmd("  /think NAME  思考强度 auto|none|minimal|low|medium|high|max(auto=不发参数)");
  cmd("  /think NAME  模型思考强度 auto|none|minimal|low|medium|high|max (auto=不发参数)");
  cmd("                  standard=全部工具 ptc=run_code批量 minimal=shell+edit creator=运行时检查");
  cmd("  /mcp         MCP 服务器连接状态(工具以 <服务器名>_ 前缀注册)");
  cmd("  /ws          工作区列表  /ws add PATH|use N|rm N|on|off（越界操作需批准）");
  cmd("  /provider    弹窗填写服务商(base_url/key/model)，同首次启动界面");
  cmd("  /settings    设置(价格/预算/工具开关)");
  cmd("  /usage       用量与成本环(快捷键 Ctrl+U)    /stats 一行统计");
  cmd("  /net         网络体检(端点连通性/延迟/错误层)");
  cmd("  /tasks       后台任务(快捷键 Ctrl+B): 输出/终止");
  cmd("  /trajectory  事件轨迹(快捷键 Ctrl+T)");
  cmd("  /sessions    会话列表(快捷键 Ctrl+O)      — 需会话目录");
  cmd("  /save        立即保存会话(--session 文件 / 当前会话)");
  cmd("  /copy        复制最近一次回答到剪贴板    /copy all 复制整场对话");
  head("CLI 对应参数");
  line("  /sessions     ↔  --sessions DIR / AGENT_SESSIONS   (多会话目录)");
  line("  /save         ↔  --session FILE / AGENT_SESSION    (单文件会话)");
  line("  /model NAME   ↔  --model        /json ↔ --json");
  line("  /trajectory   ↔  --trace(别名 /trace 即 CLI 名)");
  line("  /settings     ↔  --config PATH(设置文件;其余 --budget --rules 等见 --help)");
  head("快捷键");
  line("  Ctrl+T 轨迹 \xC2\xB7 Ctrl+U 用量 \xC2\xB7 Ctrl+O 会话 \xC2\xB7 Ctrl+B 后台任务 \xC2\xB7 Ctrl+P 命令面板");
  line("  / + 前缀自动联想命令,↑↓ 选择 Tab / Enter 补全或执行");
  line("  /model /theme /mode /think 参数同样支持 Tab / ↑↓ 前缀补全");
  line("  PgUp/PgDn 或滚轮滚动 \xC2\xB7 Ctrl+C 退出(请求中再按一次)");
  head("模型可用工具");
  line("  shell_exec \xC2\xB7 file_read/write/edit \xC2\xB7 grep \xC2\xB7 glob \xC2\xB7 web_fetch \xC2\xB7 search");
  line("  browser_* \xC2\xB7 rag \xC2\xB7 subagent(_parallel) \xC2\xB7 ask_user \xC2\xB7 git_* \xC2\xB7 background_*");
  line("  verify(构建+测试闭环) \xC2\xB7 remember/recall(跨会话记忆) \xC2\xB7 todo");
  head("提示");
  line("  \xC2\xB7 长命令:background_start 后台运行,完成后模型自动收到通知,可用");
  line("    background_status / background_kill 轮询或中止。");
  line("  \xC2\xB7 /usage 里的成本按 tokens \xC3\x97 /settings 中 $/M 价格估算。");
  line("  \xC2\xB7 --session 持久化会话;/save 手动保存;--trace 记录事件日志。");
  rule();
}

// -------------------------------------------------------------------------
// Command palette (Ctrl+P) and "/" suggest popup over the input line.
// -------------------------------------------------------------------------

std::vector<int> App::commandMatches(std::string const& filter, bool prefix) const {
  std::string f = lowerAscii(filter);
  int n = (int)kCommandCount;
  std::vector<int> exact, out;
  for (int i = 0; i < n; i++) {
    std::string nm = lowerAscii(kCommands[i].name);
    if (f.empty() ||
        (prefix ? nm.rfind(f, 0) == 0 : nm.find(f) != std::string::npos)) {
      // An exact command name wins over a longer command that merely shares
      // the prefix: "/mode" must not autocomplete to "/model " (and swallow
      // whatever the user types next as the model name).
      if (!f.empty() && nm == f) exact.push_back(i);
      else out.push_back(i);
    }
  }
  exact.insert(exact.end(), out.begin(), out.end());
  return exact;
}

bool App::cmdSuggestActive() const {
  if (cmdOpen_ || busy_ || asking()) return false;
  std::string const& t = input_.text();
  return t.size() > 1 && t[0] == '/' &&
         !commandMatches(t.substr(1), true).empty();
}

// Candidates for "/model <prefix>" "/theme <prefix>" "/mode <prefix>"
// "/think <prefix>".
// Model pool: the configured models list, or the last server fetch.
App::ArgSug App::argSuggest(std::string const& text) const {
  ArgSug r;
  if (text.size() < 3 || text[0] != '/') return r;
  size_t sp = text.find(' ');
  if (sp == std::string::npos) return r;
  std::string cmd = text.substr(1, sp - 1);
  std::string pref = text.substr(sp + 1);
  size_t p0 = pref.find_first_not_of(" \t");
  if (p0 == std::string::npos) pref.clear();
  else pref = pref.substr(p0);
  std::vector<std::string> pool;
  if (cmd == "model") {
    pool = modelChoices();
    if (pool.empty()) pool = modelList_;
  } else if (cmd == "theme") {
    pool = {"ember", "ember-light", "terminal", "nord", "gruvbox", "dracula", "solarized"};
  } else if (cmd == "mode") {
    pool = modeNames();
  } else if (cmd == "direction") {
    pool = directionNames();
  } else if (cmd == "think") {
    pool = thinkingLevels();
  } else {
    return r;
  }
  std::string lp = lowerAscii(pref);
  for (auto const& m : pool) {
    if (lp.empty() || lowerAscii(m).rfind(lp, 0) == 0) r.cands.push_back(m);
  }
  if (!r.cands.empty()) r.cmd = cmd;
  return r;
}

bool App::cmdArgSuggestActive() const {
  if (cmdOpen_ || busy_ || asking()) return false;
  std::string const& t = input_.text();
  if (cmdSuggestActive()) return false;  // command-name popup has priority
  return !argSuggest(t).cands.empty();
}

void App::fetchModelList() {
  if (modelFetching_) {
    setStatus("fetching models already in progress...");
    return;
  }
  if (busy_) {
    setStatus("request in flight; list models when it finishes");
    return;
  }
  modelFetching_ = true;
  modelList_.clear();
  // Fetch on a detached thread: the network call must not stall the UI.
  std::string bu = cfg_.baseUrl;
  std::string ak = cfg_.apiKey;
  std::thread([this, bu, ak]() {
    agent::Client c;
    c.configure(bu, ak);
    std::vector<std::string> names;
    int rc = c.listModels(names);
    StreamEvent ev;
    ev.kind = StreamKind::Models;
    ev.turnRc = rc;
    if (rc == 0) {
      for (size_t i = 0; i < names.size(); i++) {
        if (i) ev.text += '\n';
        ev.text += names[i];
      }
    }
    pushEvent(ev);
  }).detach();
  setStatus("fetching models...");
}

// Flattened /model picker pool: grouped models first (in group order), then
// any ungrouped cfg_.models entries. This exact order is what /model <N> and
// the grouped listing use, so numbers always line up.
std::vector<std::string> App::modelChoices() const {
  std::vector<std::string> out;
  for (auto const& g : cfg_.groups)
    for (auto const& m : g.models)
      if (std::find(out.begin(), out.end(), m) == out.end()) out.push_back(m);
  for (auto const& m : cfg_.models)
    if (std::find(out.begin(), out.end(), m) == out.end()) out.push_back(m);
  return out;
}

int App::applyProviderForModel(std::string const& model, std::string* providerName) {
  for (auto const& g : cfg_.groups) {
    if (std::find(g.models.begin(), g.models.end(), model) == g.models.end())
      continue;
    std::string want = g.provider;  // "" = the top-level default connection
    for (auto const& p : cfg_.providers) {
      if (p.name != want) continue;
      cfg_.baseUrl = p.baseUrl;
      std::string key = p.apiKey;
      if (!p.apiKeyEnv.empty())
        if (char const* e = std::getenv(p.apiKeyEnv.c_str())) key = e;
      cfg_.apiKey = key;
      client_.configure(cfg_.baseUrl, cfg_.apiKey);
      if (providerName) *providerName = p.name;
      return 1;
    }
    if (want.empty() || want == "default") {
      if (!cfg_.defaultBaseUrl.empty()) cfg_.baseUrl = cfg_.defaultBaseUrl;
      cfg_.apiKey = cfg_.defaultApiKey;
      client_.configure(cfg_.baseUrl, cfg_.apiKey);
      if (providerName) *providerName = "default";
      return 1;
    }
    if (providerName) *providerName = want;
    return 2;  // group references an unknown provider
  }
  return 0;  // not in any group: current connection stays
}

// Thinking strength for a request: the global level, spelled the way the
// provider serving this model wants it (its group's provider, else the
// default connection).
void App::applyThinking(ChatOptions& opts) const {
  opts.thinking = cfg_.thinking;
  opts.thinkingStyle = cfg_.thinkingStyle;
  for (auto const& g : cfg_.groups) {
    if (std::find(g.models.begin(), g.models.end(), opts.model) == g.models.end())
      continue;
    for (auto const& p : cfg_.providers)
      if (p.name == g.provider) opts.thinkingStyle = p.thinkingStyle;
    break;
  }
}


}  // namespace agent
