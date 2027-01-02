// Theme/palette definitions plus the shared internal helpers (serve NDJSON
// emitters, string/display-width utilities, command table) used by the other
// agent/src/app/*.cpp translation units via ../app_internal.hpp.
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

namespace {

struct Theme {
  tui::Color green, gold, blue, purple, red;
  tui::Color barBg, barFg, headBg;
  // Flat surface stack copied from opencode: base canvas, raised cards, the
  // slightly deeper prompt card, plus the rail/text colors used by the
  // opencode tui. Legacy themes fill these from their palette so the new
  // layout still looks native there.
  tui::Color bgBase, bgRaised, bgPrompt, border, agent, textBase, textMuted;
  tui::Style user, assistant, reasoning, tool, toolResult, error;
  tui::Style header, headerDim, prompt, inputText, cursor, dim, rule;
  tui::Style barBase, barAccent, barBusy;
  tui::Style card, cardDim, promptCard, promptDim, railCard, railPrompt, railBase;
  tui::MdTheme md;
};

Theme g_theme;
}  // namespace

// ---- headless NDJSON (--serve) --------------------------------------------
// One JSON document per line on stdout; the desktop frontend and scripts read
// this stream, so nothing else may be written to stdout while serve mode runs.
// setStatus() can fire from the worker thread, so the whole line is emitted
// under one lock: a torn JSON line would be dropped by the frontend parser.
std::mutex g_serveOutMu;

void serveEmit(mini::Value const& v) {
  std::string line = mini::dump(v);
  std::lock_guard lk(g_serveOutMu);
  std::fwrite(line.data(), 1, line.size(), stdout);
  std::fputc('\n', stdout);
  std::fflush(stdout);
}

