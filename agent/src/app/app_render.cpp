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

void App::renderSessions() {
  std::string title = " \xE2\x9C\x85 sessions";
  if (cfg_.sessionDir.empty()) title += "  (no session dir)";
  overlayChrome(title, cfg_.sessionDir.empty() ? "" : " " + cfg_.sessionDir);

  int splitX = cols_ * 2 / 5;  // list occupies the left ~40%
  if (splitX < 24) splitX = cols_ / 2;
  if (splitX > cols_ - 8) splitX = cols_ - 8;

  // left: session list
  tui::Rect box(1, 2, splitX - 2, rows_ - 6);
  tui::Style selSt = tui::Style::plain().fg(tui::Color::rgb(20, 20, 24)).bg(cGold()).attr(tui::AttrBold, true);
  sessList_.render(screen_, box, stAssistant(), selSt);

  // vertical divider
  for (int r = 2; r < rows_ - 2; r++) screen_.put(splitX, r, 0x2502, stRule());

  // right: preview of the selected session
  updateSessPreview();
  if (sessVisible_.empty()) {
    screen_.putText(splitX + 2, 3, "Select a session on the left to preview it.", stDim());
  } else {
    // header + scrollable preview text
    int const pw = std::max(10, cols_ - splitX - 3);
    if (sessPreview_.width() != pw) {
      sessPreview_.setWidth(pw);
      sessPreviewScroll_ = std::max(0, sessPreview_.relayout(sessPreviewScroll_));
    }
    tui::Rect pbox(splitX + 1, 2, cols_ - splitX - 2, rows_ - 4);
    int pc = sessPreview_.lineCount();
    int vis = pbox.h;
    int first = sessPreviewScroll_;
    if (first + vis > pc) first = std::max(0, pc - vis);
    if (first < 0) first = 0;
    for (int rr = 0; rr < vis; rr++) {
      int li = first + rr;
      if (li >= pc) break;
      tui::Style st = sessPreview_.styleAt((size_t)li);
      std::string ln = sessPreview_.line((size_t)li);
      // truncate to pane width
      int w = pbox.w;
      std::string out = truncCols(ln, w);
      screen_.putText(pbox.x, pbox.y + rr, out.c_str(), st);
    }
  }

  // rename prompt line
  int ry = rows_ - 4;
  if (ry >= 2) {
    if (sessRenaming_) {
      std::string prompt = "\xE2\x9C\x8F rename to: ";
      int pcols = (int)prompt.size();
      screen_.putText(1, ry, prompt.c_str(), stPrompt());
      input_.setBox(tui::Rect(1 + pcols, ry, std::max(10, cols_ - 2 - pcols), 1));
      input_.render(screen_, "", stPrompt(), stInputText(), stCursor());
    } else {
      std::string note = "Enter switch  \xC2\xB7  n new  \xC2\xB7  r rename  \xC2\xB7  d delete  \xC2\xB7  Esc close";
      screen_.putText(1, ry, note.c_str(), stDim());
    }
  }

  // footer
  int fy = rows_ - 1;
  if (fy >= 0) {
    std::string hints;
    if (sessRenaming_) {
      hints = "Enter commit  Esc cancel";
    } else {
      hints = "\xE2\x86\x91\xE2\x86\x93 move  ";
      if (sessVisible_.empty()) hints += "n to create";
      else hints += "Enter switch  n new  r rename  d delete  PgUp/PgDn preview scroll";
      hints += "  Esc close";
    }
    tui::drawHintBar(screen_, fy, cols_, hints, sizeTag(), stBarBase());
  }

  tui::platform::hideCursor();
  drawModal();
    applyTransitionOverlay();
    renderer_.frame(out_, screen_);
  tui::platform::writeAll(out_.data(), out_.size());
  tui::platform::flush();
  if (sessRenaming_) {
    char tmp[32];
    int n = snprintf(tmp, sizeof tmp, "\x1b[%d;%dH", input_.cursorScreenY() + 1,
                     input_.cursorScreenX() + 1);
    tui::platform::writeAll(tmp, (size_t)n);
    renderer_.noteCursor(input_.cursorScreenX(), input_.cursorScreenY());
    tui::platform::showCursor();
  }
}

