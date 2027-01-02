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

int App::currentPageId() const {
  if (tasksOpen_) return 9;
  if (dialog_.active()) return 8;
  if (providerOpen_) return 7;
  if (settingsOpen_) return 6;
  if (cmdOpen_) return 5;
  if (metricsOpen_) return 4;
  if (usageOpen_) return 3;
  if (trajOpen_) return 2;
  if (sessOpen_) return 1;
  return 0;
}

void App::notePageChange() {
  int const page = currentPageId();
  if (page == lastPageId_) return;
  bool const first = lastPageId_ < 0;
  lastPageId_ = page;
  pageAnimating_ = cfg_.animations && !first;
  pageAnimAt_ = std::chrono::steady_clock::now();
  forceFull_ = true;
}

void App::applyTransitionOverlay() {
  if (!pageAnimating_) return;
  auto now = std::chrono::steady_clock::now();
  double p = std::chrono::duration<double, std::milli>(now - pageAnimAt_).count() / 220.0;
  if (p >= 1.0) {
    pageAnimating_ = false;
    return;
  }
  // easeOutCubic, quantized to character rows: terminals have no sub-cell
  // positioning (OpenTUI constraint), and layout itself never animates.
  double e = 1.0 - (1.0 - p) * (1.0 - p) * (1.0 - p);
  int reveal = std::max(1, (int)(e * rows_));
  tui::Cell blank{};
  for (int y = reveal; y < rows_; y++)
    screen_.fill(tui::Rect(0, y, cols_, 1), blank);
  // Brand-gradient scanline at the reveal edge + smooth top progress bar.
  if (reveal < rows_ && reveal > 0)
    tui::drawGradientH(screen_, tui::Rect{0, reveal, cols_, 1},
                       {{0.0f, cAgent()}, {0.5f, cInfo()}, {1.0f, cAgent()}});
  tui::drawProgressSmooth(screen_, tui::Rect{0, 0, cols_, 1}, (float)e,
                          cAgent(), cBgBase());
}

bool App::openPageById(int id) {
  if (id < 0 || (id > 6 && id != 9)) return false;
  if (id == 1 && busy_) {
    setStatus("request in flight; open sessions when it finishes");
    return false;
  }
  // Close the active overlay with its own cleanup before switching.
  if (cmdOpen_) {
    cmdFilter_ = input_.text();
    input_.setText(savedInput_);
    cmdOpen_ = false;
  }
  if (trajOpen_) closeTrajectory();
  metricsOpen_ = false;
  usageOpen_ = false;
  settingsOpen_ = false;
  providerOpen_ = false;
  sessOpen_ = false;
  tasksOpen_ = false;
  if (dialog_.active()) {
    dialog_.close();
    if (dialogCb_) dialogCb_(-1);
  }
  switch (id) {
    case 1: sessOpen_ = true; break;
    case 2: openTrajectory(); break;
    case 3: usageOpen_ = true; break;
    case 4: metricsOpen_ = true; break;
    case 5: break;  // command palette has its own key binding
    case 6: openSettings(); break;
    case 9: openTasks(); break;
    default: break;
  }
  forceFull_ = true;
  return true;
}