mini::Value serveEvent(char const* type) {
  mini::Value o = mini::Value::makeObject();
  o.set("type", mini::Value::makeString(type));
  return o;
}
namespace app_detail {

namespace {

// Accent palette for the generated dark themes. Each entry is derived from a
// well-known terminal color scheme so the UI blends with the user's terminal.
struct TPalette {
  char const* name;
  tui::Color green, gold, blue, purple, red;
  tui::Color fg, fgDim, bg, headBg, rule;
  tui::Color curFg, curBg;
};

TPalette const kPalettes[] = {
    {"nord", tui::Color::rgb(163, 190, 140), tui::Color::rgb(235, 203, 139),
     tui::Color::rgb(129, 161, 193), tui::Color::rgb(180, 142, 173),
     tui::Color::rgb(191, 97, 106), tui::Color::rgb(216, 222, 233),
     tui::Color::rgb(140, 160, 184), tui::Color::rgb(46, 52, 64),
     tui::Color::rgb(59, 66, 82), tui::Color::rgb(146, 158, 178),
     tui::Color::rgb(46, 52, 64), tui::Color::rgb(216, 222, 233)},
    {"gruvbox", tui::Color::rgb(184, 187, 38), tui::Color::rgb(250, 189, 47),
     tui::Color::rgb(131, 165, 152), tui::Color::rgb(211, 134, 155),
     tui::Color::rgb(251, 73, 52), tui::Color::rgb(235, 219, 178),
     tui::Color::rgb(168, 153, 132), tui::Color::rgb(40, 40, 40),
     tui::Color::rgb(60, 56, 54), tui::Color::rgb(146, 131, 113),
     tui::Color::rgb(40, 40, 40), tui::Color::rgb(235, 219, 178)},
    {"dracula", tui::Color::rgb(80, 250, 123), tui::Color::rgb(241, 250, 140),
     tui::Color::rgb(139, 233, 253), tui::Color::rgb(189, 147, 249),
     tui::Color::rgb(255, 85, 85), tui::Color::rgb(248, 248, 242),
     tui::Color::rgb(110, 126, 172), tui::Color::rgb(40, 42, 54),
     tui::Color::rgb(68, 71, 90), tui::Color::rgb(139, 143, 167),
     tui::Color::rgb(40, 42, 54), tui::Color::rgb(248, 248, 242)},
    {"solarized", tui::Color::rgb(133, 153, 0), tui::Color::rgb(181, 137, 0),
     tui::Color::rgb(38, 139, 210), tui::Color::rgb(108, 113, 196),
     tui::Color::rgb(220, 50, 47), tui::Color::rgb(131, 148, 150),
     tui::Color::rgb(88, 110, 117), tui::Color::rgb(0, 43, 54),
     tui::Color::rgb(7, 54, 66), tui::Color::rgb(93, 128, 131),
     tui::Color::rgb(0, 43, 54), tui::Color::rgb(147, 161, 161)},
};

Theme buildThemeFromPalette(TPalette const& p) {
  Theme t;
  t.green = p.green; t.gold = p.gold; t.blue = p.blue;
  t.purple = p.purple; t.red = p.red;
  t.barBg = p.bg; t.barFg = p.fg; t.headBg = p.headBg;
  t.user = tui::Style::plain().fg(p.green).attr(tui::AttrBold, true);
  t.assistant = tui::Style::plain().fg(p.fg);
  t.reasoning = tui::Style::plain().fg(p.fgDim).attr(tui::AttrItalic, true);
  t.tool = tui::Style::plain().fg(p.purple).attr(tui::AttrItalic, true);
  t.toolResult = tui::Style::plain().fg(p.fgDim);
  t.error = tui::Style::plain().fg(p.red).attr(tui::AttrBold, true);
  t.header = tui::Style::plain().fg(p.gold).bg(p.headBg).attr(tui::AttrBold, true);
  t.headerDim = tui::Style::plain().fg(p.fgDim).bg(p.headBg);
  t.prompt = tui::Style::plain().fg(p.blue);
  t.inputText = tui::Style::plain().fg(p.fg);
  t.cursor = tui::Style::plain().fg(p.curFg).bg(p.curBg);
  t.dim = tui::Style::plain().fg(p.fgDim);
  t.rule = tui::Style::plain().fg(p.rule);
  t.barBase = tui::Style::plain().fg(p.fg).bg(p.bg);
  t.barAccent = tui::Style::plain().fg(p.gold).bg(p.bg).attr(tui::AttrBold, true);
  t.barBusy = tui::Style::plain().fg(p.green).bg(p.bg).attr(tui::AttrBold, true);
  t.md.text = t.assistant;
  t.md.heading = tui::Style::plain().fg(p.gold).attr(tui::AttrBold, true);
  t.md.bold = tui::Style::plain().fg(p.fg).attr(tui::AttrBold, true);
  t.md.italic = tui::Style::plain().fg(p.fg).attr(tui::AttrItalic, true);
  t.md.code = tui::Style::plain().fg(p.blue).bg(p.bg);
  t.md.codeBlock = tui::Style::plain().fg(p.fg);
  t.md.codeFence = tui::Style::plain().fg(p.fgDim);
  t.md.codeKeyword = tui::Style::plain().fg(p.purple).attr(tui::AttrBold, true);
  t.md.codeType = tui::Style::plain().fg(p.blue).attr(tui::AttrBold, true);
  t.md.codeString = tui::Style::plain().fg(p.green);
  t.md.codeComment = tui::Style::plain().fg(p.fgDim).attr(tui::AttrItalic, true);
  t.md.codeNumber = tui::Style::plain().fg(p.gold);
  t.md.codeFunc = tui::Style::plain().fg(p.blue);
  t.md.codePreproc = tui::Style::plain().fg(p.red);
  t.md.quote = tui::Style::plain().fg(p.fgDim).attr(tui::AttrItalic, true);
  t.md.quoteMark = tui::Style::plain().fg(p.gold).attr(tui::AttrBold, true);
  t.md.bullet = tui::Style::plain().fg(p.blue).attr(tui::AttrBold, true);
  t.md.bulletText = t.assistant;
  t.md.link = tui::Style::plain().fg(p.blue).attr(tui::AttrUnderline, true);
  t.md.linkUrl = tui::Style::plain().fg(p.fgDim).attr(tui::AttrDim, true);
  t.md.hr = tui::Style::plain().fg(p.rule);
  t.md.tableHead =
      tui::Style::plain().fg(p.gold).attr(tui::AttrBold, true).attr(tui::AttrUnderline, true);
  t.md.table = t.assistant;
  t.md.strike = tui::Style::plain().fg(p.fgDim).attr(tui::AttrItalic, true);
  t.md.math = tui::Style::plain().fg(p.purple).attr(tui::AttrItalic, true);
  t.md.mathBlock = tui::Style::plain().fg(p.purple).attr(tui::AttrItalic, true);
  t.bgBase = p.bg;
  t.bgRaised = p.headBg;
  t.bgPrompt = p.headBg;
  t.border = p.rule;
  t.agent = p.blue;
  t.textBase = p.fg;
  t.textMuted = p.fgDim;
  t.card = tui::Style::plain().fg(p.fg).bg(p.headBg);
  t.cardDim = tui::Style::plain().fg(p.fgDim).bg(p.headBg);
  t.promptCard = t.card;
  t.promptDim = t.cardDim;
  t.railCard = tui::Style::plain().fg(p.blue).bg(p.headBg).attr(tui::AttrBold, true);
  t.railPrompt = t.railCard;
  t.railBase = tui::Style::plain().fg(p.blue);
  return t;
}

// The opencode default theme ("opencode" v2), transcribed from
// packages/tui/src/theme/assets/v2/opencode.json. Dark and light are two
// complete palettes, not inverses; the surface stack is flat and borderless,
// with the "┃" rail as the only structure.
Theme buildOpencodeTheme(bool light, ThemeOverride const* ov) {
  auto C = [](int r, int g, int b) { return tui::Color::rgb((uint8_t)r, (uint8_t)g, (uint8_t)b); };
  auto O = [&](tui::Color base, unsigned const rgb[3]) {
    return (ov && ov->active) ? C((int)rgb[0], (int)rgb[1], (int)rgb[2]) : base;
  };
  Theme t;
  // hue.neutral / hue.*.200 from the theme JSON.
  tui::Color bgBase = light ? C(255, 255, 255) : C(10, 10, 10);
  // opencode: raised #141414 / #fafafa, prompt #0f0f0f / #f5f5f5. With 5 bits
  // per channel, 0x0f/0x0a both round to 0x08 and 0xfa/0xff both round to 0xff,
  // which would erase the card backgrounds. Step to the nearest tone that
  // survives quantization: #141414 on dark (0x10) and #f5f5f5 on light (0xf7).
  tui::Color bgRaised = light ? C(245, 245, 245) : C(20, 20, 20);
  tui::Color bgPrompt = light ? C(245, 245, 245) : bgRaised;
  tui::Color textBase = light ? C(26, 26, 26) : C(238, 238, 238);
  tui::Color textMuted = light ? C(138, 138, 138) : C(128, 128, 128);
  tui::Color border = light ? C(184, 184, 184) : C(72, 72, 72);
  tui::Color blue = light ? C(59, 125, 216) : C(92, 156, 245);
  tui::Color purple = light ? C(123, 91, 182) : C(157, 124, 216);
  tui::Color orange = light ? C(214, 140, 39) : C(250, 178, 131);
  tui::Color green = light ? C(61, 154, 87) : C(127, 216, 143);
  tui::Color red = light ? C(209, 56, 61) : C(224, 108, 117);
  tui::Color cyan = light ? C(49, 135, 149) : C(86, 182, 194);
  tui::Color yellow = C(245, 167, 66);
  tui::Color codeYellow = C(229, 192, 123);
  if (ov && ov->active) {
    bgBase = O(bgBase, ov->bg);
    bgRaised = O(bgRaised, ov->headBg);
    bgPrompt = O(bgPrompt, ov->headBg);
    textBase = O(textBase, ov->fg);
    textMuted = O(textMuted, ov->fgDim);
    border = O(border, ov->rule);
    blue = O(blue, ov->blue);
    purple = O(purple, ov->purple);
    green = O(green, ov->green);
    red = O(red, ov->red);
    orange = O(orange, ov->gold);
    yellow = O(yellow, ov->gold);
  }
  t.bgBase = bgBase;
  t.bgRaised = bgRaised;
  t.bgPrompt = bgPrompt;
  t.border = border;
  t.agent = blue;
  t.textBase = textBase;
  t.textMuted = textMuted;
  t.green = green;
  t.gold = orange;  // accent (headings use purple below)
  t.blue = blue;
  t.purple = purple;
  t.red = red;
  t.barBg = bgBase;
  t.barFg = textBase;
  t.headBg = bgBase;
  t.user = tui::Style::plain().fg(textBase);
  t.assistant = tui::Style::plain().fg(textBase);
  t.reasoning = tui::Style::plain().fg(textMuted).attr(tui::AttrItalic, true);
  t.tool = tui::Style::plain().fg(textMuted);
  t.toolResult = tui::Style::plain().fg(textMuted);
  t.error = tui::Style::plain().fg(red).attr(tui::AttrBold, true);
  t.header = tui::Style::plain().fg(textBase).attr(tui::AttrBold, true);
  t.headerDim = tui::Style::plain().fg(textMuted);
  t.prompt = tui::Style::plain().fg(blue).attr(tui::AttrBold, true);
  t.inputText = tui::Style::plain().fg(textBase);
  t.cursor = tui::Style::plain().fg(bgBase).bg(textBase);
  t.dim = tui::Style::plain().fg(textMuted);
  t.rule = tui::Style::plain().fg(border);
  // The status/hint rows are transparent too: the canvas is the terminal's own
  // background, so a full-width bar fill would repaint the slab we just removed.
  t.barBase = tui::Style::plain().fg(textMuted);
  t.barAccent = tui::Style::plain().fg(textBase).bg(bgRaised).attr(tui::AttrBold, true);
  t.barBusy = tui::Style::plain().fg(yellow).attr(tui::AttrBold, true);
  t.card = tui::Style::plain().fg(textBase).bg(bgRaised);
  t.cardDim = tui::Style::plain().fg(textMuted).bg(bgRaised);
  t.promptCard = tui::Style::plain().fg(textBase).bg(bgPrompt);
  t.promptDim = tui::Style::plain().fg(textMuted).bg(bgPrompt);
  t.railCard = tui::Style::plain().fg(blue).bg(bgRaised);
  t.railPrompt = tui::Style::plain().fg(blue).bg(bgPrompt);
  t.railBase = tui::Style::plain().fg(border);
  t.md.text = t.assistant;
  t.md.heading = tui::Style::plain().fg(purple).attr(tui::AttrBold, true);
  t.md.bold = tui::Style::plain().fg(yellow).attr(tui::AttrBold, true);
  t.md.italic = tui::Style::plain().fg(codeYellow).attr(tui::AttrItalic, true);
  t.md.code = tui::Style::plain().fg(green).bg(bgRaised);
  t.md.codeBlock = tui::Style::plain().fg(textBase).bg(bgRaised);
  t.md.codeFence = tui::Style::plain().fg(textMuted).bg(bgRaised);
  t.md.codeKeyword = tui::Style::plain().fg(purple).attr(tui::AttrBold, true);
  t.md.codeType = tui::Style::plain().fg(codeYellow);
  t.md.codeString = tui::Style::plain().fg(green);
  t.md.codeComment = tui::Style::plain().fg(textMuted).attr(tui::AttrItalic, true);
  t.md.codeNumber = tui::Style::plain().fg(yellow);
  t.md.codeFunc = tui::Style::plain().fg(orange);
  t.md.codePreproc = tui::Style::plain().fg(red);
  t.md.quote = tui::Style::plain().fg(codeYellow).attr(tui::AttrItalic, true);
  t.md.quoteMark = tui::Style::plain().fg(codeYellow).attr(tui::AttrBold, true);
  t.md.bullet = tui::Style::plain().fg(orange).attr(tui::AttrBold, true);
  t.md.bulletText = t.assistant;
  t.md.link = tui::Style::plain().fg(orange).attr(tui::AttrUnderline, true);
  t.md.linkUrl = tui::Style::plain().fg(textMuted).attr(tui::AttrDim, true);
  t.md.hr = tui::Style::plain().fg(border);
  t.md.tableHead = tui::Style::plain().fg(yellow).attr(tui::AttrBold, true).attr(tui::AttrUnderline, true);
  t.md.table = t.assistant;
  t.md.strike = tui::Style::plain().fg(textMuted).attr(tui::AttrItalic, true);
  t.md.math = tui::Style::plain().fg(cyan).attr(tui::AttrItalic, true);
  t.md.mathBlock = tui::Style::plain().fg(cyan).attr(tui::AttrItalic, true);
  return t;
}

// Ember "Signal" — the terminal-native visual language (see TUI_DESIGN.md).
// Green is primary/action/brand, blue is information/reasoning/data. Everything
// else is a neutral surface step, so the two hues carry all the identity.
Theme buildEmberTheme(bool light, ThemeOverride const* ov) {
  auto C = [](int r, int g, int b) { return tui::Color::rgb((uint8_t)r, (uint8_t)g, (uint8_t)b); };
  Theme t;
  tui::Color primary     = light ? C(21, 128, 61)  : C(74, 222, 128);   // green
  tui::Color primaryDim  = light ? C(134, 239, 172) : C(22, 101, 52);
  tui::Color info        = light ? C(29, 78, 216)  : C(56, 189, 248);   // blue
  tui::Color infoDim     = light ? C(191, 219, 254) : C(12, 74, 110);
  tui::Color success     = primary;
  tui::Color failure     = light ? C(190, 18, 60)  : C(251, 113, 133);
  tui::Color wait        = light ? C(161, 98, 7)   : C(251, 191, 36);
  tui::Color base        = light ? C(244, 242, 236) : C(15, 17, 21);
  tui::Color raised      = light ? C(234, 232, 224) : C(24, 27, 34);
  tui::Color sunken      = light ? C(255, 255, 255) : C(34, 38, 47);
  tui::Color text        = light ? C(20, 22, 27)   : C(230, 234, 240);
  tui::Color muted       = light ? C(91, 100, 114) : C(139, 148, 163);
  tui::Color line        = light ? C(201, 198, 188) : C(42, 47, 58);
  (void)ov;  // theme_color overrides are handled by the palette themes; Signal is fixed.
  t.green = primary; t.gold = info; t.blue = info; t.red = failure;
  t.purple = infoDim;
  t.bgBase = base; t.bgRaised = raised; t.bgPrompt = raised; t.border = line;
  t.agent = primary; t.textBase = text; t.textMuted = muted; t.headBg = raised;
  t.barBg = base; t.barFg = text;

  t.user = tui::Style::plain().fg(text);
  t.assistant = tui::Style::plain().fg(text);
  t.reasoning = tui::Style::plain().fg(info).attr(tui::AttrItalic, true);
  t.tool = tui::Style::plain().fg(info);
  t.toolResult = tui::Style::plain().fg(muted);
  t.error = tui::Style::plain().fg(failure).attr(tui::AttrBold, true);
  t.header = tui::Style::plain().fg(primary).attr(tui::AttrBold, true);
  t.headerDim = tui::Style::plain().fg(muted);
  t.prompt = tui::Style::plain().fg(primary).attr(tui::AttrBold, true);
  t.inputText = tui::Style::plain().fg(text);
  t.cursor = tui::Style::plain().fg(base).bg(primary);
  t.dim = tui::Style::plain().fg(muted);
  t.rule = tui::Style::plain().fg(line);
  t.barBase = tui::Style::plain().fg(muted);
  t.barAccent = tui::Style::plain().fg(primary).bg(raised).attr(tui::AttrBold, true);
  t.barBusy = tui::Style::plain().fg(wait).attr(tui::AttrBold, true);
  t.card = tui::Style::plain().fg(text).bg(raised);
  t.cardDim = tui::Style::plain().fg(muted).bg(raised);
  t.promptCard = t.card; t.promptDim = t.cardDim;
  t.railCard = tui::Style::plain().fg(primary).bg(raised).attr(tui::AttrBold, true);
  t.railPrompt = t.railCard; t.railBase = tui::Style::plain().fg(primary);

  // Markdown: headings primary, links/info blue, code on the sunken surface.
  t.md.text = t.assistant;
  t.md.heading = tui::Style::plain().fg(primary).attr(tui::AttrBold, true);
  t.md.bold = tui::Style::plain().fg(text).attr(tui::AttrBold, true);
  t.md.italic = tui::Style::plain().fg(info).attr(tui::AttrItalic, true);
  t.md.code = tui::Style::plain().fg(info).bg(sunken);
  t.md.codeBlock = tui::Style::plain().fg(text).bg(sunken);
  t.md.codeFence = tui::Style::plain().fg(muted).bg(sunken);
  t.md.codeKeyword = tui::Style::plain().fg(primary).attr(tui::AttrBold, true);
  t.md.codeType = tui::Style::plain().fg(info);
  t.md.codeString = tui::Style::plain().fg(primary);
  t.md.codeComment = tui::Style::plain().fg(muted).attr(tui::AttrItalic, true);
  t.md.codeNumber = tui::Style::plain().fg(wait);
  t.md.codeFunc = tui::Style::plain().fg(info);
  t.md.codePreproc = tui::Style::plain().fg(failure);
  t.md.quote = tui::Style::plain().fg(info).attr(tui::AttrItalic, true);
  t.md.quoteMark = tui::Style::plain().fg(info).attr(tui::AttrBold, true);
  t.md.bullet = tui::Style::plain().fg(primary).attr(tui::AttrBold, true);
  t.md.bulletText = t.assistant;
  t.md.link = tui::Style::plain().fg(info).attr(tui::AttrUnderline, true);
  t.md.linkUrl = tui::Style::plain().fg(muted).attr(tui::AttrDim, true);
  t.md.hr = tui::Style::plain().fg(line);
  t.md.tableHead = tui::Style::plain().fg(primary).attr(tui::AttrBold, true).attr(tui::AttrUnderline, true);
  t.md.table = t.assistant;
  t.md.strike = tui::Style::plain().fg(muted).attr(tui::AttrItalic, true);
  t.md.math = tui::Style::plain().fg(info).attr(tui::AttrItalic, true);
  t.md.mathBlock = tui::Style::plain().fg(info).attr(tui::AttrItalic, true);
  return t;
}

}  // namespace

void applyTheme(std::string const& name, ThemeOverride const& ov) {
  for (auto const& p : kPalettes) {
    if (name == p.name) {
      if (ov.active) {
        TPalette pp = p;
#define SET3(dst, src) dst = tui::Color::rgb(src[0], src[1], src[2])
        SET3(pp.green, ov.green); SET3(pp.gold, ov.gold); SET3(pp.blue, ov.blue);
        SET3(pp.purple, ov.purple); SET3(pp.red, ov.red); SET3(pp.fg, ov.fg);
        SET3(pp.fgDim, ov.fgDim); SET3(pp.bg, ov.bg); SET3(pp.headBg, ov.headBg);
        SET3(pp.rule, ov.rule);
        pp.curFg = pp.bg; pp.curBg = pp.fg;
#undef SET3
        g_theme = buildThemeFromPalette(pp);
      } else {
        g_theme = buildThemeFromPalette(p);
      }
      return;
    }
  }
  // Ember Signal is our own visual language and the default. "dark"/"light"
  // are aliases so existing settings.json files land on it too.
  if (name == "ember" || name == "ember-light" || name == "dark" || name == "light") {
    g_theme = buildEmberTheme(name == "ember-light" || name == "light", &ov);
    return;
  }
  // The original opencode look is kept for nostalgia / A-B comparison.
  if (name == "opencode" || name == "opencode-light") {
    g_theme = buildOpencodeTheme(name == "opencode-light", &ov);
    return;
  }
  bool light = (name == "daylight");  // legacy light palette, kept under a name
  bool term  = (name == "terminal");

  if (light) {
    g_theme = Theme{};
    g_theme.green = tui::Color::rgb(20, 128, 52);
    g_theme.gold  = tui::Color::rgb(176, 122, 4);
    g_theme.blue  = tui::Color::rgb(20, 96, 180);
    g_theme.purple= tui::Color::rgb(128, 76, 180);
    g_theme.red   = tui::Color::rgb(200, 40, 40);
    g_theme.barBg = tui::Color::rgb(240, 242, 248);
    g_theme.barFg = tui::Color::rgb(70, 76, 90);
    g_theme.headBg= tui::Color::rgb(220, 226, 240);
    g_theme.user  = tui::Style::plain().fg(g_theme.green).attr(tui::AttrBold, true);
    g_theme.assistant = tui::Style::plain().fg(tui::Color::rgb(40, 40, 48));
    g_theme.reasoning = tui::Style::plain().fg(tui::Color::index(22)).attr(tui::AttrItalic, true).attr(tui::AttrDim, true);
    g_theme.tool  = tui::Style::plain().fg(g_theme.purple).attr(tui::AttrItalic, true);
    g_theme.toolResult = tui::Style::plain().fg(tui::Color::rgb(70, 70, 80));
    g_theme.error = tui::Style::plain().fg(g_theme.red).attr(tui::AttrBold, true);
    g_theme.header = tui::Style::plain().fg(g_theme.gold).bg(g_theme.headBg).attr(tui::AttrBold, true);
    g_theme.headerDim = tui::Style::plain().fg(tui::Color::rgb(90, 100, 115)).bg(g_theme.headBg);
    g_theme.prompt = tui::Style::plain().fg(g_theme.blue);
    g_theme.inputText = tui::Style::plain().fg(tui::Color::rgb(30, 30, 36));
    g_theme.cursor = tui::Style::plain().fg(tui::Color::rgb(255, 255, 255)).bg(tui::Color::rgb(40, 40, 48));
    g_theme.dim = tui::Style::plain().fg(tui::Color::index(24));
    g_theme.rule = tui::Style::plain().fg(tui::Color::index(245));
    g_theme.barBase = tui::Style::plain().fg(g_theme.barFg).bg(g_theme.barBg);
    g_theme.barAccent = tui::Style::plain().fg(g_theme.gold).bg(g_theme.barBg).attr(tui::AttrBold, true);
    g_theme.barBusy = tui::Style::plain().fg(g_theme.green).bg(g_theme.barBg).attr(tui::AttrBold, true);
    g_theme.md.text = g_theme.assistant;
    g_theme.md.heading = tui::Style::plain().fg(g_theme.gold).attr(tui::AttrBold, true);
    g_theme.md.bold = tui::Style::plain().fg(tui::Color::rgb(60, 50, 10)).attr(tui::AttrBold, true);
    g_theme.md.italic = tui::Style::plain().fg(tui::Color::rgb(60, 60, 80)).attr(tui::AttrItalic, true);
    g_theme.md.code = tui::Style::plain().fg(tui::Color::rgb(30, 96, 140)).bg(tui::Color::rgb(228, 234, 242));
    g_theme.md.codeBlock = tui::Style::plain().fg(tui::Color::rgb(50, 60, 75));
    g_theme.md.codeFence = tui::Style::plain().fg(tui::Color::rgb(110, 120, 140));
    g_theme.md.codeKeyword = tui::Style::plain().fg(tui::Color::rgb(128, 76, 180)).attr(tui::AttrBold, true);
    g_theme.md.codeType = tui::Style::plain().fg(tui::Color::rgb(20, 96, 180)).attr(tui::AttrBold, true);
    g_theme.md.codeString = tui::Style::plain().fg(tui::Color::rgb(20, 128, 52));
    g_theme.md.codeComment = tui::Style::plain().fg(tui::Color::rgb(120, 125, 135)).attr(tui::AttrItalic, true);
    g_theme.md.codeNumber = tui::Style::plain().fg(tui::Color::rgb(176, 122, 4));
    g_theme.md.codeFunc = tui::Style::plain().fg(tui::Color::rgb(20, 96, 180));
    g_theme.md.codePreproc = tui::Style::plain().fg(tui::Color::rgb(200, 40, 40));
    g_theme.md.quote = tui::Style::plain().fg(tui::Color::index(23)).attr(tui::AttrItalic, true);
    g_theme.md.quoteMark = tui::Style::plain().fg(tui::Color::rgb(180, 110, 30)).attr(tui::AttrBold, true);
    g_theme.md.bullet = tui::Style::plain().fg(g_theme.blue).attr(tui::AttrBold, true);
    g_theme.md.bulletText = g_theme.assistant;
    g_theme.md.link = tui::Style::plain().fg(g_theme.blue).attr(tui::AttrUnderline, true);
    g_theme.md.linkUrl = tui::Style::plain().fg(tui::Color::index(24)).attr(tui::AttrDim, true);
    g_theme.md.hr = tui::Style::plain().fg(tui::Color::index(247));
    g_theme.md.tableHead = tui::Style::plain().fg(tui::Color::rgb(120, 70, 0)).attr(tui::AttrBold, true).attr(tui::AttrUnderline, true);
    g_theme.md.table = g_theme.assistant;
    g_theme.md.strike = tui::Style::plain().fg(tui::Color::index(24)).attr(tui::AttrItalic, true);
    g_theme.md.math = tui::Style::plain().fg(tui::Color::rgb(110, 70, 200)).attr(tui::AttrItalic, true);
    g_theme.md.mathBlock = tui::Style::plain().fg(tui::Color::rgb(130, 100, 200)).attr(tui::AttrItalic, true);
    g_theme.bgBase = tui::Color::rgb(240, 242, 248);
    g_theme.bgRaised = tui::Color::rgb(230, 234, 244);
    g_theme.bgPrompt = tui::Color::rgb(238, 241, 247);
    g_theme.border = tui::Color::rgb(200, 204, 216);
    g_theme.agent = g_theme.blue;
    g_theme.textBase = tui::Color::rgb(40, 40, 48);
    g_theme.textMuted = tui::Color::rgb(90, 100, 115);
    g_theme.card = tui::Style::plain().fg(g_theme.textBase).bg(g_theme.bgRaised);
    g_theme.cardDim = tui::Style::plain().fg(g_theme.textMuted).bg(g_theme.bgRaised);
    g_theme.promptCard = tui::Style::plain().fg(g_theme.textBase).bg(g_theme.bgPrompt);
    g_theme.promptDim = tui::Style::plain().fg(g_theme.textMuted).bg(g_theme.bgPrompt);
    g_theme.railCard = tui::Style::plain().fg(g_theme.blue).bg(g_theme.bgRaised);
    g_theme.railPrompt = tui::Style::plain().fg(g_theme.blue).bg(g_theme.bgPrompt);
    g_theme.railBase = tui::Style::plain().fg(g_theme.blue);
  } else if (term) {
    g_theme = Theme{};
    auto idx = [](int i) { return tui::Color::index(i); };
    g_theme.green = idx(2); g_theme.gold = idx(3);
    g_theme.blue = idx(4); g_theme.purple = idx(5);
    g_theme.red  = idx(1);
    g_theme.barBg = idx(0); g_theme.barFg = idx(7); g_theme.headBg = idx(0);
    g_theme.user  = tui::Style::plain().fg(idx(2)).attr(tui::AttrBold, true);
    g_theme.assistant = tui::Style::plain().fg(idx(7));
    g_theme.reasoning = tui::Style::plain().fg(idx(8)).attr(tui::AttrItalic, true).attr(tui::AttrDim, true);
    g_theme.tool  = tui::Style::plain().fg(idx(5)).attr(tui::AttrItalic, true);
    g_theme.toolResult = tui::Style::plain().fg(idx(8));
    g_theme.error = tui::Style::plain().fg(idx(1)).attr(tui::AttrBold, true);
    g_theme.header = tui::Style::plain().fg(idx(3)).bg(idx(0)).attr(tui::AttrBold, true);
    g_theme.headerDim = tui::Style::plain().fg(idx(7)).bg(idx(0));
    g_theme.prompt = tui::Style::plain().fg(idx(4));
    g_theme.inputText = tui::Style::plain().fg(idx(7));
    g_theme.cursor = tui::Style::plain().fg(idx(0)).bg(idx(7));
    g_theme.dim = tui::Style::plain().fg(idx(8));
    g_theme.rule = tui::Style::plain().fg(idx(0));
    g_theme.barBase = tui::Style::plain().fg(idx(7)).bg(idx(0));
    g_theme.barAccent = tui::Style::plain().fg(idx(3)).bg(idx(0)).attr(tui::AttrBold, true);
    g_theme.barBusy = tui::Style::plain().fg(idx(2)).bg(idx(0)).attr(tui::AttrBold, true);
    g_theme.md.text = g_theme.assistant;
    g_theme.md.heading = tui::Style::plain().fg(idx(3)).attr(tui::AttrBold, true);
    g_theme.md.bold = tui::Style::plain().fg(idx(7)).attr(tui::AttrBold, true);
    g_theme.md.italic = tui::Style::plain().fg(idx(7)).attr(tui::AttrItalic, true);
    g_theme.md.code = tui::Style::plain().fg(idx(4)).bg(idx(0));
    g_theme.md.codeBlock = tui::Style::plain().fg(idx(7));
    g_theme.md.codeFence = tui::Style::plain().fg(idx(8));
    g_theme.md.codeKeyword = tui::Style::plain().fg(idx(5)).attr(tui::AttrBold, true);
    g_theme.md.codeType = tui::Style::plain().fg(idx(4)).attr(tui::AttrBold, true);
    g_theme.md.codeString = tui::Style::plain().fg(idx(2));
    g_theme.md.codeComment = tui::Style::plain().fg(idx(8)).attr(tui::AttrItalic, true);
    g_theme.md.codeNumber = tui::Style::plain().fg(idx(3));
    g_theme.md.codeFunc = tui::Style::plain().fg(idx(4));
    g_theme.md.codePreproc = tui::Style::plain().fg(idx(1));
    g_theme.md.quote = tui::Style::plain().fg(idx(7)).attr(tui::AttrItalic, true);
    g_theme.md.quoteMark = tui::Style::plain().fg(idx(3)).attr(tui::AttrBold, true);
    g_theme.md.bullet = tui::Style::plain().fg(idx(4)).attr(tui::AttrBold, true);
    g_theme.md.bulletText = g_theme.assistant;
    g_theme.md.link = tui::Style::plain().fg(idx(4)).attr(tui::AttrUnderline, true);
    g_theme.md.linkUrl = tui::Style::plain().fg(idx(8)).attr(tui::AttrDim, true);
    g_theme.md.hr = tui::Style::plain().fg(idx(0));
    g_theme.md.tableHead = tui::Style::plain().fg(idx(3)).attr(tui::AttrBold, true).attr(tui::AttrUnderline, true);
    g_theme.md.table = g_theme.assistant;
    g_theme.md.strike = tui::Style::plain().fg(idx(8)).attr(tui::AttrItalic, true);
    g_theme.md.math = tui::Style::plain().fg(idx(5)).attr(tui::AttrItalic, true);
    g_theme.md.mathBlock = tui::Style::plain().fg(idx(5)).attr(tui::AttrItalic, true);
    g_theme.bgBase = tui::Color::def();
    g_theme.bgRaised = tui::Color::def();
    g_theme.bgPrompt = tui::Color::def();
    g_theme.border = idx(8);
    g_theme.agent = idx(4);
    g_theme.textBase = idx(7);
    g_theme.textMuted = idx(8);
    g_theme.card = g_theme.assistant;
    g_theme.cardDim = g_theme.dim;
    g_theme.promptCard = g_theme.inputText;
    g_theme.promptDim = g_theme.dim;
    g_theme.railCard = tui::Style::plain().fg(idx(4));
    g_theme.railPrompt = g_theme.railCard;
    g_theme.railBase = tui::Style::plain().fg(idx(8));
  } else {  // "tokyonight" fallback
    g_theme = Theme{};
    // Tokyo-Night-inspired palette: soft accents that read well on dark
    // terminals instead of primary-color neon.
    tui::Color const tnGreen = tui::Color::rgb(158, 206, 106);
    tui::Color const tnGold  = tui::Color::rgb(224, 175, 104);
    tui::Color const tnBlue  = tui::Color::rgb(122, 162, 247);
    tui::Color const tnPurple = tui::Color::rgb(187, 154, 247);
    tui::Color const tnRed   = tui::Color::rgb(247, 118, 142);
    g_theme.green = tnGreen; g_theme.gold = tnGold; g_theme.blue = tnBlue;
    g_theme.purple = tnPurple; g_theme.red = tnRed;
    g_theme.barBg = tui::Color::rgb(24, 28, 36);
    g_theme.barFg = tui::Color::rgb(188, 197, 212);
    g_theme.headBg = tui::Color::rgb(38, 44, 58);
    g_theme.user  = tui::Style::plain().fg(tnGreen).attr(tui::AttrBold, true);
    g_theme.assistant = tui::Style::plain().fg(tui::Color::rgb(235, 238, 245));
    g_theme.reasoning = tui::Style::plain().fg(tui::Color::rgb(150, 162, 182))
                            .bg(tui::Color::rgb(29, 34, 45))
                            .attr(tui::AttrItalic, true);
    g_theme.tool  = tui::Style::plain().fg(tui::Color::rgb(182, 166, 236));
    g_theme.toolResult = tui::Style::plain().fg(tui::Color::rgb(150, 160, 178));
    g_theme.error = tui::Style::plain().fg(tnRed).attr(tui::AttrBold, true);
    g_theme.header = tui::Style::plain().fg(tnGold).bg(g_theme.headBg).attr(tui::AttrBold, true);
    g_theme.headerDim = tui::Style::plain().fg(tui::Color::rgb(150, 160, 178)).bg(g_theme.headBg);
    g_theme.prompt = tui::Style::plain().fg(tnBlue);
    g_theme.inputText = tui::Style::plain().fg(tui::Color::rgb(230, 233, 240));
    g_theme.cursor = tui::Style::plain().fg(tui::Color::rgb(10, 12, 16))
                         .bg(tui::Color::rgb(180, 200, 230));
    g_theme.dim = tui::Style::plain().fg(tui::Color::rgb(120, 130, 148));
    g_theme.rule = tui::Style::plain().fg(tui::Color::rgb(58, 66, 82));
    g_theme.barBase = tui::Style::plain().fg(g_theme.barFg).bg(g_theme.barBg);
    g_theme.barAccent = tui::Style::plain().fg(tnGold).bg(g_theme.barBg).attr(tui::AttrBold, true);
    g_theme.barBusy = tui::Style::plain().fg(tnGreen).bg(g_theme.barBg).attr(tui::AttrBold, true);
    g_theme.md.text = g_theme.assistant;
    g_theme.md.heading = tui::Style::plain().fg(tnGold).attr(tui::AttrBold, true);
    g_theme.md.bold = tui::Style::plain().fg(tui::Color::rgb(255, 244, 214)).attr(tui::AttrBold, true);
    g_theme.md.italic = tui::Style::plain().fg(tui::Color::rgb(214, 218, 232)).attr(tui::AttrItalic, true);
    g_theme.md.code = tui::Style::plain().fg(tui::Color::rgb(125, 207, 255)).bg(tui::Color::rgb(30, 36, 48));
    // Code block body: subtle card background lifts the block off the chat
    // background so its extent is obvious at a glance (WCAG-safe contrast).
    g_theme.md.codeBlock = tui::Style::plain().fg(tui::Color::rgb(190, 208, 228))
                               .bg(tui::Color::rgb(29, 34, 44));
    g_theme.md.codeFence = tui::Style::plain().fg(tui::Color::rgb(108, 138, 166))
                               .bg(tui::Color::rgb(29, 34, 44));
    g_theme.md.codeKeyword =
        tui::Style::plain().fg(tui::Color::rgb(187, 154, 247)).attr(tui::AttrBold, true);
    g_theme.md.codeType =
        tui::Style::plain().fg(tui::Color::rgb(122, 162, 247)).attr(tui::AttrBold, true);
    g_theme.md.codeString = tui::Style::plain().fg(tui::Color::rgb(158, 206, 106));
    g_theme.md.codeComment =
        tui::Style::plain().fg(tui::Color::rgb(140, 150, 168)).attr(tui::AttrItalic, true);
    g_theme.md.codeNumber = tui::Style::plain().fg(tui::Color::rgb(224, 175, 104));
    g_theme.md.codeFunc = tui::Style::plain().fg(tui::Color::rgb(125, 207, 255));
    g_theme.md.codePreproc = tui::Style::plain().fg(tui::Color::rgb(247, 118, 142));
    g_theme.md.quote = tui::Style::plain().fg(tui::Color::rgb(180, 192, 210)).attr(tui::AttrItalic, true);
    g_theme.md.quoteMark = tui::Style::plain().fg(tui::Color::rgb(255, 170, 90)).attr(tui::AttrBold, true);
    g_theme.md.bullet = tui::Style::plain().fg(tnBlue).attr(tui::AttrBold, true);
    g_theme.md.bulletText = g_theme.assistant;
    g_theme.md.link = tui::Style::plain().fg(tnBlue).attr(tui::AttrUnderline, true);
    g_theme.md.linkUrl = tui::Style::plain().fg(tui::Color::rgb(120, 132, 150)).attr(tui::AttrDim, true);
    g_theme.md.hr = tui::Style::plain().fg(tui::Color::rgb(58, 66, 82));
    g_theme.md.tableHead = tui::Style::plain().fg(tui::Color::rgb(255, 214, 140)).attr(tui::AttrBold, true)
                .attr(tui::AttrUnderline, true);
    g_theme.md.table = g_theme.assistant;
    g_theme.md.strike = tui::Style::plain().fg(tui::Color::rgb(120, 130, 148)).attr(tui::AttrItalic, true);
    g_theme.md.math = tui::Style::plain().fg(tui::Color::rgb(176, 158, 246)).attr(tui::AttrItalic, true);
    g_theme.md.mathBlock =
        tui::Style::plain().fg(tui::Color::rgb(196, 182, 255)).attr(tui::AttrItalic, true);
    g_theme.bgBase = g_theme.barBg;
    g_theme.bgRaised = tui::Color::rgb(29, 34, 45);
    g_theme.bgPrompt = tui::Color::rgb(26, 30, 40);
    g_theme.border = tui::Color::rgb(58, 66, 82);
    g_theme.agent = tnBlue;
    g_theme.textBase = tui::Color::rgb(235, 238, 245);
    g_theme.textMuted = tui::Color::rgb(120, 130, 148);
    g_theme.card = tui::Style::plain().fg(g_theme.textBase).bg(g_theme.bgRaised);
    g_theme.cardDim = tui::Style::plain().fg(g_theme.textMuted).bg(g_theme.bgRaised);
    g_theme.promptCard = tui::Style::plain().fg(g_theme.textBase).bg(g_theme.bgPrompt);
    g_theme.promptDim = tui::Style::plain().fg(g_theme.textMuted).bg(g_theme.bgPrompt);
    g_theme.railCard = tui::Style::plain().fg(tnBlue).bg(g_theme.bgRaised);
    g_theme.railPrompt = tui::Style::plain().fg(tnBlue).bg(g_theme.bgPrompt);
    g_theme.railBase = tui::Style::plain().fg(tnBlue);
  }
}

tui::Color cGold() { return g_theme.gold; }
tui::Color cInfo() { return g_theme.blue; }  // info/reasoning hue (blue in Signal)

tui::Style stUser() { return g_theme.user; }
tui::Style stAssistant() { return g_theme.assistant; }
tui::Style stReasoning() { return g_theme.reasoning; }
tui::Style stTool() { return g_theme.tool; }
tui::Style stToolResult() { return g_theme.toolResult; }
tui::Style stError() { return g_theme.error; }
tui::Style stHeader() { return g_theme.header; }
tui::Style stHeaderDim() { return g_theme.headerDim; }
tui::Style stPrompt() { return g_theme.prompt; }
tui::Style stInputText() { return g_theme.inputText; }
tui::Style stCursor() { return g_theme.cursor; }
tui::Style stDim() { return g_theme.dim; }
tui::Style stRule() { return g_theme.rule; }
tui::Style stBarBase() { return g_theme.barBase; }
tui::Style stBarAccent() { return g_theme.barAccent; }
tui::Style stBarBusy() { return g_theme.barBusy; }

// opencode surfaces. The renderer uses these to paint the flat background
// stack, the "┃" rails and the prompt card.
tui::Color cBgBase() { return g_theme.bgBase; }
tui::Color cBgRaised() { return g_theme.bgRaised; }
tui::Color cBgPrompt() { return g_theme.bgPrompt; }
tui::Color cBorder() { return g_theme.border; }
tui::Color cAgent() { return g_theme.agent; }
tui::Color cTextBase() { return g_theme.textBase; }
tui::Color cTextMuted() { return g_theme.textMuted; }
tui::Style stCard() { return g_theme.card; }
tui::Style stCardDim() { return g_theme.cardDim; }
tui::Style stPromptCard() { return g_theme.promptCard; }
tui::Style stPromptDim() { return g_theme.promptDim; }
tui::Style stRailCard() { return g_theme.railCard; }
tui::Style stRailPrompt() { return g_theme.railPrompt; }
tui::Style stRailBase() { return g_theme.railBase; }

tui::MdTheme mdTheme() { return g_theme.md; }

void enableModes(tui::Capabilities const& c, bool mouseOn) {
  using tui::platform::writeAll;
  if (!c.ansi) return;
#ifndef _WIN32
  // POSIX: input is read as a VT byte stream, so terminal-side tracking modes apply.
  if (c.mouse && mouseOn) writeAll("\x1b[?1000h\x1b[?1002h\x1b[?1006h", 24);
  if (c.bracketedPaste) writeAll("\x1b[?2004h", 8);
  if (c.focusEvents) writeAll("\x1b[?1004h", 8);
#else
  // Windows: input is read as INPUT_RECORDs (ReadConsoleInputW). On the
  // legacy conhost this already delivers MOUSE_EVENT records, so no VT modes
  // are needed (emitting ?1000h/?1006h there would route mouse events into
  // the VT byte queue instead, breaking the wheel and leaking escapes).
  //
  // Windows Terminal, however, enables its "alternate scroll" by default:
  // in the alternate screen buffer it translates the wheel into Up/Down key
  // events instead of mouse records. Requesting real mouse reporting makes
  // it deliver positioned MOUSE_EVENT records so the app can scroll the
  // conversation and step the input history by pointer location.
  char const* wt = std::getenv("WT_SESSION");
  if (wt && *wt) {
    if (c.mouse && mouseOn) writeAll("\x1b[?1000h\x1b[?1006h", 18);
    if (c.bracketedPaste) writeAll("\x1b[?2004h", 8);
    if (c.focusEvents) writeAll("\x1b[?1004h", 8);
  }
#endif
}

std::string excerpt(std::string const& s, size_t max) {
  if (s.size() <= max) return s;
  return s.substr(0, max) + "...";
}

// Truncate `s` to at most `maxCols` terminal columns, never splitting a UTF-8
// sequence (used for single-line trajectory list rows).
std::string truncCols(std::string const& s, int maxCols) {
  if (maxCols <= 0) return "";
  int col = 0;
  size_t i = 0, n = s.size();
  while (i < n) {
    size_t con = 0;
    uint32_t cp = tui::utf8Decode(s.data() + i, n - i, con);
    if (con == 0) con = 1;
    int w = (int)tui_ww::wcwidth(cp);
    if (w < 0) w = 1;
    if (col + w > maxCols) break;
    col += w;
    i += con;
  }
  return s.substr(0, i);
}

// "HH:MM:SS" from epoch ms (portable localtime).
std::string fmtClock(int64_t ms) {
  time_t t = (time_t)(ms / 1000);
  std::tm tm = {};
#ifdef _WIN32
  localtime_s(&tm, &t);
#else
  localtime_r(&t, &tm);
#endif
  char buf[16];
  snprintf(buf, sizeof buf, "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
  return buf;
}

tui::Style trajStyleOf(agent::TrajKind k) {
  switch (k) {
    case agent::TrajKind::TurnStart:
    case agent::TrajKind::TurnEnd:
      return stBarBase();
    case agent::TrajKind::UserMessage:
      return stUser();
    case agent::TrajKind::Reasoning:
      return stReasoning();
    case agent::TrajKind::Assistant:
      return stAssistant();
    case agent::TrajKind::ToolCall:
      return stTool();
    case agent::TrajKind::ToolResult:
      return stToolResult();
    case agent::TrajKind::ContextNote:
      return stPrompt();
    case agent::TrajKind::Error:
      return stError();
  }
  return stAssistant();
}

// Load AGENTS.md / SKILL.md content (if present) and return it capped, ready
// to prepend to the system prompt.
std::string loadRulesText(std::string const& path) {
  std::string out;
  auto readIfExists = [&](std::string const& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return;
    std::stringstream ss;
    ss << in.rdbuf();
    std::string t = ss.str();
    if (!t.empty()) out += t;
  };
  if (!path.empty()) {
    readIfExists(path);
  } else {
    readIfExists("AGENTS.md");
  }
  readIfExists("SKILL.md");
  // Cross-session lessons memory (out/lessons.md).
  if (std::ifstream("out/lessons.md").good()) {
    std::ifstream li("out/lessons.md", std::ios::binary);
    std::stringstream lss;
    lss << li.rdbuf();
    std::string lt = lss.str();
    if (!lt.empty()) {
      if (lt.size() > 6000) {
        lt = "...(older lessons omitted)\n" + lt.substr(lt.size() - 6000);
      }
      out += "\n\nLessons from previous sessions:\n" + lt;
    }
  }
  if (out.size() > 12000) {
    out.resize(12000);
    out += "\n...[truncated]";
  }
  return out.empty() ? out : "Project rules (AGENTS.md/SKILL.md):\n" + out;
}

std::string trimStr(std::string const& s) {
  size_t b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return "";
  size_t e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}
int widthOf(std::string const& s) {
  int w = 0;
  size_t i = 0;
  while (i < s.size()) {
    size_t used = 0;
    uint32_t cp = tui::utf8Decode(s.c_str() + i, s.size() - i, used);
    if (used == 0) { i++; continue; }
    int cw = (cp >= 0x20 && cp < 0x7F) ? 1 : (int)tui_ww::wcwidth(cp);
    w += cw < 0 ? 0 : cw;
    i += used;
  }
  return w;
}
std::string clipToWidth(std::string const& s, int maxW) {
  int w = 0;
  size_t i = 0;
  while (i < s.size()) {
    size_t used = 0;
    uint32_t cp = tui::utf8Decode(s.c_str() + i, s.size() - i, used);
    if (used == 0) break;
    int cw = (cp >= 0x20 && cp < 0x7F) ? 1 : (int)tui_ww::wcwidth(cp);
    if (cw < 0) cw = 0;
    if (w + cw > maxW) break;
    w += cw;
    i += used;
  }
  return s.substr(0, i);
}

CmdDef const kCommands[] = {
    {"help", "本指引(命令与快捷键一览)", "", false},
    {"clear", "清空当前对话", "", false},
    {"new", "开始新会话", "", false},
    {"compact", "压缩上下文(减少 token 用量)", "", false},
    {"model", "切换模型(服务商随分组自动切换) NAME|编号|add|rm|fetch", "", true},
    {"theme", "切换主题 ember|ember-light|terminal|nord|gruvbox|dracula|solarized", "", true},
    {"mode", "查询/切换运行模式 auto|coder|office|design|plan|standard|minimal|ptc|creator", "", false},
    {"direction", "查询/切换方向 auto|explore|plan|build|review|deliver", "", false},
    {"think", "模型思考强度 auto|none|minimal|low|medium|high|max", "", true},
    {"mcp", "MCP 服务器连接状态", "", false},
    {"ws", "工作区: /ws list|use N|add PATH|rm N|on|off", "", true},
    {"plugin", "插件: /plugin list|add DIR|git:URL|remove N|reload", "", true},
    {"json", "切换 JSON 输出模式", "", false},
    {"provider", "弹窗配置服务商 base_url / key / 模型", "", false},
    {"settings", "设置(价格/预算/工具开关)", "Ctrl+S", false},
    {"usage", "用量与成本环", "Ctrl+U", false},
    {"metrics", "本轮 tok/s、工具调用与下一步计划", "", false},
    {"stats", "一行用量统计(写入对话)", "", false},
    {"net", "网络体检:端点连通性/延迟/错误层", "", false},
    {"tasks", "后台任务: 查看输出 / 终止", "Ctrl+B", false},
    {"trajectory", "事件轨迹查看", "Ctrl+T", false},
    {"sessions", "会话列表", "Ctrl+O", false},
    {"save", "立即保存会话到文件", "", false},
    {"copy", "复制最近回答到剪贴板(/copy all 复制全场)", "", false},
};

static_assert(sizeof(kCommands) / sizeof(kCommands[0]) == kCommandCount,
              "update app_detail::kCommandCount when the command table changes");

std::string lowerAscii(std::string const& s) {
  std::string r = s;
  for (auto& c : r)
    if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
  return r;
}

// Display width in terminal cells. Decoding first matters: the old byte
// heuristic counted a 3-byte CJK character as 6 columns, which mis-sized the
// input frame's borders and pushed the right-hand label on top of the hints.
int displayWidth(std::string const& s) {
  int w = 0;
  size_t i = 0;
  while (i < s.size()) {
    size_t con = 0;
    uint32_t cp = tui::utf8Decode(s.data() + i, s.size() - i, con);
    if (con == 0) con = 1;  // undecodable byte: count one column, advance one
    int cw = (int)tui_ww::wcwidth(cp);
    if (cw < 0) cw = 1;
    w += cw;
    i += con;
  }
  return w;
}

// Shorten `s` until it fits `max` display columns. Trims whole UTF-8
// sequences: pop_back() would cut a 3-byte CJK character in half and put a
// stray continuation byte on screen.
std::string trimDisplay(std::string s, int max) {
  while (displayWidth(s) > max && !s.empty()) {
    size_t k = s.size() - 1;
    while (k > 0 && ((unsigned char)s[k] & 0xC0) == 0x80) k--;
    s.erase(k);
  }
  return s;
}


}  // namespace app_detail

void serveEmitCommands() {
  mini::Value list = mini::Value::makeArray();
  for (auto const& c : app_detail::kCommands) {
    mini::Value row = mini::Value::makeObject();
    row.set("name", mini::Value::makeString(std::string("/") + c.name));
    row.set("desc", mini::Value::makeString(c.desc));
    row.set("key", mini::Value::makeString(c.key));
    row.set("needsArg", mini::Value::makeBool(c.needsArg));
    list.arr.push_back(row);
  }
  mini::Value o = serveEvent("commands");
  o.set("list", list);
  serveEmit(o);
}

// The empty-screen card shown instead of a wall of text: wordmark, what it is
// connected to, and the handful of keys worth knowing. Only shown when the
// conversation has nothing in it, so resuming a session stays clean.


App::~App() {
  busy_ = false;
  if (worker_.joinable()) worker_.join();
  // Background tasks outlive turns, not the App: their completion callback
  // captures `this`, so stop them (and reap child processes) before teardown.
  backgroundRunner().setNotifier(nullptr);
  backgroundRunner().shutdown();
  // Same for the delegation callbacks: they capture `this` and are process
  // globals, so a second App in the same process must not reach a dead one.
  setSubagentEventCallback(nullptr);
  setSubagentCallback(nullptr);
  setSubagentParallelCallback(nullptr);
}


}  // namespace agent
