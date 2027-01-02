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

std::string App::execTool(std::string const& name, std::string const& argsJson) {
  // Manual modes follow cfg_.mode immediately; auto mode uses the scenario
  // locked at turn start (so tools cannot change mid-turn).
  Mode const gating = modeFromString(cfg_.mode) == Mode::Auto
                          ? activeToolScenario_ : modeFromString(cfg_.mode);
  if (!modeAllowsTool(gating, name)) {
    mini::Value e = mini::Value::makeObject();
    e.set("error", mini::Value::makeString("tool '" + name + "' is not available in mode '" +
                                           modeToString(gating) + "'"));
    return mini::dump(e);
  }
  auto t0 = std::chrono::steady_clock::now();
  {
    // Plugin lifecycle hooks: every dispatch through execTool (main turns,
    // sub-agents) notifies plugins that advertised the matching hook.
    mini::Value before = mini::Value::makeObject();
    before.set("tool", mini::Value::makeString(name));
    mini::Value am;
    if (mini::tryParse(argsJson, am) && am.type == mini::Value::Object) {
      before.set("arguments", std::move(am));
    } else {
      before.set("arguments", mini::Value::makeString(argsJson));
    }
    emitPluginEvent(plugins_, "tool.before", std::move(before));
  }
  std::string result = tools_.run(name, argsJson);
  if (name == "background_start") {
    // Remember which session owns the task so its completion notice wakes the
    // right conversation (not whichever session is active when it exits).
    mini::Value started;
    if (mini::tryParse(result, started) && started.has("id")) {
      std::lock_guard lk(bgMutex_);
      bgOwners_[started.get("id")->asString()] = bgCurrentSession_;
    }
  }
  {
    mini::Value after = mini::Value::makeObject();
    after.set("tool", mini::Value::makeString(name));
    mini::Value am;
    if (mini::tryParse(argsJson, am) && am.type == mini::Value::Object) {
      after.set("arguments", std::move(am));
    } else {
      after.set("arguments", mini::Value::makeString(argsJson));
    }
    mini::Value rv;
    bool ok = !mini::tryParse(result, rv) || !rv.has("error");
    after.set("ok", mini::Value::makeBool(ok));
    after.set("duration_ms",
              mini::Value::makeInt((int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now() - t0)
                                       .count()));
    // Cap the echoed result: the pipe is line-framed and plugins rarely need
    // more than the head of a large tool output.
    std::string text = result;
    if (text.size() > 2000) text = text.substr(0, 2000) + "...[truncated]";
    after.set("result", mini::Value::makeString(text));
    emitPluginEvent(plugins_, "tool.after", std::move(after));
  }
  recordToolRun((int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0)
                    .count());
  noteToolUsed(name);
  return result;
}


// ---------------------------------------------------------------------------
// Workspaces: multiple roots, active one is the process CWD; tool access that
// resolves outside every root is blocked unless the user approves it (the
// approval reuses the ask_user input channel from the worker thread).
// ---------------------------------------------------------------------------

void App::resolveModeForTurn(std::string const& userText) {
  Mode const cfgMode = modeFromString(cfg_.mode);
  Direction const cfgDir = directionFromString(cfg_.direction);
  if (cfgMode == Mode::Auto) {
    lastAuto_ = detectAuto(userText, std::filesystem::current_path().string());
    activeScenario_ = lastAuto_.scenario;
    activeToolScenario_ = autoEffectiveTools(lastAuto_);
    activeDirection_ = (cfgDir == Direction::Auto) ? lastAuto_.direction : cfgDir;
  } else {
    activeScenario_ = cfgMode;
    activeToolScenario_ = cfgMode;
    // Direction still composes with a manually chosen scenario.
    activeDirection_ = (cfgDir == Direction::Auto)
                           ? detectAuto(userText, std::string()).direction
                           : cfgDir;
  }
}

