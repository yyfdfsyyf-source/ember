// Headless NDJSON protocol (--serve) and the serve-mode status/notice bridge.
// Split out of app.cpp: these emitters talk to the desktop frontend and share
// no rendering state with the TUI.
#include "agent/app.hpp"
#include "agent/background.hpp"
#include "agent/http.hpp"
#include "agent/loop.hpp"
#include "agent/mode.hpp"
#include "agent/session.hpp"
#include "agent/thinking.hpp"
#include "agent/usage.hpp"
#include "agent/version.hpp"
#include "../app_internal.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace agent {

namespace {

struct ServeInbox {
  std::mutex mutex;
  std::vector<std::string> lines;
  std::atomic<bool> eof{false};
};

void serveEmitStreamEvent(StreamEvent const& ev) {
  switch (ev.kind) {
    case StreamKind::Delta:
      serveEmit([&] {
        mini::Value o = serveEvent("delta");
        o.set("text", mini::Value::makeString(ev.text));
        return o;
      }());
      break;
    case StreamKind::Reasoning:
      serveEmit([&] {
        mini::Value o = serveEvent("reasoning");
        o.set("text", mini::Value::makeString(ev.text));
        return o;
      }());
      break;
    case StreamKind::ToolCall:
      serveEmit([&] {
        mini::Value o = serveEvent("tool_call");
        o.set("name", mini::Value::makeString(ev.toolName));
        o.set("args", mini::Value::makeString(ev.toolArgs));
        if (ev.subagent > 0) o.set("subagent", mini::Value::makeInt(ev.subagent));
        return o;
      }());
      break;
    case StreamKind::ToolResult:
      serveEmit([&] {
        mini::Value o = serveEvent("tool_result");
        o.set("name", mini::Value::makeString(ev.toolName));
        o.set("result", mini::Value::makeString(ev.toolResult));
        if (ev.subagent > 0) o.set("subagent", mini::Value::makeInt(ev.subagent));
        return o;
      }());
      break;
    case StreamKind::Error:
      serveEmit([&] {
        mini::Value o = serveEvent("error");
        o.set("message", mini::Value::makeString(ev.error.empty() ? "request failed" : ev.error));
        return o;
      }());
      break;
    case StreamKind::Models:
      serveEmit([&] {
        mini::Value o = serveEvent("models");
        o.set("text", mini::Value::makeString(ev.text));
        o.set("rc", mini::Value::makeInt(ev.turnRc));
        return o;
      }());
      break;
    case StreamKind::Background:
      serveEmit([&] {
        mini::Value o = serveEvent("background");
        o.set("text", mini::Value::makeString(ev.text));
        return o;
      }());
      break;
    case StreamKind::TurnComplete: {
      serveEmit([&] {
        mini::Value o = serveEvent("turn_end");
        o.set("rc", mini::Value::makeInt(ev.turnRc));
        o.set("outcome", mini::Value::makeString(agent::outcomeName(agent::outcomeFromRc(ev.turnRc))));
        return o;
      }());
      // the usage event follows from runServe(), which can see cfg_ / messages_
      break;
    }
    case StreamKind::Reset:
      // The TUI uses Reset to drop a half-streamed block; serve clients just
      // clear their own partial buffer, so the event carries no payload.
      serveEmit(serveEvent("reset"));
      break;
    case StreamKind::Done:
      break;
  }
}

std::string serveStringField(mini::Value const& v, char const* key) {
  mini::Value const* f = v.get(key);
  return (f && f->type == mini::Value::String) ? f->s : std::string();
}

void serveEmitError(std::string const& message) {
  mini::Value o = serveEvent("error");
  o.set("message", mini::Value::makeString(message));
  serveEmit(o);
}

}  // namespace

