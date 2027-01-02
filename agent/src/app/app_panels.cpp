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

void App::openSettings() {
  std::vector<tui::Field> fs = buildSettingsFields(cfg_, tools_);
  // Locate group headers by field tag, not by hard-coded offsets: the field
  // list has grown several times and fixed indexes silently went stale
  // (mode/thinking/budget all landed under the wrong header).
  auto tagAt = [&](std::string const& t) {
    for (size_t i = 0; i < fs.size(); i++)
      if (fs[i].tag == t) return (int)i;
    return -1;
  };
  std::string firstTool = tools_.names().empty() ? std::string() : tools_.names()[0];
  int const behavior = tagAt("workspace_guard");
  int const limits = tagAt("tool_result_cap");
  int const output = tagAt("json_mode");
  int const toolsAt = firstTool.empty() ? -1 : tagAt("tool:" + firstTool);
  settingsForm_.setFields(std::move(fs));
  auto group = [&](char const* name, int at) {
    if (at >= 0) settingsForm_.setGroup(name, (size_t)at, 1);
  };
  group("connection", 0);  // first field, always present
  group("behavior", behavior);
  group("limits", limits);
  group("output", output);
  group("tools", toolsAt);
  settingsOpen_ = true;
  forceFull_ = true;  // full repaint on open so no cell from the old page survives
  setStatus("settings: \xE2\x86\x91\xE2\x86\x93 move, Enter edit/toggle, Ctrl+S save, Esc close");
}

void App::saveSettings() {
  settingsForm_.commitEditing();
  std::vector<tui::Field> fields = settingsForm_.fieldsSnapshot();
  applySettingsFields(cfg_, fields, tools_);
  applyTheme(cfg_.theme, cfg_.themeOverride);
  // reconnect the client if base url or key changed
  if (!client_.configure(cfg_.baseUrl, cfg_.apiKey)) {
    settingsFlash_ = "\xE2\x9C\x97 invalid credentials";
    settingsFlashAt_ = std::chrono::steady_clock::now();
    setStatus("warning: client credentials no longer valid");
    return;
  }
  if (!cfg_.settingsPath.empty()) {
    if (saveSettingsFile(cfg_.settingsPath, cfg_)) {
      settingsFlash_ = "\xE2\x9C\x93 settings saved";
      settingsFlashAt_ = std::chrono::steady_clock::now();
      setStatus("settings saved to " + cfg_.settingsPath);
    } else {
      settingsFlash_ = "\xE2\x9C\x97 failed to write settings";
      settingsFlashAt_ = std::chrono::steady_clock::now();
      setStatus("failed to write " + cfg_.settingsPath);
    }
  } else {
    settingsFlash_ = "\xE2\x9C\x93 applied (no settings file)";
    settingsFlashAt_ = std::chrono::steady_clock::now();
    setStatus("settings applied for this session (no settings file configured)");
  }
}

void App::openProvider() {
  provBase_ = cfg_.baseUrl;
  provKey_ = cfg_.apiKey;
  provModel_ = cfg_.model;
  providerSel_ = 0;
  providerEditing_ = false;
  providerOpen_ = true;
  forceFull_ = true;
  setStatus("服务商设置: ↑↓/Tab 选择 · Enter 编辑 · Ctrl+S 保存 · Esc 取消");
}

void App::saveProvider() {
  if (busy_) { setStatus("request in flight; save when the turn finishes"); return; }
  std::string base = trimStr(provBase_);
  if (base.empty()) { setStatus("base url 不能为空"); return; }
  provBase_ = base;
  cfg_.baseUrl = base;
  cfg_.defaultBaseUrl = base;  // the popup always edits the default connection
  std::string key = trimStr(provKey_);
  if (key != cfg_.apiKey) {
    cfg_.apiKey = key;
    cfg_.defaultApiKey = key;
    cfg_.apiKeyEnv.clear();  // a literal key now wins over any env var
  } else {
    cfg_.defaultApiKey = key;
  }
  std::string model = trimStr(provModel_);
  if (!model.empty()) {
    cfg_.model = model;
    bool known = false;
    for (auto const& m : cfg_.models)
      if (m == model) { known = true; break; }
    if (!known) cfg_.models.push_back(model);  // keep /model list in sync
  }
  providerOpen_ = false;
  providerEditing_ = false;
  forceFull_ = true;
  if (!client_.configure(cfg_.baseUrl, cfg_.apiKey))
    setStatus("warning: client credentials no longer valid");
  else if (!cfg_.settingsPath.empty()) {
    if (saveSettingsFile(cfg_.settingsPath, cfg_))
      setStatus("服务商已保存: " + cfg_.baseUrl + " · " + cfg_.model);
    else
      setStatus("failed to write " + cfg_.settingsPath);
  } else {
    setStatus("服务商已应用（本会话，无 settings 文件）: " + cfg_.model);
  }
}

void App::openTrajectory() {
  if (settingsOpen_) return;
  rebuildTrajList();
  trajOpen_ = true;
  forceFull_ = true;
  trajDetail_ = false;
  trajDetailText_.clear();
  setStatus("trajectory: " + (traj_.path().empty() ? "in-memory (no --trace file)" : traj_.path()));
}

void App::closeTrajectory() {
  trajOpen_ = false;
  trajDetail_ = false;
  trajDetailText_.clear();
  setStatus("");
}