std::string App::modeStatusLine() const {
  std::string dir = directionToString(activeDirection_);
  std::string dirTag = cfg_.direction == "auto" ? "auto(" + dir + ")" : dir;
  if (modeFromString(cfg_.mode) == Mode::Auto)
    return "mode: auto \xE2\x86\x92 " + autoBanner(lastAuto_) +
           "  [" + lastAuto_.reason + "]  direction: " + dirTag;
  return "mode: " + modeToString(activeScenario_) + "  direction: " + dirTag;
}

std::vector<std::string> App::makeToolSubset() const {
  Mode m = modeFromString(cfg_.mode) == Mode::Auto ? activeToolScenario_
                                                  : modeFromString(cfg_.mode);
  {
    // Restrictive modes advertise exactly their allowlist (plus plugin/MCP
    // tools further down); open modes fall through to the full core set.
    std::vector<std::string> allow = modeToolAllowlist(m);
    if (!allow.empty()) {
      std::vector<std::string> out;
      for (auto const& c : allow) {
        Tool const* t = tools_.find(c);
        if (t && t->enabled) out.push_back(c);
      }
      return out;
    }
  }
  static const char* kCore[] = {
      "shell_exec",          "web_fetch",       "web_search",
      "file_read",           "file_write",      "edit",
      "patch",               "file_list",       "grep",
      "glob",                "ask_user",        "verify",
      "remember",            "recall",          "finish",
      "todowrite",
      "subagent",            "subagent_parallel",
      "background_start",    "background_status", "background_kill",
      "background_list",     "desktop_windows",   "desktop_tree",
      "desktop_click",       "desktop_type",      "desktop_key",
      "desktop_scroll",      "desktop_wait"};
  std::vector<std::string> out;
  for (auto const* c : kCore) {
    Tool const* t = tools_.find(c);
    if (t && t->enabled) out.push_back(c);
  }
  {
    std::lock_guard lk(toolsUsedMutex_);
    for (auto const& n : toolsUsed_) {
      if (std::find(out.begin(), out.end(), n) == out.end() &&
          tools_.find(n) && tools_.find(n)->enabled)
        out.push_back(n);
    }
  }
  for (auto const& n : modeExtraTools(m)) {
    if (std::find(out.begin(), out.end(), n) == out.end()) {
      Tool const* t = tools_.find(n);
      if (t && t->enabled) out.push_back(n);
    }
  }
  // Plugin and MCP tools (registered after init's builtin snapshot) are always
  // advertised once enabled, so an external tool needs no prior use to appear.
  for (auto const& n : tools_.names()) {
    if (std::find(out.begin(), out.end(), n) != out.end()) continue;
    if (std::find(builtinNames_.begin(), builtinNames_.end(), n) != builtinNames_.end()) continue;
    Tool const* t = tools_.find(n);
    if (t && t->enabled) out.push_back(n);
  }
  return out;
}

void App::noteToolUsed(std::string const& name) {
  std::lock_guard lk(toolsUsedMutex_);
  if (name.empty()) return;
  if (std::find(toolsUsed_.begin(), toolsUsed_.end(), name) == toolsUsed_.end())
    toolsUsed_.push_back(name);
}

void App::pushEvent(StreamEvent const& ev) {
  std::lock_guard lk(qmutex_);
  events_.push_back(ev);
}

void App::submit(std::string const& text) {
  std::string t = text;
  if (t.empty()) return;
  if (t[0] == '/') { runCommand(t); return; }
  startTurn(t);
}

void App::startTurn(std::string const& userText) {
  startTurnInternal(userText, false);
}

bool App::maybeAutoContinue() {
  if (!cfg_.autoContinueBackground || cfg_.autoContinueMax <= 0) return false;
  if (busy_.load() || autoTurnsSinceUser_ >= cfg_.autoContinueMax) return false;
  std::string notes;
  {
    std::lock_guard lk(bgMutex_);
    if (bgNotes_.empty()) return false;
    for (auto const& n : bgNotes_) notes += n + "\n";
    bgNotes_.clear();
  }
  autoTurnsSinceUser_++;
  startTurnInternal("后台任务完成通知（自动续跑）：\n" + notes +
                        "请根据以上结果继续完成用户原来的任务；如果已全部完成，调用 finish "
                        "简要汇报结果。",
                    true);
  return true;
}

