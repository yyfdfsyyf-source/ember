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

void App::resize(int cols, int rows) {
  // Only the width decides where lines break, so a height-only drag (the
  // common one) costs nothing. Relayout re-wraps the whole transcript.
  bool const widthChanged = cols != cols_;
  cols_ = cols;
  rows_ = rows;
  screen_.resize(cols, rows);
  screen_.reset();
  // Transcript and prompt share the same content column (opencode pads the
  // session body by 2 columns, 1 on narrow terminals).
  int pad = cols_ < 44 ? 1 : 2;
  convo_.setWidth(std::max(10, cols - 2 * pad));
  if (widthChanged) scrollAnchor_ = convo_.relayout(scrollAnchor_);
  forceFull_ = true;
}

int App::convoHeight() const { return promptLayout().convoH; }

std::string App::sizeTag() const {
  char b[24];
  snprintf(b, sizeof b, "%dx%d", cols_, rows_);
  return b;
}

// The frame's foot and the small-terminal status bar both end with this, so a
// screenshot of any screen identifies both the build and the terminal size.
std::string App::buildTag() const {
  return std::string("v") + kVersion + " " + sizeTag();
}

// opencode's prompt footer shows the working directory (with ~ for the home
// dir); Windows separators are normalized so the label reads like a path.
std::string App::cwdLabel() const {
  std::error_code ec;
  std::string s = std::filesystem::current_path(ec).string();
  if (ec || s.empty()) s = ".";
  auto env = [](char const* n) {
    char const* v = std::getenv(n);
    return v ? std::string(v) : std::string();
  };
  std::string home = env("USERPROFILE");
  if (home.empty()) home = env("HOME");
  if (!home.empty()) {
    bool prefix = s.size() >= home.size();
    for (size_t i = 0; prefix && i < home.size(); i++)
      if (std::tolower((unsigned char)s[i]) != std::tolower((unsigned char)home[i])) prefix = false;
    // Only a real path boundary shortens to "~": C:\Users\bo must not turn
    // C:\Users\bob into "~b".
    if (prefix && s.size() > home.size() && s[home.size()] != '\\' && s[home.size()] != '/')
      prefix = false;
    if (prefix) s = "~" + s.substr(home.size());
  }
  for (auto& ch : s)
    if (ch == '\\') ch = '/';
  return s.empty() ? std::string(".") : s;
}

// Provider name for the prompt metadata row: the group that owns the current
// model, else the host of the configured endpoint.
std::string App::providerLabel() const {
  for (auto const& g : cfg_.groups)
    for (auto const& m : g.models)
      if (m == cfg_.model) return g.provider;
  std::string s = cfg_.baseUrl;
  auto scheme = s.find("://");
  if (scheme != std::string::npos) s = s.substr(scheme + 3);
  auto slash = s.find('/');
  if (slash != std::string::npos) s = s.substr(0, slash);
  return s;
}