// Usage event for --serve. Lives here (not with the other serve emitters) because
// the context occupancy and the cost need cfg_ and messages_, which only App sees.
// Money crosses the wire as integer micro-USD: no float noise in the NDJSON.
void App::serveEmitUsage() {
  agent::SessionUsage const u = agent::snapshotUsage();
  double const cost = agent::estimateCostUsd(u, cfg_.costInPerM, cfg_.costOutPerM);
  mini::Value o = serveEvent("usage");
  o.set("turns", mini::Value::makeInt(u.turns));
  o.set("steps", mini::Value::makeInt(u.steps));
  o.set("llmMs", mini::Value::makeInt(u.llmMs));
  o.set("toolMs", mini::Value::makeInt(u.toolMs));
  o.set("promptTokens", mini::Value::makeInt(u.promptTokens));
  o.set("completionTokens", mini::Value::makeInt(u.completionTokens));
  o.set("cachedTokens", mini::Value::makeInt(u.cachedTokens));
  o.set("ctxTokens", mini::Value::makeInt((int64_t)agent::estimateMessagesTokens(messages_)));
  o.set("ctxBudget", mini::Value::makeInt((int64_t)cfg_.budgetTokens));
  o.set("costMicroUsd", mini::Value::makeInt((int64_t)(cost * 1e6 + 0.5)));
  o.set("costBudgetMicroUsd", mini::Value::makeInt((int64_t)(cfg_.costBudgetUsd * 1e6 + 0.5)));
  serveEmit(o);
}

// The status line is the TUI's only feedback channel; in serve mode it becomes
// a "notice" event, which is what makes every existing slash command speak back
// through --serve without reimplementing its message text here.
void App::setStatus(std::string const& s) {
  status_ = s;
  if (!s.empty()) {
    // Signal Workbench: every status message also becomes a short-lived toast
    // so command feedback is visible even when the transcript footer is busy.
    std::string low = app_detail::lowerAscii(s);
    tui::Toast::Level lv = tui::Toast::Level::Info;
    if (low.find("error") != std::string::npos ||
        low.find("failed") != std::string::npos ||
        low.find("invalid") != std::string::npos ||
        s.find("\xE2\x9C\x97") != std::string::npos ||
        s.find("失败") != std::string::npos)
      lv = tui::Toast::Level::Error;
    else if (low.find("warn") != std::string::npos ||
             low.find("cancel") != std::string::npos ||
             low.find("discard") != std::string::npos ||
             s.find("取消") != std::string::npos)
      lv = tui::Toast::Level::Warn;
    else if (low.find("saved") != std::string::npos ||
             low.find("done") != std::string::npos ||
             low.find("complete") != std::string::npos ||
             s.find("\xE2\x9C\x93") != std::string::npos ||
             s.find("已保存") != std::string::npos ||
             s.find("已应用") != std::string::npos)
      lv = tui::Toast::Level::Success;
    toast_.show(s, lv, 3200);
  }
  if (!cfg_.serveMode || s.empty()) return;
  mini::Value o = serveEvent("notice");
  o.set("text", mini::Value::makeString(s));
  serveEmit(o);
}

void App::flashStatus(std::string const& msg) { setStatus(msg); }

void App::tickToast() {
  auto now = std::chrono::steady_clock::now();
  if (lastFrameAt_.time_since_epoch().count() != 0) {
    int dt = (int)std::chrono::duration_cast<std::chrono::milliseconds>(now - lastFrameAt_).count();
    if (dt > 0) toast_.tick(dt);
  }
  lastFrameAt_ = now;
}

// Everything the shell chrome shows: which model/provider connection is live,
// how thinking is spelled on the wire, where files resolve, session identity.
void App::serveEmitState() {
  ChatOptions probe;
  probe.model = cfg_.model;
  applyThinking(probe);
  std::string const style = thinkingStyleFromString(probe.thinkingStyle);
  std::string workspace;
  if (cfg_.activeWorkspace >= 0 &&
      (size_t)cfg_.activeWorkspace < cfg_.workspaces.size())
    workspace = cfg_.workspaces[(size_t)cfg_.activeWorkspace];
  std::error_code ec;
  mini::Value o = serveEvent("state");
  o.set("version", mini::Value::makeString(kVersion));
  o.set("model", mini::Value::makeString(cfg_.model));
  o.set("thinking", mini::Value::makeString(cfg_.thinking));
  o.set("thinkingStyle", mini::Value::makeString(style));
  o.set("thinkingBinary", mini::Value::makeBool(thinkingStyleIsBinary(style)));
  o.set("mode", mini::Value::makeString(cfg_.mode));
  o.set("jsonMode", mini::Value::makeBool(cfg_.jsonMode));
  o.set("cwd", mini::Value::makeString(std::filesystem::current_path(ec).string()));
  o.set("sessionDir", mini::Value::makeString(cfg_.sessionDir));
  o.set("sessionId", mini::Value::makeString(curSessId_));
  o.set("sessionTitle", mini::Value::makeString(curSessTitle_));
  o.set("ctxBudget", mini::Value::makeInt((int64_t)cfg_.budgetTokens));
  o.set("costBudgetMicroUsd",
        mini::Value::makeInt((int64_t)(cfg_.costBudgetUsd * 1e6 + 0.5)));
  o.set("workspace", mini::Value::makeString(workspace));
  o.set("workspaceGuard", mini::Value::makeBool(cfg_.workspaceGuard));
  o.set("busy", mini::Value::makeBool(busy_.load()));
  serveEmit(o);
}