namespace {

// A 12-cell ring around (cx, cy) (radius 2), filled clockwise from the top in
// 4 steps per cell (48 steps total). `pct` is clamped to 0..100. Center text
// is written by the caller onto rows cy-1/cy.
void drawRing(tui::Screen& sc, int cx, int cy, double pct, tui::Style lit,
              tui::Style dim) {
  static std::pair<int, int> const ring[12] = {
      {0, -2}, {1, -2}, {2, -1}, {2, 0}, {2, 1}, {1, 2},
      {0, 2},  {-1, 2}, {-2, 1}, {-2, 0}, {-2, -1}, {-1, -2}};
  static char const* const frac[4] = {"\xE2\x97\x90", "\xE2\x97\x93",
                                      "\xE2\x97\x91", "\xE2\x97\x92"};  // ◐◓◑◒
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  int n = (int)(pct * 48.0 / 100.0 + 0.5);
  if (n > 48) n = 48;
  for (int i = 0; i < 12; i++) {
    int k = n - i * 4;
    if (k > 4) k = 4;
    if (k < 0) k = 0;
    char const* glyph;
    tui::Style st;
    if (k == 0) {
      glyph = "\xC2\xB7";  // ·
      st = dim;
    } else if (k == 4) {
      glyph = "\xE2\x97\x8F";  // ●
      st = lit;
    } else {
      glyph = frac[k - 1];
      st = lit;
    }
    sc.putText(cx + ring[i].first, cy + ring[i].second, glyph, st);
  }
}

}  // namespace

void App::renderUsage() {
  tui::Style dim = tui::Style::plain().fg(tui::Color::index(237));

  std::string title = " \xE2\x97\x88 usage";
  overlayChrome(title, "  Ctrl+U / /usage  \xC2\xB7  Esc close");

  agent::SessionUsage u = agent::snapshotUsage();
  double cost = agent::estimateCostUsd(u, cfg_.costInPerM, cfg_.costOutPerM);
  int cache = agent::cacheHitPct(u);
  double costPct =
      cfg_.costBudgetUsd > 0 ? cost / cfg_.costBudgetUsd * 100.0 : 0.0;

  int cy = 6;
  int cx1 = 12;
  int cx2 = cols_ / 2 + 6;

  auto center = [&](int cx, std::string const& l1, std::string const& l2,
                    tui::Style st1, tui::Style st2) {
    screen_.putText(cx - displayWidth(l1) / 2, cy - 1, l1.c_str(), st1);
    screen_.putText(cx - displayWidth(l2) / 2, cy, l2.c_str(), st2);
  };

  tui::Style costSt = cfg_.costBudgetUsd > 0 && cost >= cfg_.costBudgetUsd
                          ? stError()
                          : stBarAccent();
  drawRing(screen_, cx1, cy, costPct, costSt, dim);
  center(cx1, agent::formatUsd(cost),
         cfg_.costBudgetUsd > 0 ? "成本 / 预算" : "成本 (无预算)", costSt,
         stHeaderDim());

  tui::Style cacheSt = cache < 0 ? stHeaderDim()
                       : cache >= 90 ? stBarBusy()
                       : cache >= 50 ? stBarAccent()
                                     : stError();
  drawRing(screen_, cx2, cy, cache < 0 ? 0.0 : (double)cache, cacheSt, dim);
  center(cx2, cache < 0 ? "--" : std::to_string(cache) + "%", "缓存命中率",
         cacheSt, stHeaderDim());

  // labels under the rings
  std::string costLabel = cfg_.costBudgetUsd > 0
                              ? "  $/M in " + std::to_string(cfg_.costInPerM) +
                                    "  \xC2\xB7  out " +
                                    std::to_string(cfg_.costOutPerM) +
                                    "  \xC2\xB7  budget $" +
                                    std::to_string((long long)cfg_.costBudgetUsd)
                              : "  no budget configured";
  screen_.putText(cx1 - displayWidth(costLabel) / 2, cy + 3, costLabel.c_str(),
                  stDim());
  std::string cacheLabel =
      u.promptTokens > 0
          ? "  " + agent::formatTokens(u.cachedTokens) + " / " +
                agent::formatTokens(u.promptTokens) + " prompt tokens cached"
          : "  no usage reported by the API yet";
  screen_.putText(cx2 - displayWidth(cacheLabel) / 2, cy + 3,
                  cacheLabel.c_str(), stDim());

  // details
  int dy = cy + 6;
  if (dy >= rows_ - 1) dy = 3;
  screen_.putText(1, dy, "  session", stHeader());
  for (int c = 1; c < cols_ - 1; c++) screen_.put(c, dy + 1, 0x2500, stRule());
  auto putRow = [&](int y, std::string const& s, tui::Style st) {
    std::string t = s;
    if (displayWidth(t) > cols_ - 4) {
      while (displayWidth(t) > cols_ - 4) t.pop_back();
    }
    screen_.putText(2, y, t.c_str(), st);
  };
  putRow(dy + 2, agent::formatUsage(u), stAssistant());
  putRow(dy + 4,
         "  输入 " + agent::formatTokens(u.promptTokens) + "  \xC2\xB7  输出 " +
             agent::formatTokens(u.completionTokens) + "  \xC2\xB7  " +
             std::to_string(u.calls) + " 次调用  \xC2\xB7  平均首 token " +
             agent::formatDuration(u.calls > 0 ? u.firstTokenSumMs / u.calls : 0),
         stDim());
  putRow(dy + 5,
         "  估算成本 " + agent::formatUsd(cost) + "  (tokens \xC3\x97 $/M, 可在 /settings 调整)",
         stDim());

  // footer
  int fy = rows_ - 1;
  if (fy >= 0) {
    std::string hints = "Esc / 点击任意处关闭  \xC2\xB7  /settings 调价格/预算";
    tui::drawHintBar(screen_, fy, cols_, hints, sizeTag(), stBarBase());
  }
  hitZones_.push_back({0, 0, cols_, rows_, "close", "点击关闭"});

  tui::platform::hideCursor();
  drawModal();
    applyTransitionOverlay();
    renderer_.frame(out_, screen_);
  tui::platform::writeAll(out_.data(), out_.size());
  tui::platform::flush();
}