void App::startTurnInternal(std::string const& userText, bool autoTurn) {
  if (busy_.exchange(true)) return;
  resolveModeForTurn(userText);  // lock scenario + direction for this whole turn
  setStatus(modeStatusLine());
  if (!autoTurn) autoTurnsSinceUser_ = 0;
  metrics_.beginTurn();
  {
    std::lock_guard lk(bgMutex_);
    // Give the session a stable id before any background task is started, so
    // its completion notice can be routed back to this exact conversation.
    if (curSessId_.empty() && !cfg_.sessionDir.empty())
      curSessId_ = agent::makeSessionId();
    bgCurrentSession_ = curSessId_;
  }
  if (convo_.streaming()) convo_.endStream();
  // opencode spaces turns with a blank line; the user turn itself is a raised
  // card with a "┃" rail instead of a "❯" prompt line.
  if (turnNum_ > 0) convo_.append("", stAssistant());
  if (autoTurn)
    convo_.append("  \xE2\xA7\x97 后台任务完成，自动续跑\n", stToolResult());
  else
    appendUserCard(userText);
  // Make automatic scenario+direction visible on every turn so the user can
  // spot a misclassification and override with /mode or /direction.
  if (modeFromString(cfg_.mode) == Mode::Auto)
    convo_.append("  \xE2\x86\xB3 auto \xE2\x86\x92 " + autoBanner(lastAuto_) +
                  "  (" + lastAuto_.reason + ")\n", stDim());
  convo_.append("", stAssistant());

  turnNum_++;
  {
    agent::TrajEvent ev;
    ev.kind = agent::TrajKind::TurnStart;
    ev.turn = turnNum_;
    ev.model = cfg_.model;
    traj_.append(ev);
  }
  {
    agent::TrajEvent ev;
    ev.kind = agent::TrajKind::UserMessage;
    ev.turn = turnNum_;
    ev.source = autoTurn ? "background" : "prompt";
    ev.text = userText;
    traj_.append(ev);
  }

  std::vector<Message> snapshot;
  {
    std::lock_guard lk(msgsMutex_);
    messages_.emplace_back("user", userText);
    snapshot = messages_;
  }
  recordTurn();
  turnStartUsage_ = agent::snapshotUsage();

  ChatOptions opts;
  opts.model = cfg_.model;
  opts.stream = true;
  opts.jsonMode = cfg_.jsonMode;
  {
    // Snapshot the composed system prompt for the session (ZCode's prompt
    // snapshot): identical bytes on every turn keep the provider prefix cache
    // warm, and a mid-session change only rebuilds when an input actually
    // affecting composition changes.
    std::string sig = cfg_.promptProfile + "\x01" + cfg_.systemPrompt + "\x01" +
                      cfg_.rulesPath + "\x01" + cfg_.mode + "\x01" +
                      modeToString(activeScenario_) + "\x01" +
                      directionToString(activeDirection_) + "\x01" +
                      std::to_string(cfg_.activeWorkspace) + "\x01" +
                      std::to_string(plugins_.size());
    if (sig != pinnedSysSignature_) {
      std::string sys = cfg_.systemPrompt.empty()
                            ? composeEmberSystemPrompt(cfg_.promptProfile)
                            : cfg_.systemPrompt;
      std::string rules = loadRulesText(cfg_.rulesPath);
      if (!rules.empty()) sys += "\n\n" + rules;
      std::string skills = pluginSkillsText(plugins_);
      if (!skills.empty()) sys += "\n\n" + skills;
      // Scenario prompt (what kind of work + tool discipline), then direction
      // prompt (how to advance this turn). Both can be automatic or manual.
      std::string mi = modeInstructions(activeScenario_);
      if (!mi.empty()) sys += "\n\n" + mi;
      std::string di = directionInstructions(activeDirection_);
      if (!di.empty()) sys += "\n\n" + di;
      sys += workspaceNote();
      pinnedSysPrompt_ = std::move(sys);
      pinnedSysSignature_ = std::move(sig);
    }
    opts.systemPrompt = pinnedSysPrompt_;
  }
  opts.toolResultCap = cfg_.toolResultCap;
  opts.prune = cfg_.pruneBeforeSend;
  applyThinking(opts);
  if (!cfg_.jsonMode) opts.toolsJson = tools_.toolsJson(makeToolSubset());
  // Fresh cancellation token per turn: Esc / Ctrl+C / serve "cancel" flips it
  // and the transport aborts the transfer instead of draining the response.
  cancelFlag_ = std::make_shared<std::atomic<bool>>(false);
  opts.cancel = cancelFlag_;
  // Foreground shell tools share this token so Esc / "cancel" kills their
  // child process group instead of waiting for long commands to finish.
  setToolCancelFlag(cancelFlag_);

  worker_ = std::thread([this, snapshot, opts]() mutable {
    int rc = 0;
    try {
      // Surface background-task completions to the model at the start of this
      // turn, after the user's new message.
      {
        std::vector<std::string> notes;
        {
          std::lock_guard lk(bgMutex_);
          notes.swap(bgNotes_);
        }
        for (auto const& n : notes) {
          Message m;
          m.role = "user";
          m.content = "[后台任务通知] " + n;
          snapshot.push_back(std::move(m));
        }
      }
      TurnLoopPolicy loopPolicy;
      loopPolicy.compactBudgetTokens = cfg_.budgetTokens;
      rc = runTurn(
          client_, snapshot, opts,
          [this](std::string const& name, std::string const& argsJson) {
            return execTool(name, argsJson);
          },
          [this](StreamEvent const& ev) { pushEvent(ev); }, 0, loopPolicy);

      // Compact even when the turn failed (e.g. tool-loop limit): skipping it
      // on rc != 0 let the history grow unbounded across failed turns.
      if (cfg_.budgetTokens > 0) {
        ChatOptions copts;
        copts.model = cfg_.model;
        copts.stream = false;
        copts.thinking = cfg_.thinking;
        copts.thinkingStyle = cfg_.thinkingStyle;
        copts.systemPrompt = pinnedSysPrompt_;
        copts.toolResultCap = cfg_.toolResultCap;
        copts.prune = cfg_.pruneBeforeSend;
        compactConversation(client_, snapshot, copts, cfg_.budgetTokens,
                            [this](std::string const& note) {
                              StreamEvent ev;
                              ev.kind = StreamKind::ToolResult;
                              ev.toolName = "context";
                              ev.toolResult = note;
                              pushEvent(ev);
                            });
      }
    } catch (std::exception const& e) {
      StreamEvent err;
      err.kind = StreamKind::Error;
      err.error = std::string("worker exception: ") + e.what();
      pushEvent(err);
      rc = 1;
    } catch (...) {
      StreamEvent err;
      err.kind = StreamKind::Error;
      err.error = "worker exception (unknown)";
      pushEvent(err);
      rc = 1;
    }

    setToolCancelFlag(nullptr);
    StreamEvent done;
    done.kind = StreamKind::TurnComplete;
    done.turnRc = rc;
    done.turnMessages = std::move(snapshot);
    pushEvent(done);
  });
}