void App::handleMouseClick(int x, int y) {
  // Hit zones are registered during the last render, newest first.
  for (auto it = hitZones_.rbegin(); it != hitZones_.rend(); ++it) {
    if (x < it->x || x >= it->x + it->w || y < it->y || y >= it->y + it->h) continue;
    std::string const& action = it->action;
    if (action == "close") {
      if (tasksOpen_) {
        if (tasksDetailOpen_) { tasksDetailOpen_ = false; tasksDetailScroll_ = 0; forceFull_ = true; }
        else { tasksOpen_ = false; forceFull_ = true; }
      }
      else if (metricsOpen_) { metricsOpen_ = false; setStatus("metrics closed"); }
      else if (usageOpen_) { usageOpen_ = false; setStatus("usage closed"); }
      else if (cmdOpen_) { cmdFilter_ = input_.text(); input_.setText(savedInput_); cmdOpen_ = false; }
      else if (settingsOpen_) { settingsOpen_ = false; setStatus("settings closed"); }
      else if (providerOpen_) providerOpen_ = false;
      else if (trajOpen_) trajOpen_ = false;
      else if (sessOpen_) sessOpen_ = false;
      else if (dialog_.active()) { dialog_.close(); if (dialogCb_) dialogCb_(-1); }
      forceFull_ = true;
      return;
    }
    if (action.rfind("page:", 0) == 0) {
      int id = std::atoi(action.c_str() + strlen("page:"));
      if (id == currentPageId()) {
        openPageById(0);
        setStatus("back to conversation");
      } else {
        openPageById(id);
      }
      return;
    }
    if (action.rfind("traj-filter:", 0) == 0) {
      int idx = std::atoi(action.c_str() + strlen("traj-filter:"));
      if (idx >= 0 && idx < 5) {
        trajFilter_ = (agent::TrajFilter)idx;
        rebuildTrajList();
        forceFull_ = true;
      }
      return;
    }
    if (action == "tasks-row") {
      int r = tasksTable_.rowAt(y);
      if (r >= 0) {
        tasksTable_.setSelected(r);
        tasksSel_ = tasksTable_.selected();
        if (tasksDetailOpen_) showTaskDetail();
        forceFull_ = true;
      }
      return;
    }
    if (action.rfind("tasks-hint:", 0) == 0) {
      std::string act = action.substr(strlen("tasks-hint:"));
      if (act == "k kill") killSelectedTask();
      else if (act == "r refresh") { refreshTasks(); forceFull_ = true; setStatus("task list refreshed"); }
      else if (act == "Enter output") showTaskDetail();
      else if (act == "Esc back" && tasksDetailOpen_) { tasksDetailOpen_ = false; forceFull_ = true; }
      else if (act == "Esc close") { tasksOpen_ = false; forceFull_ = true; }
      return;
    }
    if (action == "tasks") { openTasks(); return; }
    if (action == "session-split") return;  // handled by SplitPane drag
    if (action == "metrics") { metricsOpen_ = true; forceFull_ = true; return; }
    if (action == "usage") { usageOpen_ = true; forceFull_ = true; return; }
    if (action == "settings-save") {
      saveSettings();
      forceFull_ = true;
      return;
    }
    if (action.rfind("settings-row:", 0) == 0) {
      settingsForm_.clickRow(std::atoi(action.c_str() + strlen("settings-row:")));
      forceFull_ = true;
      return;
    }
    if (action == "input") break;
  }
  // If no overlay was hit, clicking the input text places the caret there.
  if (metricsOpen_ || usageOpen_ || settingsOpen_ || providerOpen_ ||
      sessOpen_ || trajOpen_ || cmdOpen_ || dialog_.active() || asking() || busy_)
    return;
  PromptLayout const L = promptLayout();
  if (L.compact) return;
  int const promptW = caps_.unicode ? 2 : 2;
  int const textStart = L.x + 3 + promptW;
  int const avail = std::max(1, L.w - (textStart - L.x) - 1);
  int const inputLast = L.padTop + L.inpRows - 1;
  int const inputTop = inputLast - L.inpRows + 1;
  if (y < inputTop || y > inputLast) return;
  std::string const t = input_.text();
  int row = 0, col = 0;
  size_t bestOff = t.size();
  int bestDist = 1 << 30;
  for (size_t i = 0;;) {
    size_t con = 0;
    uint32_t cp = tui::utf8Decode(t.data() + i, t.size() - i, con);
    int w = std::max(1, tui_ww::wcwidth(cp));
    if (col + w > avail) { row++; col = 0; }
    int const ry = std::min(inputLast, inputTop + row);
    int dist = std::abs(ry - y) * 1000 + std::abs((textStart + col) - x);
    if (dist < bestDist) { bestDist = dist; bestOff = i; }
    col += w;
    i += con;
    if (i >= t.size()) break;
  }
  input_.setCursor((int)bestOff);
}