void App::serveEmitSessions() {
  if (cfg_.sessionDir.empty()) {
    serveEmitError("multi-session disabled (no session dir)");
    return;
  }
  refreshSessList();
  mini::Value list = mini::Value::makeArray();
  for (auto const& s : sessVisible_) {
    mini::Value row = mini::Value::makeObject();
    row.set("id", mini::Value::makeString(s.id));
    row.set("title", mini::Value::makeString(s.title));
    row.set("model", mini::Value::makeString(s.model));
    row.set("msgCount", mini::Value::makeInt(s.msgCount));
    row.set("savedAt", mini::Value::makeInt(s.savedAt));
    row.set("current", mini::Value::makeBool(s.id == curSessId_));
    list.arr.push_back(row);
  }
  mini::Value o = serveEvent("sessions");
  o.set("dir", mini::Value::makeString(cfg_.sessionDir));
  o.set("list", list);
  serveEmit(o);
}

void App::serveEmitModelList() {
  std::vector<std::string> const choices = modelChoices();
  // A /model fetch from the endpoint is not grouped, so it carries no group name.
  std::vector<std::string> const pool =
      !choices.empty() ? choices : modelList_;
  mini::Value list = mini::Value::makeArray();
  for (auto const& m : pool) {
    mini::Value row = mini::Value::makeObject();
    std::string group, provider = "default";
    for (auto const& g : cfg_.groups) {
      if (std::find(g.models.begin(), g.models.end(), m) == g.models.end()) continue;
      group = g.name;
      provider = g.provider.empty() ? "default" : g.provider;
      break;
    }
    row.set("name", mini::Value::makeString(m));
    row.set("group", mini::Value::makeString(group));
    row.set("provider", mini::Value::makeString(provider));
    row.set("current", mini::Value::makeBool(m == cfg_.model));
    list.arr.push_back(row);
  }
  mini::Value o = serveEvent("model_list");
  o.set("list", list);
  o.set("source",
        mini::Value::makeString(choices.empty() ? "fetched" : "settings"));
  serveEmit(o);
}

void App::serveEmitWorkspaces() {
  mini::Value list = mini::Value::makeArray();
  for (size_t i = 0; i < cfg_.workspaces.size(); i++) {
    mini::Value row = mini::Value::makeObject();
    row.set("index", mini::Value::makeInt((int64_t)i));
    row.set("path", mini::Value::makeString(cfg_.workspaces[i]));
    row.set("current", mini::Value::makeBool((int)i == cfg_.activeWorkspace));
    list.arr.push_back(row);
  }
  mini::Value o = serveEvent("workspaces");
  o.set("list", list);
  o.set("active", mini::Value::makeInt(cfg_.activeWorkspace));
  o.set("guard", mini::Value::makeBool(cfg_.workspaceGuard));
  serveEmit(o);
}