void App::appendTurnEndTraj(int turn, int rc) {
  agent::SessionUsage now = agent::snapshotUsage();
  auto d = [](int64_t a, int64_t b) { return b >= 0 && a >= b ? a - b : -1; };
  agent::TrajEvent te;
  te.kind = agent::TrajKind::TurnEnd;
  te.turn = turn;
  te.rc = rc;
  te.text = rc == 0 ? "completed" : "failed";
  te.promptTokens = d(now.promptTokens, turnStartUsage_.promptTokens);
  te.completionTokens = d(now.completionTokens, turnStartUsage_.completionTokens);
  te.cachedTokens = d(now.cachedTokens, turnStartUsage_.cachedTokens);
  traj_.append(te);
  trajDirty_ = true;
}

void App::settleTrajStream() {
  trajDirty_ = true;
  auto isBlank = [](std::string const& s) {
    for (char ch : s)
      if (ch != ' ' && ch != '\t' && ch != '\n' && ch != '\r') return false;
    return true;
  };
  if (!pendingReasoning_.empty() && !isBlank(pendingReasoning_)) {
    agent::TrajEvent ev;
    ev.kind = agent::TrajKind::Reasoning;
    ev.turn = turnNum_;
    ev.text = pendingReasoning_;
    traj_.append(ev);
  }
  pendingReasoning_.clear();
  if (!pendingDelta_.empty() && !isBlank(pendingDelta_)) {
    agent::TrajEvent ev;
    ev.kind = agent::TrajKind::Assistant;
    ev.turn = turnNum_;
    ev.text = pendingDelta_;
    traj_.append(ev);
  }
  pendingDelta_.clear();
}