void App::handleEvent(tui::Event const& e) {
  if (e.type == tui::EventType::Mouse && e.mouse.wheel == 0) {
    mouseX_ = e.mouse.x;
    mouseY_ = e.mouse.y;
    if (sessOpen_) {
      double before = sessSplit_.ratio();
      if (sessSplit_.handle(e)) {
        if (sessSplit_.ratio() != before) forceFull_ = true;
        if (e.mouse.release) mouseDown_ = false;
        return;
      }
    }
    if (e.mouse.motion) {
      std::string hint;
      for (auto it = hitZones_.rbegin(); it != hitZones_.rend(); ++it)
        if (mouseX_ >= it->x && mouseX_ < it->x + it->w &&
            mouseY_ >= it->y && mouseY_ < it->y + it->h) {
          hint = it->hint;
          break;
        }
      hoverHint_ = hint;
      return;
    }
    if (e.mouse.press) { mouseDown_ = true; return; }
    if (e.mouse.release && mouseDown_) {
      mouseDown_ = false;
      handleMouseClick(mouseX_, mouseY_);
    }
    return;
  }
  if (e.type == tui::EventType::Paste) {
    // bracketed paste: treat as typed text (POSIX). Windows already delivers
    // paste as individual key events, so nothing arrives here.
    if (sessOpen_ || trajOpen_ || settingsOpen_ || usageOpen_) return;
    if (dialog_.active()) return;
    if (providerOpen_) {
      if (providerEditing_) providerInput_.insertText(e.text);
      return;
    }
    if (busy_ || asking()) return;
    input_.insertText(e.text);
    return;
  }
  if (e.type == tui::EventType::Key) {
    if (e.ch == tui::KeyCtrlC) {
      if (busy_) {
        // First Ctrl+C cancels the in-flight turn; once idle it quits.
        if (cancelFlag_) cancelFlag_->store(true);
        setStatus("cancelling request... (Ctrl+C again when idle to quit)");
      } else {
        running_ = false;
      }
      return;
    }
    if (dialog_.active()) {  // modal popup intercepts everything but Ctrl+C
      dialog_.handle(e);
      int r = -1;
      if (dialog_.takeResult(r)) {
        std::function<void(int)> cb;
        cb.swap(dialogCb_);
        forceFull_ = true;
        if (cb) cb(r);
      }
      return;
    }
    if (providerOpen_) {  // provider setup popup: modal field editor
      auto commit = [&]() {
        if (!providerEditing_) return;
        std::string v = providerInput_.text();
        if (providerSel_ == 0) provBase_ = v;
        else if (providerSel_ == 1) provKey_ = v;
        else provModel_ = v;
        providerEditing_ = false;
      };
      auto startEdit = [&]() {
        providerInput_.setText(providerSel_ == 0 ? provBase_
                           : providerSel_ == 1 ? provKey_ : provModel_);
        providerEditing_ = true;
      };
      if (providerEditing_) {
        if (e.ch == tui::KeyEscape) { providerEditing_ = false; return; }
        if (e.ch == tui::KeyEnter) { commit(); return; }
        if (e.ch == tui::KeyTab) { commit(); providerSel_ = (providerSel_ + 1) % 3; startEdit(); return; }
        if (e.ch == tui::KeyCtrlS) { commit(); saveProvider(); return; }
        providerInput_.handle(e);
        return;
      }
      switch (e.ch) {
        case tui::KeyEscape:
          providerOpen_ = false;
          forceFull_ = true;
          setStatus("服务商设置已取消（/provider 重新打开）");
          return;
        case tui::KeyCtrlS:
          saveProvider();
          return;
        case tui::KeyUp:
          providerSel_ = (providerSel_ + 2) % 3;
          return;
        case tui::KeyDown:
        case tui::KeyTab:
          providerSel_ = (providerSel_ + 1) % 3;
          return;
        case tui::KeyEnter:
          startEdit();
          return;
        default:
          return;  // modal: swallow the rest
      }
    }
    if (tasksOpen_) {
      if (e.ch == tui::KeyEscape) {
        if (tasksDetailOpen_) { tasksDetailOpen_ = false; tasksDetailScroll_ = 0; }
        else tasksOpen_ = false;
        forceFull_ = true;
        return;
      }
      if (e.ch == 'r') {
        refreshTasks();
        forceFull_ = true;
        setStatus("task list refreshed");
        return;
      }
      if (e.ch == 'k') {
        killSelectedTask();
        return;
      }
      if (e.ch == tui::KeyEnter) {
        if (tasksDetailOpen_) { tasksDetailOpen_ = false; forceFull_ = true; }
        else showTaskDetail();
        return;
      }
      if (e.ch == tui::KeyUp || e.ch == tui::KeyDown ||
          e.ch == tui::KeyPageUp || e.ch == tui::KeyPageDown ||
          e.ch == tui::KeyHome || e.ch == tui::KeyEnd) {
        if (tasksDetailOpen_) {
          int vis = std::max(1, rows_ - 7);
          int step = (e.ch == tui::KeyPageUp || e.ch == tui::KeyPageDown) ? vis : 1;
          int d = (e.ch == tui::KeyUp || e.ch == tui::KeyPageUp) ? -step : step;
          if (e.ch == tui::KeyHome) tasksDetailScroll_ = 0;
          else if (e.ch == tui::KeyEnd) tasksDetailScroll_ = tasksDetail_.lineCount();
          else tasksDetailScroll_ += d;
          int maxOff = std::max(0, tasksDetail_.lineCount() - vis);
          tasksDetailScroll_ = std::max(0, std::min(tasksDetailScroll_, maxOff));
        } else {
          int step = (e.ch == tui::KeyPageUp || e.ch == tui::KeyPageDown) ? 8 : 1;
          int d = (e.ch == tui::KeyUp || e.ch == tui::KeyPageUp) ? -step : step;
          int n = std::max(0, (int)tasksIds_.size() - 1);
          int next = std::max(0, std::min(tasksSel_ + d, n));
          tasksSel_ = next;
          tasksTable_.setSelected(next);
        }
        forceFull_ = true;
        return;
      }
      return;  // modal: swallow other keys
    }
    if (sessOpen_) {
      if (sessRenaming_) {
        if (e.ch == tui::KeyEscape) {
          sessRenaming_ = false;
          return;
        }
        if (input_.handle(e)) {
          renameSelectedSession(input_.text());
          input_.clear();
          return;
        }
        return;
      }
      if (e.ch == tui::KeyEscape) {
        closeSessions();
        return;
      }
      if (e.ch == 'n') {
        newSessionNow();
        refreshSessList();
        return;
      }
      if (e.ch == 'r') {
        if (sessVisible_.empty()) return;
        sessRenaming_ = true;
        agent::SessionInfo const& s = sessVisible_[sessList_.selected()];
        input_.setText(s.title);
        return;
      }
      if (e.ch == 'd') {
        if (sessVisible_.empty()) return;
        agent::SessionInfo const& s = sessVisible_[sessList_.selected()];
        std::string name = s.title.empty() ? s.id : s.title;
        openDialog("删除会话", "确定删除会话 “" + name + "” ？\n此操作不可恢复。",
                   {"删除", "取消"},
                   [this, name](int r) {
                     if (r == 0) deleteSelectedSession();
                     else setStatus("已取消: " + name);
                   }, 1);
        return;
      }
      if (e.ch == tui::KeyEnter || e.ch == 'v') {
        switchSession(sessList_.selected());
        return;
      }
      {
        int prevSel = sessList_.selected();
        bool nav = (e.ch == tui::KeyUp || e.ch == tui::KeyDown ||
                    e.ch == tui::KeyPageUp || e.ch == tui::KeyPageDown);
        sessList_.handle(e);
        if (nav && sessList_.selected() != prevSel) sessPreviewIdx_ = -1;  // rebuild next frame
      }
      // PgUp/PgDn scroll the preview pane when the list can't scroll further
      if (e.ch == tui::KeyPageDown && !sessList_.needsScroll()) {
        int vis = rows_ - 6;
        sessPreviewScroll_ += vis;
        int pc = sessPreview_.lineCount();
        if (sessPreviewScroll_ > pc - vis) sessPreviewScroll_ = std::max(0, pc - vis);
      } else if (e.ch == tui::KeyPageUp && !sessList_.needsScroll()) {
        int vis = rows_ - 6;
        sessPreviewScroll_ = std::max(0, sessPreviewScroll_ - vis);
      }
      return;
    }
    if (trajOpen_) {
      if (trajDetail_) {
        if (e.ch == tui::KeyEscape || e.ch == 'v' || e.ch == tui::KeyEnter) {
          trajDetail_ = false;
          trajDetailText_.clear();
        } else if (e.ch == tui::KeyUp) {
          trajDetailScroll_ = std::max(0, trajDetailScroll_ - 1);
        } else if (e.ch == tui::KeyDown) {
          trajDetailScroll_++;
        } else if (e.ch == tui::KeyPageUp) {
          int vis = rows_ - 11;
          trajDetailScroll_ = std::max(0, trajDetailScroll_ - vis);
        } else if (e.ch == tui::KeyPageDown) {
          trajDetailScroll_ += (rows_ - 11);
        } else if (e.ch == tui::KeyHome) {
          trajDetailScroll_ = 0;
        } else if (e.ch == tui::KeyEnd) {
          int vis = rows_ - 11;
          trajDetailScroll_ = std::max(0, trajDetailText_.lineCount() - vis);
        }
        return;
      }
      if (e.ch == tui::KeyEscape) {
        closeTrajectory();
        return;
      }
      if (e.ch >= '1' && e.ch <= '5') {
        trajFilter_ = (agent::TrajFilter)((int)agent::TrajFilter::All + (e.ch - '1'));
        rebuildTrajList();
        return;
      }
      if (e.ch == tui::KeyEnter || e.ch == 'v') {
        if (!trajVisible_.empty()) {
          int idx = trajVisible_[trajList_.selected()];
          agent::TrajEvent const& ev = traj_.at(idx);
          int w = cols_ - 2;
          if (w < 10) w = 10;
          trajDetailText_.setWidth(w);
          trajDetailText_.clear();
          std::string head = "#" + std::to_string(ev.seq) + "  " + fmtClock(ev.time) +
                             "  " + agent::trajKindName(ev.kind);
          if (ev.turn > 0) head += "  turn " + std::to_string(ev.turn);
          if (!ev.model.empty()) head += "  model " + ev.model;
          trajDetailText_.append(head, stBarAccent());
          trajDetailText_.append("", stDim());
          if (ev.kind == agent::TrajKind::ToolCall) {
            trajDetailText_.append("tool: " + ev.toolName + "  callId: " + std::to_string(ev.seq), stDim());
            trajDetailText_.append("arguments:", stDim());
            trajDetailText_.append(ev.toolArgs, stAssistant());
          } else if (ev.kind == agent::TrajKind::ToolResult) {
            trajDetailText_.append("tool: " + ev.toolName, stDim());
            trajDetailText_.append(ev.text, stAssistant());
          } else if (ev.kind == agent::TrajKind::TurnEnd) {
            trajDetailText_.append("rc: " + std::to_string(ev.rc), stDim());
            trajDetailText_.append(ev.text, stAssistant());
          } else if (ev.kind == agent::TrajKind::UserMessage && !ev.source.empty()) {
            trajDetailText_.append("source: " + ev.source, stDim());
            trajDetailText_.append(ev.text, stAssistant());
          } else {
            trajDetailText_.append(ev.text, stAssistant());
          }
          trajDetailScroll_ = 0;
          trajDetail_ = true;
        }
        return;
      }
      trajList_.handle(e);
      return;
    }
    if (e.ch == tui::KeyCtrlS) {
      // The settings page binds Ctrl+S to "save"; the global shortcut below
      // (open settings) must not shadow it — this exact ordering bug made
      // Ctrl+S inside the page reset the form and lose every unsaved edit.
      if (settingsOpen_) {
        saveSettings();
        return;
      }
      if (busy_) {
        setStatus("request in flight; open settings when it finishes");
      } else {
        openSettings();
      }
      return;
    }
    if (e.ch == tui::KeyCtrlT) {
      openTrajectory();
      return;
    }
    if (e.ch == tui::KeyCtrlB) {
      openTasks();
      return;
    }
    if (e.ch == tui::KeyCtrlO) {
      openSessions();
      return;
    }
    if (e.ch == tui::KeyCtrlG) {
      cycleSession(+1);
      return;
    }
    if (e.ch == tui::KeyCtrlU) {
      usageOpen_ = true;
      forceFull_ = true;
      return;
    }
    if (e.ch == tui::KeyCtrlP) {
      if (busy_) {
        setStatus("request in flight; palette available when it finishes");
      } else if (asking()) {
        setStatus("answer the question first");
      } else {
        openCommandPalette();
      }
      return;
    }
    if (metricsOpen_) {
      if (e.ch == tui::KeyEscape) {
        metricsOpen_ = false;
        forceFull_ = true;
        setStatus("metrics closed");
      }
      return;
    }
    if (usageOpen_) {
      if (e.ch == tui::KeyEscape) {
        usageOpen_ = false;
        setStatus("usage closed");
      }
      return;
    }
    if (cmdOpen_) {
      if (e.ch == tui::KeyEscape) {
        cmdFilter_ = input_.text();
        input_.setText(savedInput_);
        cmdOpen_ = false;
        return;
      }
      if (e.ch == tui::KeyEnter) {
        execCommandPalette();
        return;
      }
      if (e.ch == tui::KeyUp) {
        if (cmdSel_ > 0) cmdSel_--;
        return;
      }
      if (e.ch == tui::KeyDown || e.ch == tui::KeyTab) {
        cmdSel_++;
        return;
      }
      input_.handle(e);
      cmdSel_ = 0;  // any edit resets the selection
      return;
    }
    if (settingsOpen_) {
      if (e.ch == tui::KeyEscape) {
        if (settingsForm_.editing()) {
          settingsForm_.cancelEditing();
        } else {
          settingsOpen_ = false;
          setStatus("settings closed (changes discarded)");
        }
        return;
      }
      if (e.ch == tui::KeyCtrlS) {
        saveSettings();
        return;
      }
      settingsForm_.handle(e);
      return;
    }
    if (e.ch == tui::KeyEscape) {
      if (busy_ && cancelFlag_) cancelFlag_->store(true);
      if (convo_.streaming()) { convo_.cancelStream(); }
      input_.setText("");
      return;
    }
    if (e.ch == tui::KeyPageUp) {
      int h = convoHeight();
      int count = convo_.lineCount();
      int cur = scrollAnchor_ >= 0 ? scrollAnchor_ : std::max(0, count - h);
      scrollAnchor_ = std::max(0, cur - h);
      return;
    }
    if (e.ch == tui::KeyPageDown) {
      int h = convoHeight();
      int count = convo_.lineCount();
      int bottom = std::max(0, count - h);
      int cur = scrollAnchor_ >= 0 ? scrollAnchor_ : bottom;
      int next = std::min(bottom, cur + h);
      scrollAnchor_ = next >= bottom ? -1 : next;
      return;
    }
    if (e.ch == tui::KeyEnd) {
      scrollAnchor_ = -1;
      return;
    }
    if (asking()) {
      // The worker thread is parked waiting for an answer: route typing into
      // the input line; Enter delivers the reply, Escape cancels. Replies are
      // keyed to the question id currently on screen.
      if (e.ch == tui::KeyEscape) {
        int id = currentAskId();
        if (id) answerAsk("", id);
        input_.clear();
        return;
      }
      if (input_.handle(e)) {
        std::string ans = input_.text();
        input_.clear();
        agent::TrajEvent te;
        te.kind = agent::TrajKind::UserMessage;
        te.turn = turnNum_;
        te.source = "ask";
        te.text = ans;
        traj_.append(te);
        int id = currentAskId();
        if (id) answerAsk(ans, id);
      }
      return;
    }
    if (busy_) return;  // ignore edits while a turn is running
    if (cmdSuggestActive()) {
      std::string const& tt = input_.text();
      auto sugIdxs = commandMatches(tt.substr(1), true);
      if (!sugIdxs.empty()) {
        if (e.ch == tui::KeyEscape) {
          cmdSug_ = false;
          forceFull_ = true;
          return;
        }
        if (e.ch == tui::KeyTab || e.ch == tui::KeyDown) {
          cmdSugSel_ = (cmdSugSel_ + 1) % (int)sugIdxs.size();
          return;
        }
        if (e.ch == tui::KeyUp) {
          cmdSugSel_ = (cmdSugSel_ + (int)sugIdxs.size() - 1) % (int)sugIdxs.size();
          return;
        }
        if (e.ch == tui::KeyEnter) {
          execSuggest();
          return;
        }
      }
    } else if (cmdArgSuggestActive()) {
      // "/model <prefix>", "/theme <prefix>", "/mode <prefix>": Tab/arrows walk
      // the candidate list; Enter completes (a second Enter submits).
      ArgSug as = argSuggest(input_.text());
      int n = (int)as.cands.size();
      if (n > 0) {
        if (e.ch == tui::KeyEscape) {
          cmdSug_ = false;
          forceFull_ = true;
          return;
        }
        if (e.ch == tui::KeyTab || e.ch == tui::KeyDown) {
          cmdArgSel_ = (cmdArgSel_ + 1) % n;
          return;
        }
        if (e.ch == tui::KeyUp) {
          cmdArgSel_ = (cmdArgSel_ + n - 1) % n;
          return;
        }
        if (e.ch == tui::KeyEnter) {
          if (cmdArgSel_ < 0 || cmdArgSel_ >= n) cmdArgSel_ = 0;
          std::string filled = "/" + as.cmd + " " + as.cands[cmdArgSel_];
          if (input_.text() != filled) {
            input_.setText(filled);
            cmdArgSel_ = 0;
            return;
          }
          // Already exactly the candidate: let Enter submit normally below.
        }
      }
    }
    cmdArgSel_ = 0;  // any plain edit re-derives the arg popup from scratch
    if (input_.handle(e)) {
      std::string t = input_.text();
      input_.clear();
      submit(t);
      return;
    }
    return;
  }
  if (e.type == tui::EventType::Mouse && e.mouse.wheel != 0) {
    if (settingsOpen_) {  // wheel scrolls the field list
      settingsForm_.scroll(e.mouse.wheel > 0 ? -2 : 2);
      return;
    }
    if (tasksOpen_) {
      if (tasksDetailOpen_) {
        int vis = std::max(1, rows_ - 7);
        tasksDetailScroll_ += e.mouse.wheel > 0 ? -3 : 3;
        tasksDetailScroll_ = std::max(0, std::min(tasksDetailScroll_,
                                                  std::max(0, tasksDetail_.lineCount() - vis)));
      } else {
        int step = e.mouse.wheel > 0 ? -1 : 1;
        int n = std::max(0, (int)tasksIds_.size() - 1);
        tasksSel_ = std::max(0, std::min(tasksSel_ + step, n));
        tasksTable_.setSelected(tasksSel_);
      }
      forceFull_ = true;
      return;
    }
    if (providerOpen_ || dialog_.active()) return;  // overlays own the wheel
    if (sessOpen_) {
      tui::Event ke;
      ke.type = tui::EventType::Key;
      ke.ch = e.mouse.wheel > 0 ? tui::KeyUp : tui::KeyDown;
      sessList_.handle(ke);
      return;
    }
    if (trajOpen_) {
      if (trajDetail_) {
        int step = e.mouse.wheel > 0 ? 3 : -3;
        trajDetailScroll_ += step;
        int vis = rows_ - 11;
        if (trajDetailScroll_ > trajDetailText_.lineCount() - vis)
          trajDetailScroll_ = std::max(0, trajDetailText_.lineCount() - vis);
        if (trajDetailScroll_ < 0) trajDetailScroll_ = 0;
      } else {
        tui::Event ke;
        ke.type = tui::EventType::Key;
        ke.ch = e.mouse.wheel > 0 ? tui::KeyUp : tui::KeyDown;
        trajList_.handle(ke);
      }
      return;
    }
    // Position-aware wheel: over the input line it recalls history, over the
    // conversation it scrolls. Uses the event's mouse coordinates (Windows
    // Terminal and SGR mouse both carry them).
    PromptLayout const lay = promptLayout();
    int const inputTop = lay.compact ? lay.padTop : lay.padTop + 1;
    if (!asking() && !busy_ && e.mouse.y >= inputTop && e.mouse.y <= lay.inputLast) {
      input_.historyRecall(e.mouse.wheel > 0 ? 1 : -1);
      return;
    }
    int h = convoHeight();
    int count = convo_.lineCount();
    int bottom = std::max(0, count - h);
    int cur = scrollAnchor_ >= 0 ? scrollAnchor_ : bottom;
    int step = std::max(3, rows_ / 6);
    int next = cur + (e.mouse.wheel > 0 ? -step : step);
    if (next < 0) next = 0;
    if (next > bottom) next = bottom;
    scrollAnchor_ = next >= bottom ? -1 : next;
    return;
  }
  if (busy_) return;
}