// Replay of the live conversation, so switching sessions in the GUI shows what
// is actually in messages_ rather than an empty transcript.
void App::serveEmitHistory() {
  std::vector<Message> snapshot;
  {
    std::lock_guard lk(msgsMutex_);
    snapshot = messages_;
  }
  mini::Value list = mini::Value::makeArray();
  for (auto const& m : snapshot) {
    if (m.role == "user" && !m.content.empty()) {
      mini::Value row = mini::Value::makeObject();
      row.set("kind", mini::Value::makeString("user"));
      row.set("text", mini::Value::makeString(m.content));
      list.arr.push_back(row);
      continue;
    }
    if (m.role == "assistant") {
      if (!m.content.empty()) {
        mini::Value row = mini::Value::makeObject();
        row.set("kind", mini::Value::makeString("assistant"));
        row.set("text", mini::Value::makeString(m.content));
        list.arr.push_back(row);
      }
      for (auto const& tc : m.toolCalls) {
        mini::Value row = mini::Value::makeObject();
        row.set("kind", mini::Value::makeString("tool"));
        row.set("id", mini::Value::makeString(tc.id));
        row.set("name", mini::Value::makeString(tc.name));
        row.set("args", mini::Value::makeString(tc.arguments));
        list.arr.push_back(row);
      }
      continue;
    }
    if (m.role == "tool") {
      mini::Value row = mini::Value::makeObject();
      row.set("kind", mini::Value::makeString("tool_result"));
      row.set("id", mini::Value::makeString(m.toolCallId));
      row.set("result", mini::Value::makeString(m.content));
      list.arr.push_back(row);
    }
  }
  mini::Value o = serveEvent("history");
  o.set("list", list);
  serveEmit(o);
}

// /new: start a fresh session and tell the frontend to drop its transcript.
void App::serveNewSession() {
  if (busy_) {
    serveEmitError("a turn is running; start a new session when it finishes");
    return;
  }
  newSessionNow();
  serveEmitSessions();
  serveEmitState();
  serveEmit(serveEvent("clear"));
}

void App::serveClearTranscript() {
  runCommand("/clear");
  serveEmit(serveEvent("clear"));
}

// Every key here maps onto the slash command that already owns the logic:
// validation, settings save and the provider switch all stay single-sourced.
void App::serveSet(std::string const& key, std::string const& value) {
  if (key == "thinking") {
    runCommand("/think " + value);
  } else if (key == "model") {
    runCommand("/model " + value);
  } else if (key == "mode") {
    runCommand("/mode " + value);
  } else if (key == "workspace") {
    runCommand("/ws use " + value);
    serveEmitWorkspaces();  // the list carries which row is active
  } else if (key == "json") {
    bool const want = (value == "on" || value == "true" || value == "1");
    if (want != cfg_.jsonMode) runCommand("/json");  // /json only toggles
  } else {
    serveEmitError("unknown set key: " + key);
    return;
  }
  serveEmitState();
}