// Geometry of the opencode-style prompt card. Everything is derived from the
// bottom edge so the footer, cap, metadata and input stay glued together no
// matter how many rows the input grows to.
App::PromptLayout App::promptLayout() const {
  PromptLayout L;
  L.home = convo_.lineCount() == 0 && rows_ >= 12 && cols_ >= 24;
  L.compact = rows_ < 9 || cols_ < 24;
  // Measure the input's soft-wrapped height at the width it will actually get.
  // Computing geometry first avoids the chicken-and-egg of "height needs width,
  // width needs layout": both are pure functions of cols_ and compact here.
  int const gx = L.compact ? 0 : 2;
  int const gw = std::max(8, cols_ - gx);
  int const gtextX = gx + (L.compact ? 2 : 3);
  int const gtextW = std::max(2, gw - (gtextX - gx) - (L.compact ? 1 : 2));
  int inpRows = asking() ? 1 : input_.rowCount(gtextW);
  if (inpRows < 1) inpRows = 1;
  int maxInp = std::max(1, std::min(12, (rows_ - 4) / 2));
  if (inpRows > maxInp) inpRows = maxInp;
  L.inpRows = inpRows;

  if (L.compact) {
    L.home = false;
    L.x = 0;
    L.w = cols_;
    int h = std::min(inpRows, std::max(1, rows_ - 1));
    L.inpRows = h;
    L.padTop = rows_ - h;  // first input row (no padding row)
    L.inputLast = L.padTop + h - 1;
    L.convoH = std::max(1, L.padTop);
    return L;
  }

  // ---- Ember Signal Console layout ----------------------------------------
  // Own geometry, deliberately unlike the opencode card: a 2-column brand
  // rail on the left, and a full-width console input pinned to the bottom by a
  // single horizontal rule. The transcript gets everything above the rule.
  int const railW = 2;
  int const contentX = railW;
  int const contentW = std::max(8, cols_ - railW);

  auto placeFromBottom = [&]() {
    // footer (1) + meta (1) + input rows; a rule sits just above the input.
    L.footerY = rows_ - 1;
    L.metaY = L.footerY - 1;
    L.inputLast = L.metaY - 1;
    L.padTop = L.inputLast - L.inpRows;  // first input row
    L.capY = L.padTop - 1;                 // the rule row
  };
  if (L.home) {
    // Home puts the wordmark near the top of the content area; the console stays
    // pinned to the bottom so both views share one input geometry.
    int logoH = 6;  // wordmark (4) + rule (1) + subtitle (1)
    L.footerY = rows_ - 1;
    L.metaY = L.footerY - 1;
    L.inputLast = L.metaY - 1;
    L.padTop = L.inputLast - L.inpRows;
    L.capY = L.padTop - 1;
    L.homeLogoY = std::min(std::max(2, L.padTop - logoH - 1), rows_ - logoH);
  } else {
    placeFromBottom();
    while (L.padTop < 1 && L.inpRows > 1) {
      L.inpRows--;
      placeFromBottom();
    }
    if (L.padTop < 0) L.padTop = 0;
  }
  L.x = contentX;
  L.w = contentW;
  int const top = 1;
  int h = L.capY - top;
  if (h < 1) h = 1;
  L.convoH = h;
  return L;
}

// Ember Signal wordmark: the five letters E M B E R drawn as 4-row block
// glyphs (█/▀/▄). Each letter is split down the middle: the left half is the
// primary green, the right half the info blue — the two-hue brand signature.
// On a narrow screen we fall back to a compact "▍Ember" text mark.
void App::drawHomeLogo(int x, int w, int lastY) {
  // Each glyph: 7 columns wide, 4 rows tall. '#' = full block, '^' = upper
  // half, 'v' = lower half, ' ' = empty. Left half (cols 0..2) primary,
  // right half (cols 3..6) info.
  static char const* kGlyphs[][4] = {
      {  // E
        "^^^^^^^",
        "###    ",
        "#####  ",
        "###  ###",
      },
      {  // M
        "##   ##",
        "#######",
        "## # ##",
        "##   ##",
      },
      {  // B
        "###### ",
        "##   ##",
        "#####  ",
        "##   ##",
      },
      {  // E
        "^^^^^^^",
        "###    ",
        "#####  ",
        "###  ###",
      },
      {  // R
        "###### ",
        "##   ##",
        "#####  ",
        "##   ##",
      },
  };
  int const glyphW = 7, glyphH = 4, gap = 1;
  int const logoW = 5 * glyphW + 4 * gap;  // 39 columns
  if (w < logoW || lastY < glyphH) {
    // Compact fallback: a primary-colored ▌ bar + "Ember" in text.
    if (lastY >= 1 && w >= 6) {
      tui::Style mark = tui::Style::plain().fg(cAgent()).attr(tui::AttrBold, true);
      int sx = x + std::max(0, (w - 6) / 2);
      screen_.put(sx, lastY - 1, 0x258D, mark);  // ▌
      screen_.putText(sx + 1, lastY - 1, "Ember", tui::Style::plain().fg(cTextBase()).attr(tui::AttrBold, true));
    }
    return;
  }
  int x0 = x + (w - logoW) / 2;
  if (x0 < x) x0 = x;
  tui::Color green = cAgent();
  tui::Color blue = cInfo();
  for (int g = 0; g < 5; g++) {
    for (int r = 0; r < glyphH; r++) {
      int py = lastY - (glyphH - 1) + r;
      char const* row = kGlyphs[g][r];
      for (int c = 0; c < glyphW; c++) {
        char ch = row[c];
        if (ch == ' ') continue;
        uint32_t out = ch == '^' ? 0x2580 : ch == 'v' ? 0x2584 : 0x2588;  // ▀ ▄ █
        tui::Color col = c < 3 ? green : blue;
        tui::Style st = tui::Style::plain().fg(col).attr(tui::AttrBold, true);
        screen_.put(x0 + g * (glyphW + gap) + c, py, out, st);
      }
    }
  }
  // Brand baseline: a thin rule and a one-line subtitle under the wordmark.
  int ry = lastY + 1;
  if (ry < screen_.rows()) {
    int rx = x0, rw = logoW;
    for (int i = 0; i < rw; i++) screen_.put(rx + i, ry, 0x2500, stRule());  // ─
    std::string sub = " ember \xC2\xB7 signal ";
    int subx = rx + (rw - tui::utf8Width(sub)) / 2;
    if (subx >= 0 && ry + 1 < screen_.rows())
      screen_.putText(subx, ry + 1, sub.c_str(), tui::Style::plain().fg(cTextMuted()));
  }
}