void App::openDialog(std::string const& title, std::string const& message,
                     std::vector<std::string> const& buttons,
                     std::function<void(int)> onResult, int defaultBtn) {
  dialog_.open(title, message, buttons, defaultBtn);
  dialogCb_ = std::move(onResult);
  forceFull_ = true;
}

void App::drawModal() {
  if (dialog_.active()) {
    tui::Style canvas = tui::Style::plain().bg(tui::Color::rgb(24, 28, 38));
    tui::Style selSt = tui::Style::plain()
                           .fg(tui::Color::rgb(16, 22, 34))
                           .bg(tui::Color::rgb(122, 162, 247))
                           .attr(tui::AttrBold, true);
    tui::Rect full{0, 0, cols_, rows_};
    dialog_.render(screen_, full, stRule(), stBarAccent(), stAssistant(), canvas, selSt);
    return;
  }
  if (!providerOpen_) return;
  // Provider setup popup: framed box, three labeled field rows, hint line.
  const char* labels[3] = {"base url", "api key", "model"};
  std::string vals[3] = {provBase_, provKey_, provModel_};
  bool masked[3] = {false, true, false};
  int labelW = 9;
  int inner = widthOf("服务商设置") + 2;
  for (int i = 0; i < 3; i++) {
    std::string v = masked[i] && !vals[i].empty() && i != providerSel_
                        ? std::string(vals[i].size() > 24 ? 24 : vals[i].size(), '*')
                        : vals[i];
    inner = std::max(inner, labelW + 2 + widthOf(v));
  }
  const char* hint = "↑↓/Tab 选择  Enter 编辑  Ctrl+S 保存  Esc 取消";
  inner = std::max(inner, widthOf(hint));
  int cap = cols_ - 8;
  if (cap < 24) cap = 24;
  if (inner > cap) inner = cap;
  int boxW = inner + 4;
  int boxH = 9;  // border + title + gap + 3 fields + gap + hint + border
  int bx = (cols_ - boxW) / 2;
  int by = (rows_ - boxH) / 2;
  if (bx < 0) bx = 0;
  if (by < 0) by = 0;
  tui::Style canvas = tui::Style::plain().bg(tui::Color::rgb(24, 28, 38));
  tui::Style valueSt = tui::Style::plain()
                           .fg(tui::Color::rgb(230, 233, 240))
                           .bg(tui::Color::rgb(24, 28, 38));
  tui::Style selRowSt = tui::Style::plain()
                           .fg(tui::Color::rgb(16, 22, 34))
                           .bg(tui::Color::rgb(122, 162, 247))
                           .attr(tui::AttrBold, true);
  tui::Rect box{bx, by, boxW, boxH};
  screen_.fill(box, tui::Cell{0, canvas});
  tui::drawBorder(screen_, box, stRule());
  screen_.putText(bx + 2, by + 1, "服务商设置", stBarAccent());
  for (int i = 0; i < 3; i++) {
    int y = by + 3 + i;
    bool sel = i == providerSel_;
    tui::Style ls = sel ? selRowSt : stDim();
    for (int x = bx + 1; x < bx + boxW - 1; x++) screen_.put(x, y, ' ', sel ? selRowSt : canvas);
    screen_.putText(bx + 2, y, labels[i], ls);
    int vx = bx + 2 + labelW;
    int vw = boxW - (vx - bx) - 2;
    if (vw < 2) continue;
    if (sel && providerEditing_) {
      providerInput_.setBox(tui::Rect{vx, y, vw, 1});
      providerInput_.render(screen_, "", valueSt, sel ? selRowSt : valueSt, stCursor());
    } else {
      std::string v = masked[i] && !(sel && providerEditing_) && !vals[i].empty()
                          ? std::string(vals[i].size() > 24 ? 24 : vals[i].size(), '*')
                          : vals[i];
      screen_.putText(vx, y, clipToWidth(v, vw).c_str(), sel ? selRowSt : valueSt);
    }
  }
  screen_.putText(bx + 2, by + boxH - 2, hint, stDim());
}