void App::renderMetrics() {
  overlayChrome(" \xE2\x9A\xA1 turn metrics", "  /metrics  \xC2\xB7  Esc or click close");

  int const y0 = 4;
  double live = metrics_.liveTps();
  double avg = metrics_.avgTps();
  double peak = metrics_.peakTps();
  char buf[128];
  std::snprintf(buf, sizeof buf, "%.1f tok/s", metrics_.active() && live > 0 ? live : avg);
  screen_.putText(3, y0, buf, stBarAccent());
  screen_.putText(3 + displayWidth(buf) + 2, y0,
                  ("live " + std::to_string((int)live) + "  avg " + std::to_string((int)avg) +
                   "  peak " + std::to_string((int)peak)).c_str(),
                  stDim());

  // 20-second bar chart, one column per second (opencode-token-metrics style).
  auto vals = metrics_.sparkline(20);
  int peakBar = 1;
  for (int v : vals) peakBar = std::max(peakBar, v);
  int const chartTop = y0 + 8;
  int const chartH = 6;
  int const chartW = (int)vals.size();
  for (int i = 0; i < chartW; i++) {
    int h = (int)std::round(vals[i] * chartH / (double)peakBar);
    for (int k = 0; k < h; k++)
      screen_.put(4 + i, chartTop - k, 0x2588,
                  h >= chartH - 1 ? stBarAccent() : stBarBusy());
    if (h == 0) screen_.put(4 + i, chartTop, 0x2591, stDim());
  }
  screen_.putText(4, chartTop + 2, "每秒生成 token（最近 20 秒）", stHeaderDim());

  int dy = chartTop + 4;
  std::istringstream iss(metrics_.detailText());
  std::string line;
  while (dy < rows_ - 2 && std::getline(iss, line))
    screen_.putText(3, dy++, line.c_str(), stAssistant());

  int fy = rows_ - 1;
  if (fy >= 0) {
    std::string hints = "Esc / 点击任意处关闭  \xC2\xB7  Ctrl+U 会话总用量";
    tui::drawHintBar(screen_, fy, cols_, hints, sizeTag(), stBarBase());
  }
  hitZones_.push_back({0, 0, cols_, rows_, "close", "点击关闭"});
  tui::platform::hideCursor();
  drawModal();
    applyTransitionOverlay();
    renderer_.frame(out_, screen_);
  tui::platform::writeAll(out_.data(), out_.size());
  tui::platform::flush();
}