bool App::drainEvents(std::vector<StreamEvent>* out) {
  std::vector<StreamEvent> evs;
  {
    std::lock_guard lk(qmutex_);
    evs.swap(events_);
  }
  if (!evs.empty()) trajDirty_ = true;
  // Coalesce consecutive Delta/Reasoning chunks: streaming tokens can arrive
  // several per frame, and every convo_.streamAppend re-parses the whole
  // markdown tail. Merging keeps the UI at a true character-by-character
  // cadence without staggering over repeated full re-parses.
  std::vector<StreamEvent> merged;
  merged.reserve(evs.size());
  {
    std::string rbuf, dbuf;
    auto flush = [&]() {
      if (!rbuf.empty()) {
        StreamEvent e;
        e.kind = StreamKind::Reasoning;
        e.text = rbuf;
        merged.push_back(std::move(e));
        rbuf.clear();
      }
      if (!dbuf.empty()) {
        StreamEvent e;
        e.kind = StreamKind::Delta;
        e.text = dbuf;
        merged.push_back(std::move(e));
        dbuf.clear();
      }
    };
    for (auto const& ev : evs) {
      if (ev.kind == StreamKind::Reasoning) {
        rbuf += stripAnsi(ev.text);
        continue;
      }
      if (ev.kind == StreamKind::Delta) {
        dbuf += stripAnsi(ev.text);
        continue;
      }
      flush();
      merged.push_back(ev);
    }
    flush();
  }
  for (auto const& ev : merged) {
    switch (ev.kind) {
      case StreamKind::Reasoning: {
        std::string safe = stripAnsi(ev.text);
        if (safe.empty()) break;
        pendingReasoning_ += safe;
        beginStream(stReasoning());
        convo_.streamAppend(safe.c_str());
        break;
      }
      case StreamKind::Delta: {
std::string safe = stripAnsi(ev.text);
    if (safe.empty()) break;
    metrics_.onDelta(safe);
    pendingDelta_ += safe;
    beginStream(stAssistant());
    convo_.streamAppend(safe.c_str());
    break;
  }
  case StreamKind::ToolCall: {
    metrics_.onToolCall(ev.toolName, ev.toolArgs, ev.subagent);
    settleTrajStream();
    if (convo_.streaming()) convo_.endStream();
    std::string who;
    if (ev.subagent > 0) who = "[subagent " + std::to_string(ev.subagent) + "] ";
    convo_.append("   \xE2\x9A\x99 " + who + stripAnsi(ev.toolName) + " " +
                      stripAnsi(excerpt(ev.toolArgs, 80)) + "\n",
                  stTool());
    agent::TrajEvent te;
    te.kind = agent::TrajKind::ToolCall;
    te.turn = turnNum_;
    te.toolName = stripAnsi(ev.toolName);
    te.toolArgs = stripAnsi(ev.toolArgs);
    if (ev.subagent > 0) te.source = "subagent";
    traj_.append(te);
    break;
  }
      case StreamKind::ToolResult: {
        settleTrajStream();
        if (convo_.streaming()) convo_.endStream();
        std::string res = stripAnsi(ev.toolResult);
        bool blank = true;
        for (char ch : res)
          if (ch != ' ' && ch != '\t' && ch != '\n' && ch != '\r') {
            blank = false;
            break;
          }
        if (blank) res = "[no output]";
        if (res.size() > 4096) res = res.substr(0, 4096) + "\n...[truncated]";
        std::string who;
        if (ev.subagent > 0) who = "[subagent " + std::to_string(ev.subagent) + "] ";
        convo_.append("    \xE2\x86\xB3 " + who + excerpt(res, 120) + "\n", stToolResult());
        agent::TrajEvent te;
        te.kind = ev.toolName == "context" ? agent::TrajKind::ContextNote
                                           : agent::TrajKind::ToolResult;
        te.turn = turnNum_;
        te.toolName = stripAnsi(ev.toolName);
        te.text = res;
        if (ev.subagent > 0) te.source = "subagent";
        traj_.append(te);
        break;
      }
      case StreamKind::Background: {
        settleTrajStream();
        if (convo_.streaming()) convo_.endStream();
        if (!ev.text.empty()) {
          convo_.append("  \xE2\xA7\x97 " + excerpt(ev.text, 120) + "\n",
                        stToolResult());
          agent::TrajEvent te;
          te.kind = agent::TrajKind::ContextNote;
          te.turn = turnNum_;
          te.source = "background";
          te.text = ev.text;
          traj_.append(te);
        }
        break;
      }
      case StreamKind::Error: {
        settleTrajStream();
        std::string msg = ev.error.empty() ? "request failed" : ev.error;
        appendError(msg);
        agent::TrajEvent te;
        te.kind = agent::TrajKind::Error;
        te.turn = turnNum_;
        te.text = msg;
        traj_.append(te);
        break;
      }
      case StreamKind::Reset:
        // Nothing to unwind here: the streaming block keeps whatever text it
        // already rendered and the next delta starts a fresh one.
        break;
      case StreamKind::Done:
        metrics_.onDone(snapshotLastChat());
        break;
      case StreamKind::Models: {
        modelFetching_ = false;
        if (ev.turnRc != 0) {
          appendError(ev.turnRc == -1
                          ? "fetching models failed: " + agent::httpLastErrorDetail()
                          : "fetching models failed: HTTP " + std::to_string(ev.turnRc));
          break;
        }
        std::string rest2 = ev.text;
        size_t start = 0;
        while (start <= rest2.size()) {
          size_t nl = rest2.find('\n', start);
          std::string line =
              nl == std::string::npos ? rest2.substr(start) : rest2.substr(start, nl - start);
          if (!line.empty()) modelList_.push_back(line);
          if (nl == std::string::npos) break;
          start = nl + 1;
        }
        if (convo_.streaming()) convo_.endStream();
        convo_.append("\xE2\x97\xBB models (" + std::to_string(modelList_.size()) + ")\n",
                      stDim());
        for (size_t i = 0; i < modelList_.size(); i++)
          convo_.append("  " + std::to_string(i + 1) + ".  " + modelList_[i] + "\n",
                        stAssistant());
        convo_.append("  切换: /model <名称或编号>\n", stDim());
        setStatus("/model NAME 或 /model 编号");
        break;
      }
      case StreamKind::TurnComplete: {
        metrics_.freeze();
        settleTrajStream();
        if (convo_.streaming()) convo_.endStream();
        {
          std::lock_guard lk(msgsMutex_);
          messages_ = ev.turnMessages;
        }
persistSession(true);  // exit: never lose the last turn to the save throttle
        busy_ = false;
        if (worker_.joinable()) worker_.join();
        if (ev.turnRc == -3) {
          appendBlock("request cancelled", stDim(), true);
        } else if (ev.turnRc != 0) {
          auto outcome = agent::outcomeFromRc(ev.turnRc);
          std::string msg = std::string("turn ") + agent::outcomeName(outcome) +
                            " (rc=" + std::to_string(ev.turnRc) + ")";
          if (outcome == agent::TurnOutcome::Incomplete)
            msg += ": no final answer, work may still be pending";
          appendError(msg);
        }
        appendTurnEndTraj(turnNum_, ev.turnRc);
        setStatus("");
        break;
      }
      default:
        break;
    }
  }
  if (out) *out = merged;
  if (trajOpen_ && trajDirty_) {
    rebuildTrajList();
    trajDirty_ = false;
  }
  return !evs.empty();
}


}  // namespace agent