void App::openCommandPalette() {
  if (busy_ || asking()) return;
  savedInput_ = input_.text();
  // Pre-fill the filter with the current "/cmd" draft if there is one.
  if (savedInput_.size() > 1 && savedInput_[0] == '/')
    input_.setText(savedInput_.substr(1));
  else
    input_.setText(cmdFilter_);
  cmdSel_ = 0;
  cmdOpen_ = true;
  forceFull_ = true;
}

void App::execCommandPalette() {
  auto idxs = commandMatches(input_.text());
  if (idxs.empty()) return;
  int sel = cmdSel_;
  if (sel < 0) sel = 0;
  if (sel >= (int)idxs.size()) sel = (int)idxs.size() - 1;
  CmdDef const& c = kCommands[idxs[sel]];
  cmdFilter_.clear();
  cmdOpen_ = false;
  input_.setText("/" + std::string(c.name) + (c.needsArg ? " " : ""));
  if (!c.needsArg) {
    submit(input_.text());  // clears the input, starts the turn/command
    input_.setText("");
  }
}

void App::execSuggest() {
  std::string const& t = input_.text();
  if (t.size() < 2 || t[0] != '/') return;
  auto idxs = commandMatches(t.substr(1), true);
  if (idxs.empty()) return;
  if (cmdSugSel_ < 0) cmdSugSel_ = 0;
  if (cmdSugSel_ >= (int)idxs.size()) cmdSugSel_ = (int)idxs.size() - 1;
  CmdDef const& c = kCommands[idxs[cmdSugSel_]];
  std::string full = "/" + std::string(c.name);
  if (c.needsArg) {
    input_.setText(full + " ");  // keep the popup, let the user type the argument
    return;
  }
  submit(full);
  input_.setText("");  // the chat path clears on submit; do it here too
}