// The Signal brand rail: a 2-column vertical strip on the far left that is
// present on every page. It carries a green top block, a blue info dot, and
// a thin vertical line down the middle — a fixed anchor so the UI reads as one
// instrument panel rather than a stack of floating cards.
void App::drawSignalRail(int rows) {
  if (rows <= 0) return;
  tui::Style primarySt = tui::Style::plain().fg(cAgent()).attr(tui::AttrBold, true);
  tui::Style infoSt = tui::Style::plain().fg(cInfo());
  tui::Style lineSt = tui::Style::plain().fg(cTextMuted());
  // Column 0: solid top block, then a thin rail for the rest of the height.
  screen_.put(0, 0, 0x2588, primarySt);  // █
  screen_.put(1, 0, 0x2588, infoSt);
  for (int y = 1; y < rows - 1; y++) {
    screen_.put(0, y, 0x2502, lineSt);  // │
    if (y == 1) screen_.put(1, y, 0x25CF, infoSt);  // ● status dot near top
    else screen_.put(1, y, ' ', tui::Style::plain());
  }
  screen_.put(0, rows - 1, 0x2588, primarySt);
  screen_.put(1, rows - 1, 0x2588, infoSt);
}

// A user turn in Signal is a green "┃" rail plus indented text — no filled
// card. The assistant answers with a blue "·" gutter, so turns are told apart
// by their rail color, not a background slab.
void App::appendUserCard(std::string const& text) {
  if (convo_.streaming()) convo_.endStream();
  // Signal: rail + indent, no filled card. The body keeps the normal text
  // color; only the ┃ gutter is primary green.
  convo_.appendGutter(text + "\n", stAssistant(), "\xE2\x94\x83", stRailCard(), 2);
}

void App::overlayChrome(std::string const& title, std::string const& rightTag) {
  tui::drawPageHeader(screen_, tui::Rect{0, 0, cols_, 1}, title, rightTag,
                      stHeader(), stHeaderDim());
  tui::drawFadedRule(screen_, 1, cols_, stRule(),
                     cAgent(), cInfo(), 16);
}

void App::beginStream(tui::Style st) {
  bool md = (st == stAssistant());
  bool wantReasoning = !md;
  if (convo_.streaming()) {
    if (streamReasoning_ == wantReasoning) return;  // already streaming in this style
    convo_.endStream();  // commit previous block, then switch style
  }
  if (wantReasoning) {
    // Reasoning block header: visually separates the model's thinking from
    // the answer so the two never blur together in the scrollback.
    convo_.append("\xE2\x9C\xBB thinking \xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\n", stDim());
    convo_.beginStream(st);
  } else if (md) {
    convo_.beginStreamMarkdown(mdTheme());
  } else {
    convo_.beginStream(st);
  }
  streamReasoning_ = wantReasoning;
}

void App::appendBlock(std::string const& text, tui::Style st, bool asLine) {
  if (asLine) {
    if (convo_.streaming()) convo_.endStream();
    convo_.append(text + "\n", st);
  } else {
    if (convo_.streaming()) convo_.cancelStream();
    convo_.append(text + "\n", st);
    convo_.beginStream(st);
    streamReasoning_ = (st == stReasoning());
  }
}

void App::appendError(std::string const& text) { appendBlock("\xE2\x9C\x98 " + text, stError(), true); }


}  // namespace agent