void App::render() {
  frame_++;
  hitZones_.clear();
  // Layout is needed for the frame signature too: home vs. session changes the
  // prompt position entirely and must trigger a clean repaint.
  PromptLayout const L = promptLayout();
  // Structural changes (resize, overlay toggles, input-area height changes)
  // require wiping the whole canvas; steady-state frames rely on the screen
  // diff so unchanged cells emit nothing.
  uint32_t sig = (uint32_t)(sessOpen_ | (trajOpen_ << 1) | (usageOpen_ << 2) |
                             (settingsOpen_ << 3) | (providerOpen_ << 4) | (asking() << 5) |
                            ((uint32_t)L.inpRows << 6) | (cmdOpen_ << 9) |
                            ((uint32_t)L.home << 10) | ((uint32_t)L.compact << 11) |
                            (metricsOpen_ << 12));
  sig = sig * 100003 + (uint32_t)cols_ * 9511 + (uint32_t)rows_;
  // The prompt metadata carries the session title, model and thinking level,
  // so a switch or /model change has to force a full repaint of those cells.
  uint32_t label = 2166136261u;
  for (char ch : curSessTitle_) label = (label ^ (unsigned char)ch) * 16777619u;
  for (char ch : cfg_.model) label = (label ^ (unsigned char)ch) * 16777619u;
  for (char ch : cfg_.thinking) label = (label ^ (unsigned char)ch) * 16777619u;
  sig += label;
  if (sig != lastLayoutSig_) {
    forceFull_ = true;
    lastLayoutSig_ = sig;
  }
  notePageChange();
  if (forceFull_) {
    screen_.clearAll();
    forceFull_ = false;
  }
  // The canvas itself is transparent: cells that carry no glyph keep the
  // terminal's own background instead of a painted slab of theme black. Only
  // the prompt card and raised turn cards paint a background. Filling is
  // diff-aware, so steady-state frames only dirty cells that actually change.
  screen_.fill(screen_.bounds(), tui::Cell{});
  // Signal brand rail is drawn on every page, before any page content.
  if (!L.compact) drawSignalRail(rows_);

  // ---- session browser page (full-screen overlay) --------------------------
  if (sessOpen_) {
    renderSessions();
    return;
  }

  // ---- trajectory page (full-screen overlay) ------------------------------
  if (trajOpen_) {
    renderTrajectory();
    return;
  }

  // ---- usage page (full-screen overlay) ------------------------------------
  if (usageOpen_) {
    renderUsage();
    return;
  }

  // ---- per-turn metrics page -----------------------------------------------
  if (metricsOpen_) {
    renderMetrics();
    return;
  }

  // ---- command palette (full-screen overlay) --------------------------------
  if (cmdOpen_) {
    renderCommandPalette();
    return;
  }

  // ---- settings page (full-screen overlay) ---------------------------------
  if (settingsOpen_) {
    std::string title = " settings";
    std::string fileTag = cfg_.settingsPath.empty() ? " (no settings file)" : " " + cfg_.settingsPath;
    overlayChrome(title, fileTag);

    // One raised card holds the whole form. Spacing/rails come from the Form;
    // the rail/marker uses the agent accent so the selected row reads at a glance.
    int const pad = cols_ < 60 ? 0 : 1;
    tui::Rect card(pad, 2, cols_ - 2 * pad, rows_ - 3);
    tui::Cell bg{};
    bg.st = stCard();
    screen_.fill(card, bg);
    tui::Rect formBox(card.x + 1, card.y + 1, card.w - 2, card.h - 2);
    settingsForm_.render(screen_, formBox, stCardDim(), stCard(), stBarAccent(),
                         tui::Style::plain().fg(cAgent()).attr(tui::AttrBold, true),
                         stCardDim(), stInputText().bg(cBgRaised()), stCursor(),
                         tui::Style::plain().fg(cAgent()).bg(cBgRaised()).attr(tui::AttrBold, true));

    // Mouse: one hit zone per rendered field row. Clicking selects the row
    // and acts (toggle flips, text fields enter inline editing).
    for (auto const& fr : settingsForm_.rowRects())
      hitZones_.push_back({fr.x, fr.y, fr.w, 1,
                           "settings-row:" + std::to_string(fr.index),
                           "点击选择/切换/编辑"});

    // footer hints
    int fy = rows_ - 1;
    if (fy >= 0) {
      std::string hints = "\xE2\x86\x91\xE2\x86\x93 move  Enter edit/toggle  Tab next  Ctrl+S save  Esc close";
      // transient save result (the page has no transcript status bar): keep
      // it visible for ~3s so a bare Ctrl+S clearly answers back.
      if (!settingsFlash_.empty() &&
          std::chrono::steady_clock::now() - settingsFlashAt_ < std::chrono::seconds(3)) {
        hints += "   " + settingsFlash_;
      } else if (!settingsFlash_.empty()) {
        settingsFlash_.clear();
      }
      tui::drawHintBar(screen_, fy, cols_, hints, sizeTag(), stBarBase());
      // Register the full row as "close" first, then overlay the save span:
      // click dispatch checks zones back-to-front, so the save span wins
      // where the two overlap.
      hitZones_.push_back({0, fy, cols_, 1, "close", "点击关闭"});
      size_t const p = hints.find("Ctrl+S save");
      if (p != std::string::npos)
        hitZones_.push_back({(int)p, fy, (int)strlen("Ctrl+S save"), 1,
                             "settings-save", "点击保存设置"});
    }

    tui::platform::hideCursor();
    drawModal();
      applyTransitionOverlay();
    renderer_.frame(out_, screen_);
    tui::platform::writeAll(out_.data(), out_.size());
    tui::platform::flush();
    return;  // keep the terminal cursor hidden; the Form draws its own
  }

  // ---- transcript ---------------------------------------------------------
  // opencode's session view: transcript at the top, prompt card pinned to the
  // bottom (or, on an empty session, wordmark + prompt centered).
  std::string scrollTag;
  std::string usageTag;
  std::string ctxTag;
  std::string status = status_;
  int count = convo_.lineCount();
  {
    agent::SessionUsage su = agent::snapshotUsage();
    if (su.turns > 0 && !L.compact)
      usageTag = "  " + std::to_string(su.turns) + "t " + std::to_string(su.steps) + "s " +
                 agent::formatDuration(su.llmMs) + " " +
                 agent::formatTokens(su.promptTokens + su.completionTokens);
  }
  {
    // Throttled: scanning the whole transcript every frame (and holding
    // msgsMutex_) is wasteful during 60 fps streaming.
    std::lock_guard lk(msgsMutex_);
    auto nowMs = std::chrono::steady_clock::now();
    if (nowMs - lastCtxAt_ >= std::chrono::milliseconds(500)) {
      lastCtxEst_ = agent::estimateMessagesTokens(messages_);
      lastCtxAt_ = nowMs;
    }
    if (!L.compact) ctxTag = " ctx " + agent::formatTokens((int64_t)lastCtxEst_);
  }

  if (!L.home) {
    int const top = L.compact ? 0 : 1;
    int ch = L.compact ? std::max(1, L.padTop) : std::max(1, L.padTop - top - 1);
    tui::Rect convoBox(L.x, top, L.w, ch);
    int first = count - ch;
    if (scrollAnchor_ >= 0) first = scrollAnchor_;
    int bottom = count - ch;
    if (first > bottom) first = bottom;
    if (first < 0) first = 0;
    if (scrollAnchor_ >= 0)
      scrollTag = " \xE2\x86\x91" + std::to_string(count - ch - first) + " ";
    drawTextView(screen_, convoBox, convo_, first, stAssistant());
  } else {
    drawHomeLogo(L.x, L.w, L.homeLogoY + 3);
  }

  // ---- prompt card --------------------------------------------------------
  bool const uni = caps_.unicode;
  std::string thinkTag =
      cfg_.thinking == "auto" ? std::string() : " [think:" + cfg_.thinking + "]";
  std::string askText;
  if (asking()) askText = currentAsk();

  int const railX = L.x;
  int const textX = L.compact ? L.x + 2 : L.x + 3;
  int textW = L.w - (textX - L.x) - (L.compact ? 1 : 2);
  if (textW < 2) textW = 2;
  // Input renders bottom-aligned: box_.y is the last visible row, so the card
  // grows upward from the metadata row as the wrapped text needs more lines.
  int const inputLast = L.padTop + L.inpRows - 1;
  input_.setBox(tui::Rect(textX, inputLast, textW, L.inpRows));
  if (!L.compact)
    hitZones_.push_back({textX, inputLast - L.inpRows + 1, textW, L.inpRows,
                         "input", "点击定位输入光标"});

  // The prompt's hint line: the pending question wins, then opencode's
  // placeholder. Shared by both layouts so the compact terminal is not left
  // with an empty rail.
  std::string placeholder;
  if (asking())
    placeholder = trimDisplay(askText, textW);
  else if (input_.text().empty())
    placeholder = uni ? "Ask anything\xE2\x80\xA6" : "Ask anything...";

  if (L.compact) {
    for (int r = 0; r < L.inpRows; r++) {
      int y = L.padTop + r;
      tui::Cell cell;
      cell.st = tui::Style::plain().bg(cBgPrompt());
      screen_.fill(tui::Rect(0, y, cols_, 1), cell);
      screen_.put(0, y, uni ? 0x2503 : '|', stRailPrompt());
    }
    std::string s = status.empty() ? std::string() : status;
    if (!s.empty() && L.padTop > 0) {
      s = trimDisplay(s + scrollTag, cols_ - 1);
      screen_.putText(1, L.padTop - 1, s.c_str(), stDim());
    }
    input_.render(screen_, "", stPromptCard(), stInputText().bg(cBgPrompt()),
                  tui::Style::plain().fg(cBgPrompt()).bg(cTextBase()),
                  placeholder.c_str(), stPromptDim());
    drawCommandSuggest();
  } else {
    // Card body: padding row through metadata row share one background.
    for (int y = L.padTop; y <= L.metaY && y < rows_; y++) {
      tui::Cell cell;
      cell.st = tui::Style::plain().bg(cBgPrompt());
      screen_.fill(tui::Rect(L.x, y, L.w, 1), cell);
      screen_.put(railX, y, uni ? 0x2503 : '|', stRailPrompt());
    }
    // Signal console rule: one horizontal line separates the transcript from
    // the input. It is the only "border" in this language — no box corners.
    if (L.capY >= 0 && L.capY < rows_) {
      tui::Style ruleSt = tui::Style::plain().fg(cAgent());
      for (int c = L.x; c < L.x + L.w && c < cols_; c++)
        screen_.put(c, L.capY, uni ? 0x2501 : '-', ruleSt);  // ━
    }
    // Input, with the Signal "▸" send marker as the prompt glyph.
    input_.render(screen_, uni ? "\xE2\x96\xB8 " : "> ", stPromptCard(), stInputText().bg(cBgPrompt()),
                  tui::Style::plain().fg(cBgPrompt()).bg(cTextBase()),
                  placeholder.c_str(), stPromptDim());

    // Metadata row, aligned with the input text: "Build · model provider".
    int mx = textX;
    int room = L.x + L.w - 2 - mx;
    auto seg = [&](std::string const& s, tui::Style st) {
      if (room <= 0 || s.empty()) return;
      std::string t = trimDisplay(s, room);
      screen_.putText(mx, L.metaY, t.c_str(), st);
      mx += displayWidth(t);
      room -= displayWidth(t);
    };
    seg("\xE2\x96\x8C ember", tui::Style::plain().fg(cAgent()).bg(cBgPrompt()).attr(tui::AttrBold, true));
    seg(" \xC2\xB7 ", stPromptDim());
    seg(cfg_.model, stPromptCard());
    // Per-turn live HUD (tok/s, tokens, tools, next plan) takes priority over
    // static chrome: drop the provider label and think tag while it is shown.
    std::string hud = metrics_.hudLine(std::max(0, room - 2));
    std::string prov = providerLabel();
    if (!prov.empty() && hud.empty()) seg(" " + prov, stPromptDim());
    if (!thinkTag.empty() && (hud.empty() || room > 70))
      seg(thinkTag, tui::Style::plain().fg(cInfo()).bg(cBgPrompt()).attr(tui::AttrBold, true));
    if (cfg_.jsonMode) seg(" [json]", stPromptDim());
    if (!hud.empty()) {
      int const hudX = mx + 2;
      seg("  ", stPromptDim());
      int const hudW = displayWidth(hud);
      seg(hud, tui::Style::plain().fg(cGold()).bg(cBgPrompt()).attr(tui::AttrBold, true));
      if (!L.compact && hudW > 0)
        hitZones_.push_back({hudX, L.metaY, hudW, 1, "metrics", "点击查看本轮指标"});
    }
    seg(ctxTag, stPromptDim());

    // Signal has no bottom card edge: the metadata row and footer below the
    // input simply sit on the canvas, separated by spacing instead of a line.

    // Footer: location or transient status on the left, build tag on the right.
    if (L.footerY >= 0 && L.footerY < rows_) {
      std::string left = status;
      if (left.empty() && !hoverHint_.empty()) left = hoverHint_;
      if (left.empty() && busy_) {
        std::string glyph;
        if (!cfg_.animations) glyph = "●";
        else if (uni) {
          static char const* frames[] = {"\xE2\xA0\x8B", "\xE2\xA0\x99", "\xE2\xA0\xB9",
                                         "\xE2\xA0\xB8", "\xE2\xA0\xBC", "\xE2\xA0\xB4",
                                         "\xE2\xA0\xA6", "\xE2\xA0\xA7"};
          glyph = frames[frame_ % 8];
        } else {
          static char const* ascii = "|/-\\";
          glyph = std::string(1, ascii[frame_ % 4]);
        }
        left = glyph + " working \xC2\xB7 Esc \xE4\xB8\xAD\xE6\x96\xAD";
      }
      if (left.empty())
        left = asking() ? std::string("Enter answer \xC2\xB7 Esc cancel") : cwdLabel();
      left += scrollTag + usageTag;
      int const rightW = (int)displayWidth(buildTag());
      int maxLeft = L.w - rightW - 2;
      if (maxLeft < 4) maxLeft = 4;
      std::string leftVis = trimDisplay(left, maxLeft);
      screen_.putText(L.x, L.footerY, leftVis.c_str(), stDim());
      if (!L.compact)
        hitZones_.push_back({L.x, L.footerY, displayWidth(leftVis), 1,
                             "usage", "点击查看会话用量"});
      if (rightW + 1 < L.w) {
        screen_.putText(L.x + L.w - rightW, L.footerY, buildTag().c_str(), stDim());
        if (!L.compact)
          hitZones_.push_back({L.x + L.w - rightW, L.footerY, rightW, 1,
                               "metrics", "点击查看本轮指标"});
      }
    }
    drawCommandSuggest();
  }


  tui::platform::hideCursor();
  drawModal();
    applyTransitionOverlay();
    renderer_.frame(out_, screen_);
  tui::platform::writeAll(out_.data(), out_.size());
  tui::platform::flush();
  // Park the terminal cursor on the input line, then reveal it. Painting a
  // frame jumps the cursor across every dirty row, so it must stay hidden
  // until the frame is complete or the block cursor visibly runs up/down the
  // window on every redraw.
  {
    char tmp[32];
    int n = snprintf(tmp, sizeof tmp, "\x1b[%d;%dH", input_.cursorScreenY() + 1,
                     input_.cursorScreenX() + 1);
    tui::platform::writeAll(tmp, (size_t)n);
    renderer_.noteCursor(input_.cursorScreenX(), input_.cursorScreenY());
  }
  tui::platform::showCursor();
}