void App::renderCommandPalette() {
  tui::platform::hideCursor();
  overlayChrome(" \xE2\x9A\x99 command palette",
                " Ctrl+P  \xC2\xB7  Enter 执行  Esc 关闭");

  // filter line (palette borrows the Input widget; the prompt shows "/")
  int fx = 2;
  screen_.putText(fx, 2, "\xE2\x9D\xAF /", stPrompt());
  fx += 4;
  std::string filt = input_.text();
  screen_.putText(fx, 2, filt.c_str(), stInputText());
  {
    int tx = fx + (int)displayWidth(filt);
    for (int c = tx; c < cols_; c++) screen_.put(c, 2, ' ', stInputText());
    screen_.put(tx, 2, ' ', stCursor());
  }

  auto idxs = commandMatches(filt);
  int listTop = 4;
  int listH = rows_ - 2 - listTop;
  if (listH > 0) {
    std::vector<tui::SuggestRow> rows;
    rows.reserve(idxs.size());
    for (int i : idxs) {
      CmdDef const& c = kCommands[i];
      tui::SuggestRow r;
      r.text = "/" + std::string(c.name);
      r.desc = c.desc;
      r.right = c.key;
      rows.push_back(std::move(r));
    }
    tui::Style selSt = tui::Style::plain()
                           .fg(tui::Color::rgb(16, 22, 34))
                           .bg(tui::Color::rgb(122, 162, 247))
                           .attr(tui::AttrBold, true);
    tui::Style rowSt = tui::Style::plain().bg(tui::Color::rgb(24, 28, 38));
    tui::Style nameSt = rowSt.fg(tui::Color::rgb(169, 177, 214));
    tui::Style descSt = rowSt.fg(tui::Color::rgb(120, 130, 155));
    tui::Style keySt = rowSt.fg(tui::Color::rgb(224, 175, 104));
    tui::drawSuggestRows(screen_, tui::Rect{0, listTop, cols_, listH}, rows,
                         cmdSel_, selSt, rowSt, nameSt, descSt, keySt);
  }

  int fy = rows_ - 1;
  if (fy >= 0) {
    std::string hints = "\xE2\x86\x91\xE2\x86\x93/ \xE2\x87\xA5 select  Enter run  Esc close  ";
    hints += std::to_string(idxs.size()) + " 项   过滤:输入子串(如 \"mo\")";
    tui::drawHintBar(screen_, fy, cols_, hints, sizeTag(), stBarBase());
  }

  drawModal();
  if (currentPageId() == 0) drawToast();
  drawHoverTooltip();
  applyTransitionOverlay();
    renderer_.frame(out_, screen_);
  tui::platform::writeAll(out_.data(), out_.size());
  tui::platform::flush();
}