void App::rebuildTrajList() {
  trajVisible_.clear();
  for (size_t i = 0; i < traj_.size(); i++) {
    if (agent::trajFilterMatch(trajFilter_, traj_.at(i).kind)) trajVisible_.push_back((int)i);
  }
  int prevSel = trajList_.selected();
  int prevCount = trajList_.count();
  bool atTail = prevSel < 0 || prevSel >= prevCount - 1;

  std::vector<std::string> items;
  std::vector<tui::Style> styles;
  items.reserve(trajVisible_.size());
  styles.reserve(trajVisible_.size());
  int width = std::max(10, cols_ - 2);
  for (int idx : trajVisible_) {
    agent::TrajEvent const& ev = traj_.at(idx);
    std::string line = "#" + std::to_string(ev.seq) + " " + agent::trajKindIcon(ev.kind) + " ";
    switch (ev.kind) {
      case agent::TrajKind::TurnStart:
        line += "turn " + std::to_string(ev.turn);
        if (!ev.model.empty()) line += "  model " + ev.model;
        break;
      case agent::TrajKind::TurnEnd:
        line += "turn " + std::to_string(ev.turn) + " end  rc=" + std::to_string(ev.rc);
        break;
      case agent::TrajKind::UserMessage:
        line += "user";
        if (!ev.source.empty() && ev.source != "prompt") line += "[" + ev.source + "]";
        line += ": " + ev.text;
        break;
      case agent::TrajKind::Reasoning:
        line += "think: " + ev.text;
        break;
      case agent::TrajKind::Assistant:
        line += ev.text;
        break;
      case agent::TrajKind::ToolCall:
        line += ev.toolName + " " + excerpt(ev.toolArgs, 60);
        break;
      case agent::TrajKind::ToolResult:
        line += ev.toolName + "  " + excerpt(ev.text, 120);
        break;
      case agent::TrajKind::ContextNote:
        line += "context: " + excerpt(ev.text, 120);
        break;
      case agent::TrajKind::Error:
        line += ev.text;
        break;
    }
    std::replace(line.begin(), line.end(), '\n', ' ');
    items.push_back(truncCols(line, width));
    styles.push_back(trajStyleOf(ev.kind));
  }
  int sel = prevSel;
  if (atTail || sel >= (int)items.size()) sel = (int)items.size() - 1;
  if (sel < 0) sel = 0;
  trajList_.setItems(std::move(items));
  trajList_.setItemStyles(std::move(styles));
  trajList_.setSelected(sel);
}

void App::renderTrajectory() {
  // header
  std::string title = " \xE2\xA7\x89 trajectory";
  screen_.putText(0, 0, title.c_str(), stHeader());
  if (traj_.isOpen()) {
    screen_.putText((int)title.size(), 0, (" " + traj_.path()).c_str(), stHeaderDim());
  }
  tui::drawRule(screen_, 1, cols_, stRule());

  // filter row
  int fx = 1;
  for (int i = 0; i < 5; i++) {
    agent::TrajFilter f = (agent::TrajFilter)i;
    bool active = f == trajFilter_;
    std::string tag = std::to_string(i + 1);
    std::string open = active ? "[" : " ";
    std::string close = active ? "] " : "  ";
    std::string label = agent::trajFilterName(f);
    if (i > 0) {
      screen_.putText(fx, 2, "  ", stDim());
      fx += 2;
    }
    screen_.putText(fx, 2, open.c_str(), stDim());
    fx += (int)open.size();
    screen_.putText(fx, 2, tag.c_str(), active ? stBarAccent() : stDim());
    fx += (int)tag.size();
    screen_.putText(fx, 2, close.c_str(), stDim());
    fx += (int)close.size();
    screen_.putText(fx, 2, label.c_str(), active ? stBarAccent() : stDim());
    fx += (int)label.size();
  }
  // stats
  char stats[64];
  snprintf(stats, sizeof stats, "%d shown / %zu events", (int)trajVisible_.size(), traj_.size());
  screen_.putText(cols_ - (int)strlen(stats) - 1, 2, stats, stDim());

  // body
  if (trajDetail_) {
    int const dw = std::max(10, cols_ - 2);
    if (trajDetailText_.width() != dw) {
      trajDetailText_.setWidth(dw);
      trajDetailScroll_ = trajDetailText_.relayout(trajDetailScroll_);
    }
    tui::Rect box(1, 3, cols_ - 2, rows_ - 6);
    drawTextView(screen_, box, trajDetailText_, trajDetailScroll_, stAssistant());
  } else {
    tui::Rect box(1, 3, cols_ - 2, rows_ - 6);
    tui::Style selSt = tui::Style::plain().fg(tui::Color::rgb(20, 20, 24)).bg(cGold()).attr(tui::AttrBold, true);
    trajList_.render(screen_, box, stAssistant(), selSt);
  }

  // footer
  int fy = rows_ - 1;
  if (fy >= 0) {
    std::string hints = trajDetail_
                            ? "\xE2\x86\x91\xE2\x86\x93/PgUp/PgDn scroll  Esc back  Home/End top/bottom"
                            : "1-5 filter  \xE2\x86\x91\xE2\x86\x93 move  Enter detail  Esc close";
    tui::drawHintBar(screen_, fy, cols_, hints, sizeTag(), stBarBase());
  }

  tui::platform::hideCursor();
  drawModal();
    applyTransitionOverlay();
    renderer_.frame(out_, screen_);
  tui::platform::writeAll(out_.data(), out_.size());
  tui::platform::flush();
}

// ---- multi-session browser ------------------------------------------------


}  // namespace agent