// ---------------------------------------------------------------------------
// --serve: headless NDJSON stdio loop.
//
// Commands (stdin, one JSON per line):
//   {"type":"prompt","text":"..."}    start a turn
//   {"type":"answer","text":"..."}    answer a pending "ask" event
//   {"type":"command","text":"/x .."} run a slash command, reply via "notice"
//   {"type":"set","key":K,"value":V}  K = thinking|model|mode|workspace|json
//   {"type":"state"}                  re-emit the shell state
//   {"type":"models"}                 model picker list
//   {"type":"sessions"}               session list (also refreshes it)
//   {"type":"session","id":"..."}     switch to a session, then state + history
//   {"type":"history"}                replay of the live conversation
//   {"type":"new_session"}            /new, then sessions + state
//   {"type":"workspaces"}             registered workspace roots + active index
//   {"type":"commands"}               the TUI's own kCommands table
//   {"type":"usage"}                  re-emit the usage event
//   {"type":"compact"}                /compact
//   {"type":"clear"}                  /clear, then {"type":"clear"}
//   {"type":"shutdown"}               leave the loop
//
// "command" carries any slash command; the three that open TUI popups in the
// terminal (/sessions, /usage, /model) answer with the matching list event
// here, because a popup has nothing to draw into.
//
// Events (stdout, one JSON per line): ready / state / delta / reasoning /
// tool_call / tool_result / ask / models / model_list / sessions / history /
// workspaces / commands / notice / background / error / turn_end / usage / clear.
// The turn machinery, session persistence, trajectory and tool registry are
// exactly the TUI's; only the presentation differs (drainEvents serializes
// instead of drawing).
// ---------------------------------------------------------------------------


}  // namespace agent
