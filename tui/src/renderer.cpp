#include "tui/renderer.hpp"
#include "tui/platform.hpp"
#include "tui/utf8.hpp"
#include "wcwidth.hpp"
#include <cstdio>
#include <cstring>

namespace tui {

void Out::putInt(int n) {
  char tmp[16];
  char* p = tmp + sizeof(tmp);
  if (n == 0) {
    *--p = '0';
    buf_.append(p, (size_t)(tmp + sizeof(tmp) - p));
    return;
  }
  bool neg = n < 0;
  unsigned u = neg ? (unsigned)(-(n + 1)) + 1 : (unsigned)n;
  while (u) {
    *--p = (char)('0' + u % 10);
    u /= 10;
  }
  if (neg) *--p = '-';
  buf_.append(p, (size_t)(tmp + sizeof(tmp) - p));
}

void Out::putUtf8(uint32_t cp) { utf8Append(buf_, cp); }

Renderer::Renderer(Capabilities const& caps) : caps_(caps) {}

void Renderer::frame(Out& out, Screen& screen) {
  out.clear();
  int y = screen.firstDirtyRow(0);
  if (y < 0) {
    // No dirty rows: emit nothing and do not touch the tracked style state.
    // The terminal's last row still carries the previous frame's bg, and the
    // next frame's first setStyle(plain) will produce a real reset.
    return;
  }
  // Wrap the entire frame in DEC synchronized output (mode 2026) + autowrap
  // off (mode 7). Without 2026, terminals that read the socket mid-frame show
  // a half-painted screen (visible tearing/flicker during streaming); without
  // disabling autowrap, writing the bottom-right cell scrolls the entire
  // screen up by one row in some terminals, which looks like a sudden UI
  // jump. Both modes are no-ops on terminals that don't implement them.
  if (caps_.ansi) {
    out.puts("\x1b[?2026h\x1b[?7l");
  }
  while (y >= 0) {
    emitRow(out, screen, y);
    y = screen.firstDirtyRow(y + 1);
  }
  if (caps_.ansi) {
    out.puts("\x1b[?7h\x1b[?2026l");
  }
  screen.clearDirty();
  curX_ = -1;
  curY_ = -1;
  // Intentionally do NOT reset cur_ to plain here. The terminal still carries
  // whatever the previous frame's last row left active (e.g. the status bar's
  // background). Keeping cur_ lets the next frame's first setStyle(plain) emit
  // the real reset (ESC[39m/ESC[49m/ESC[0m); otherwise rows painted in later
  // frames would inherit that leftover background (the classic "rows get dark
  // like selected text" scroll glitch).
}

void Renderer::moveTo(Out& out, int x, int y) const {
  out.puts("\x1b[");
  out.putInt(y + 1);
  out.put(';');
  out.putInt(x + 1);
  out.put('H');
}

void Renderer::present(Out& out, Screen& screen, int cursorX, int cursorY) {
  frame(out, screen);
  platform::writeAll(out.data(), out.size());
  platform::flush();
  if (cursorX >= 0 && cursorY >= 0) {
    // Park the physical cursor where the app wants it (the frame write jumped
    // it across every dirty row), then make it visible again.
    char tmp[24];
    int n = snprintf(tmp, sizeof tmp, "\x1b[%d;%dH", cursorY + 1, cursorX + 1);
    platform::writeAll(tmp, (size_t)n);
    platform::showCursor();
    curX_ = cursorX;
    curY_ = cursorY;
  }
}

namespace {
inline int glyphWidth(uint32_t cp) { return tui::charWidth(cp); }
}  // namespace

int paletteIndexTo16(int idx);   // defined near rgbTo16 below
int nearestAnsi16(Color c);      // memoized nearest-ANSI-16 (free fn, shared)

void Renderer::emitRow(Out& out, Screen& s, int y) {
  int cols = s.cols();
  // Find the last column that actually carries a glyph / style. Everything
  // past L is blank, so we never have to visit or re-paint it.
  int L = -1;
  for (int x = 0; x < cols; x++) {
    Cell const& c = s.cell(x, y);
    if (c.ch != 0 || c.cont != 0 || c.st.v != 0) L = x;
  }
  int x0, x1;
  s.rowDirtyRange(y, x0, x1);
  if (x0 < 0) x0 = 0;
  if (x1 >= cols) x1 = cols - 1;
  if (x1 < x0) x1 = x0;
  // Widen the start left if a wide glyph straddles the boundary (the previous
  // half is the unchanged prefix, but it still needs to be re-painted so the
  // terminal doesn't keep a half-clipped glyph). put() also clears a now-stale
  // wide first half when the second half is overwritten, so this only catches
  // the unchanged-prefix case.
  if (x0 > 0) {
    Cell const& C = s.cell(x0, y);
    Cell const& Lc = s.cell(x0 - 1, y);
    if (C.cont || (Lc.ch != 0 && glyphWidth(Lc.ch) == 2)) x0--;
  }
  // Position the cursor, preferring CR + CUD(1) when the previous row was just
  // painted. The tracked position must mirror the real terminal cursor, or the
  // short move lands on the wrong row.
  auto positionAt = [&](int col) {
    if (curY_ >= 0 && curY_ == y - 1) {
      out.put('\r');
      out.puts("\x1b[B");
      curX_ = 0;
    } else {
      moveTo(out, col, y);
      curX_ = col;
    }
    if (col > 0 && curX_ != col) {
      out.puts("\x1b[");
      out.putInt(col + 1);
      out.put('G');
      curX_ = col;
    }
  };
  // Nothing to paint from x0 on: place the cursor and erase the tail. The
  // erased cells are transparent blanks in the screen buffer, so one EL is
  // both correct and cheaper than writing spaces.
  if (L < 0 || x0 > L) {
    positionAt(x0);
    setStyle(out, Style::plain());
    out.puts("\x1b[K");
    curX_ = x0;
    curY_ = y;
    return;
  }
  int const paintEnd = std::min(x1, L);
  positionAt(x0);
  setStyle(out, Style::plain());
  int cur = x0;
  for (int x = x0; x <= paintEnd; x++) {
    Cell const& c = s.cell(x, y);
    if (c.cont) continue;
    if (c.ch == 0) {
      setStyle(out, c.st);
      out.put(' ');
      cur = x + 1;
      continue;
    }
    int w = glyphWidth(c.ch);
    if (w != 0) setStyle(out, c.st);
    out.putUtf8(c.ch);
    int const adv = (w == 2) ? 2 : 1;
    cur = x + adv;
    if (w == 2) x++;  // skip the continuation cell
  }
  // The dirty range reached past the last glyph, i.e. a blank tail that used
  // to hold something. Erase it; cells beyond L are always transparent, so a
  // plain EL cannot wipe a card background or an untouched glyph.
  if (x1 > L) {
    setStyle(out, Style::plain());
    out.puts("\x1b[K");
  }
  curX_ = cur;
  curY_ = y;
}

void Renderer::setStyle(Out& out, Style st) {
  if (st.v == cur_.v) return;
  // Attribute diff: emit only the changed attributes. Specific "off" codes
  // (22/23/24/...) leave colors untouched, so no full SGR reset is needed —
  // a full repaint used to re-emit the reset plus every attribute.
  uint8_t na = st.attrs();
  uint8_t ca = cur_.attrs();
  if (na != ca) {
    struct AttrCode { uint8_t bit; char const* off; char const* on; };
    static AttrCode const kAttrs[] = {
        {AttrBold, "\x1b[22m", "\x1b[1m"},      {AttrDim, "\x1b[22m", "\x1b[2m"},
        {AttrItalic, "\x1b[23m", "\x1b[3m"},    {AttrUnderline, "\x1b[24m", "\x1b[4m"},
        {AttrBlink, "\x1b[25m", "\x1b[5m"},     {AttrReverse, "\x1b[27m", "\x1b[7m"},
        {AttrStrike, "\x1b[29m", "\x1b[9m"},
    };
    for (auto const& a : kAttrs)
      if ((ca & a.bit) && !(na & a.bit)) out.puts(a.off);
    for (auto const& a : kAttrs)
      if ((na & a.bit) && !(ca & a.bit)) out.puts(a.on);
  }
  Color fg = st.fgColor();
  Color bg = st.bgColor();
  if (fg != cur_.fgColor()) emitFg(out, fg);
  if (bg != cur_.bgColor()) emitBg(out, bg);
  cur_ = st;
}

void Renderer::setStyleRaw(Out& out, Style st) { setStyle(out, st); }

void Renderer::emitFg(Out& out, Color c) {
  if (caps_.colorBits <= 0 || c.mode() == 0) {
    out.puts("\x1b[39m");
    return;
  }
  if (c.mode() == 1) {
    if (caps_.colorBits < 8) {  // 16-color: quantize the palette RGB to nearest ANSI
      out.puts("\x1b[");
      out.putInt(paletteIndexTo16(c.index()));
      out.put('m');
      return;
    }
    out.puts("\x1b[38;5;");
    out.putInt(c.index());
    out.put('m');
    return;
  }
  // truecolor
  if (caps_.colorBits >= 24) {
    out.puts("\x1b[38;2;");
    out.putInt(c.r());
    out.put(';');
    out.putInt(c.g());
    out.put(';');
    out.putInt(c.b());
    out.put('m');
    return;
  }
  if (caps_.colorBits >= 8) {
    out.puts("\x1b[38;5;");
    out.putInt(rgbTo256(c));
    out.put('m');
    return;
  }
  // 16-color: nearest base/bright SGR fg (rgbTo16 returns 30..37 or 90..97)
  out.puts("\x1b[");
  out.putInt(rgbTo16(c));
  out.put('m');
}

void Renderer::emitBg(Out& out, Color c) {
  if (caps_.colorBits <= 0 || c.mode() == 0) {
    out.puts("\x1b[49m");
    return;
  }
  if (c.mode() == 1) {
    if (caps_.colorBits < 8) {  // 16-color: quantize the palette RGB to nearest ANSI
      out.puts("\x1b[");
      out.putInt(paletteIndexTo16(c.index()) + 10);
      out.put('m');
      return;
    }
    out.puts("\x1b[48;5;");
    out.putInt(c.index());
    out.put('m');
    return;
  }
  if (caps_.colorBits >= 24) {
    out.puts("\x1b[48;2;");
    out.putInt(c.r());
    out.put(';');
    out.putInt(c.g());
    out.put(';');
    out.putInt(c.b());
    out.put('m');
    return;
  }
  if (caps_.colorBits >= 8) {
    out.puts("\x1b[48;5;");
    out.putInt(rgbTo256(c));
    out.put('m');
    return;
  }
  // 16-color: nearest base/bright SGR bg (rgbTo16 returns fg code; +10 -> bg)
  out.puts("\x1b[");
  out.putInt(rgbTo16(c) + 10);
  out.put('m');
}

// Standard xterm 256-color palette entry as RGB (shared by quantization).
void palette256Rgb(int i, int& r, int& g, int& b) {
  static int const kBasic[16][3] = {
      {0, 0, 0}, {128, 0, 0}, {0, 128, 0}, {128, 128, 0},
      {0, 0, 128}, {128, 0, 128}, {0, 128, 128}, {192, 192, 192},
      {128, 128, 128}, {255, 0, 0}, {0, 255, 0}, {255, 255, 0},
      {0, 0, 255}, {255, 0, 255}, {0, 255, 255}, {255, 255, 255},
  };
  if (i < 16) {
    r = kBasic[i][0];
    g = kBasic[i][1];
    b = kBasic[i][2];
    return;
  }
  if (i < 232) {  // 6x6x6 cube: levels 0, 95, 135, 175, 215, 255
    static int const kLev[6] = {0, 95, 135, 175, 215, 255};
    int n = i - 16;
    r = kLev[n / 36];
    g = kLev[(n / 6) % 6];
    b = kLev[n % 6];
    return;
  }
  r = g = b = 8 + (i - 232) * 10;  // 24-step gray ramp
}

// Nearest of the 16 ANSI colors for a 256-palette index. The old mapping
// (`index % 8` + bright bit) collapsed indices 16-255 onto wrong colors.
int paletteIndexTo16(int idx) {
  if (idx < 16) return (idx < 8) ? 30 + idx : 90 + (idx - 8);
  int r, g, b;
  palette256Rgb(idx, r, g, b);
  return nearestAnsi16(Color::rgb(r, g, b));
}

// Map a truecolor to the nearest of the 16 ANSI colors (SGR 30..37 / 90..97),
// memoized: the 15-bit RGB key space is small enough for a direct table.
int nearestAnsi16(Color c) {
  static uint8_t m[32768];
  static bool const inited = (std::memset(m, 0xFF, sizeof m), true);
  (void)inited;
  // Color::r()/g()/b() are 8-bit; the 32768-entry cache must be keyed by
  // 5-bit channels (r5/g5/b5), otherwise 8-bit r overflows uint16_t and
  // indexes past the array, returning arbitrary palette entries.
  uint16_t key = (uint16_t)((c.r5() << 10) | (c.g5() << 5) | c.b5());
  uint8_t& slot = m[key];
  if (slot == 0xFF) {
    static int const kBasic[16][3] = {
        {0, 0, 0}, {128, 0, 0}, {0, 128, 0}, {128, 128, 0},
        {0, 0, 128}, {128, 0, 128}, {0, 128, 128}, {192, 192, 192},
        {128, 128, 128}, {255, 0, 0}, {0, 255, 0}, {255, 255, 0},
        {0, 0, 255}, {255, 0, 255}, {0, 255, 255}, {255, 255, 255},
    };
    int best = 0;
    long bestD = 0x7FFFFFFF;
    int r = c.r(), g = c.g(), b = c.b();
    for (int i = 0; i < 16; i++) {
      long dr = r - kBasic[i][0], dg = g - kBasic[i][1], db = b - kBasic[i][2];
      long d = dr * dr + dg * dg + db * db;
      if (d < bestD) { bestD = d; best = i; }
    }
    slot = (uint8_t)((best < 8) ? 30 + best : 90 + (best - 8));
  }
  return slot;
}

int Renderer::rgbTo16(Color c) { return nearestAnsi16(c); }

// Map a truecolor to the nearest entry in the standard 256-color cube + gray ramp.
int Renderer::rgbTo256(Color c) {
  // Memoized like rgbTo16: the 15-bit RGB key space fits a direct table.
  static uint8_t m[32768];
  static bool const inited = (std::memset(m, 0xFF, sizeof m), true);
  (void)inited;
  // Color::r()/g()/b() are 8-bit; the 32768-entry cache must be keyed by
  // 5-bit channels (r5/g5/b5), otherwise 8-bit r overflows uint16_t and
  // indexes past the array, returning arbitrary palette entries.
  uint16_t key = (uint16_t)((c.r5() << 10) | (c.g5() << 5) | c.b5());
  if (m[key] == 0xFF) {
    int r = c.r(), g = c.g(), b = c.b();
    // Gray ramp approximation: if channels are close, use gray. The 24 grays
    // start at index 8 with step 10 (10*23 = 230, 232+23 = 255), so we want
    // idx = round((r - 8) / 10). All math is integer.
    int rg = r - g, gb = g - b;
    if (rg < 12 && rg > -12 && gb < 12 && gb > -12) {
      // idx = round((r - 8) / 10); the gray ramp runs 232..255 (step 10).
      int idx = ((r - 8) * 23 + 115) / 230;
      if (idx < 0) idx = 0;
      if (idx > 23) idx = 23;
      m[key] = (uint8_t)(232 + idx);
    } else {
      // 6-step color cube: ri = round(r / 51) (255 / 5 = 51).
      int ri = (r * 5 + 127) / 255;
      int gi = (g * 5 + 127) / 255;
      int bi = (b * 5 + 127) / 255;
      if (ri > 5) ri = 5;
      if (gi > 5) gi = 5;
      if (bi > 5) bi = 5;
      m[key] = (uint8_t)(16 + 36 * ri + 6 * gi + bi);
    }
  }
  return m[key];
}

}  // namespace tui