int App::runServe() {
  auto inbox = std::make_shared<ServeInbox>();
  // Blocking stdin reads must not stall the event pump, so lines go through a
  // queue. Detached: getline cannot be interrupted portably, and the process
  // exits right after the loop, which reclaims it.
  std::thread reader([inbox] {
    std::string line;
    while (std::getline(std::cin, line)) {
      std::lock_guard lk(inbox->mutex);
      if (inbox->lines.size() >= 1024) continue;  // runaway frontend: drop, don't grow
      inbox->lines.push_back(std::move(line));
    }
    inbox->eof = true;
  });
  reader.detach();

  {
    std::error_code ec;
    mini::Value hello = serveEvent("ready");
    hello.set("version", mini::Value::makeString(kVersion));
    hello.set("model", mini::Value::makeString(cfg_.model));
    hello.set("mode", mini::Value::makeString(cfg_.mode));
    hello.set("cwd", mini::Value::makeString(std::filesystem::current_path(ec).string()));
    hello.set("session", mini::Value::makeString(
                             cfg_.sessionPath.empty() ? cfg_.sessionDir : cfg_.sessionPath));
    // budgets travel with the handshake so the frontend can draw the rings
    // before the first turn finishes
    hello.set("ctxBudget", mini::Value::makeInt((int64_t)cfg_.budgetTokens));
    hello.set("costBudgetMicroUsd", mini::Value::makeInt((int64_t)(cfg_.costBudgetUsd * 1e6 + 0.5)));
    serveEmit(hello);
    // "ready" carries the model but not how thinking is spelled on the wire,
    // the live session or the workspace, so the full state follows immediately.
    // The resumed conversation follows too: init() may have loaded a session,
    // and an empty transcript would misrepresent that to the frontend.
    serveEmitState();
    serveEmitHistory();
  }

  for (;;) {
    std::vector<StreamEvent> evs;
    drainEvents(&evs);
    for (auto const& ev : evs) {
      serveEmitStreamEvent(ev);
      if (ev.kind == StreamKind::TurnComplete) serveEmitUsage();
    }

    // A background task that finished while this session sat idle wakes the
    // model with a follow-up turn; the client simply sees a new event stream.
    if (maybeAutoContinue()) continue;

    std::string line;
    bool haveLine = false;
    {
      std::lock_guard lk(inbox->mutex);
      if (!inbox->lines.empty()) {
        line = std::move(inbox->lines.front());
        inbox->lines.erase(inbox->lines.begin());
        haveLine = true;
      }
    }

    bool quit = false;
    if (haveLine) {
      mini::Value cmd = mini::parse(line);
      std::string const type = serveStringField(cmd, "type");
      if (type == "prompt") {
        std::string const text = serveStringField(cmd, "text");
        if (text.empty()) {
          serveEmitError("prompt without text");
        } else if (busy_) {
          serveEmitError("a turn is already running");
        } else {
          startTurn(text);
        }
      } else if (type == "answer") {
        // Optional "id" correlates the reply with a specific "ask" event;
        // without it the oldest pending question is answered (legacy clients).
        int id = 0;
        if (auto const* iv = cmd.get("id");
            iv && (iv->type == mini::Value::Int || iv->type == mini::Value::Double))
          id = (int)iv->asInt(0);
        answerAsk(serveStringField(cmd, "text"), id);
      } else if (type == "cancel") {
        if (cancelFlag_) cancelFlag_->store(true);
      } else if (type == "shutdown") {
        quit = true;
      } else if (type == "command") {
        std::string const text = serveStringField(cmd, "text");
        if (text.size() < 2 || text[0] != '/') {
          serveEmitError("command must start with / (got: " + text + ")");
        } else if (text == "/sessions" || text == "/ls") {
          serveEmitSessions();  // the TUI opens a browser; the GUI wants the list
        } else if (text == "/usage" || text == "/cost") {
          serveEmitUsage();
        } else if (text == "/model" || text == "/models") {
          serveEmitModelList();
        } else if (text == "/new") {
          serveNewSession();
        } else if (text == "/clear") {
          serveClearTranscript();
        } else {
          submit(text);
          // Any command may move model / thinking / mode / workspace, so the
          // shell re-reads state after each one; /ws also refreshes the list.
          if (text.rfind("/ws", 0) == 0) serveEmitWorkspaces();
          serveEmitState();
        }
      } else if (type == "commands") {
        serveEmitCommands();
      } else if (type == "set") {
        serveSet(serveStringField(cmd, "key"), serveStringField(cmd, "value"));
      } else if (type == "state") {
        serveEmitState();
      } else if (type == "models") {
        serveEmitModelList();
      } else if (type == "sessions") {
        serveEmitSessions();
      } else if (type == "session") {
        std::string const id = serveStringField(cmd, "id");
        if (busy_) {
          serveEmitError("a turn is running; switch sessions when it finishes");
        } else if (id.empty()) {
          serveEmitError("session without id");
        } else {
          serveEmitSessions();  // refills sessVisible_, which switchSession indexes
          int idx = -1;
          for (size_t i = 0; i < sessVisible_.size(); i++) {
            if (sessVisible_[i].id == id) { idx = (int)i; break; }
          }
          if (idx < 0) {
            serveEmitError("no such session: " + id);
          } else {
            switchSession(idx);
            serveEmitState();
            serveEmitHistory();
          }
        }
      } else if (type == "new_session") {
        serveNewSession();
      } else if (type == "workspaces") {
        serveEmitWorkspaces();
      } else if (type == "commands") {
        serveEmitCommands();
      } else if (type == "history") {
        serveEmitHistory();
      } else if (type == "usage") {
        serveEmitUsage();
      } else if (type == "compact") {
        runCommand("/compact");
      } else if (type == "clear") {
        serveClearTranscript();
      } else if (!type.empty()) {
        serveEmitError("unknown command: " + type);
      } else {
        serveEmitError("command without a type field");
      }
    }

    bool inboxEmpty = false;
    {
      std::lock_guard lk(inbox->mutex);
      inboxEmpty = inbox->lines.empty();
    }
    // Exit on an explicit shutdown, or when the host closed stdin and no turn
    // is in flight.
    if (quit || (inbox->eof && inboxEmpty && !busy_)) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(8));
  }

  // A shutdown mid-turn must not hang the exit: the process teardown reclaims
  // the worker, but a finished turn still gets its session saved.
  if (!busy_ && worker_.joinable()) worker_.join();
  persistSession(true);
  return 0;
}

}  // namespace agent