void App::drawCommandSuggest() {
  std::string const& t = input_.text();
  bool wCmd = cmdSuggestActive();
  ArgSug as;
  bool wArg = false;
  if (!wCmd) {
    as = argSuggest(t);
    wArg = !as.cands.empty() && !cmdOpen_ && !busy_ && !asking();
  }
  bool wants = wCmd || wArg;
  if (!wants) {
    if (cmdSug_) forceFull_ = true;  // popup gone: repaint the covered rows
    cmdSug_ = false;
    return;
  }
  std::vector<int> idxs;
  int total = 0;
  if (wCmd) {
    idxs = commandMatches(t.substr(1), true);
    total = (int)idxs.size();
  } else {
    total = (int)as.cands.size();
  }
  int n = total > 6 ? 6 : total;
  if (n == 0) {
    if (cmdSug_) forceFull_ = true;
    cmdSug_ = false;
    return;
  }
  if (!cmdSug_ || cmdSugRows_ != n) forceFull_ = true;
  cmdSug_ = true;
  cmdSugRows_ = n;
  int& selRef = wCmd ? cmdSugSel_ : cmdArgSel_;
  if (selRef < 0) selRef = 0;
  if (selRef >= total) selRef = total - 1;

  PromptLayout const L = promptLayout();
  int bottom = L.padTop - 1;  // popup sits directly above the prompt card
  int top = bottom - n;
  if (top < 1) { n -= 1 - top; top = 1; }  // shrink if the window is short
  if (n <= 0) { cmdSug_ = false; return; }
  cmdSugRows_ = n;

  std::vector<tui::SuggestRow> rows;
  rows.reserve((size_t)total);
  for (int i = 0; i < total; i++) {
    tui::SuggestRow r;
    if (wCmd) {
      CmdDef const& c = kCommands[idxs[i]];
      r.text = "/" + std::string(c.name);
      r.desc = c.desc;
    } else {
      r.text = as.cands[i];
      if (as.cmd == "model" && as.cands[i] == cfg_.model) r.desc = "current";
    }
    rows.push_back(std::move(r));
  }
  tui::Style selSt = tui::Style::plain()
                         .fg(cBgBase())
                         .bg(cAgent())
                         .attr(tui::AttrBold, true);
  tui::Style rowSt = tui::Style::plain().bg(cBgRaised());
  tui::Style nameSt = rowSt.fg(cTextBase());
  tui::Style descSt = rowSt.fg(cTextMuted());
  tui::drawSuggestRows(screen_, tui::Rect{L.x, top, L.w, n}, rows, selRef,
                       selSt, rowSt, nameSt, descSt, descSt);
}


}  // namespace agent
