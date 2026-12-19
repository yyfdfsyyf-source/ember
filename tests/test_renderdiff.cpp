// Incremental-rendering contract: replay the renderer's ANSI output into a
// small virtual terminal and require that terminal to equal the Screen after
// every frame. A diff renderer may only skip a cell if the terminal really
// still shows what the Screen holds there, so a lost background or a clipped
// wide glyph has to fail this test.
#include "tui/tui.hpp"
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

static int failures = 0;
static int checks = 0;

#define CHECK(cond)                                                       \
  do {                                                                    \
    checks++;                                                             \
    if (!(cond)) {                                                        \
      failures++;                                                         \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
    }                                                                     \
  } while (0)

namespace {

struct VC {
  uint32_t ch = 0;
  uint8_t cont = 0;
  tui::Color fg = tui::Color::def();
  tui::Color bg = tui::Color::def();
};

// Just enough of a terminal to hold cells: CUP/CHA/CUD, EL, SGR colors and
// UTF-8 glyphs (with wide-glyph half-cell erasing, as real terminals do).
class VTerm {
 public:
  VTerm(int cols, int rows) : cols_(cols), rows_(rows) {
    cells_.assign((size_t)cols * rows, VC{});
  }

  int cols() const { return cols_; }
  int rows() const { return rows_; }
  VC const& at(int x, int y) const { return cells_[(size_t)y * cols_ + x]; }

  void resize(int cols, int rows) {
    std::vector<VC> next((size_t)cols * rows);
    for (int y = 0; y < rows && y < rows_; y++)
      for (int x = 0; x < cols && x < cols_; x++)
        next[(size_t)y * cols + x] = cells_[(size_t)y * cols_ + x];
    cols_ = cols;
    rows_ = rows;
    cells_ = std::move(next);
  }

  // A real terminal drops everything when the app re-enters the alt screen or
  // the emulator reflows; the app answers a resize with a full repaint.
  void clearAll() { cells_.assign(cells_.size(), VC{}); }

  void feed(std::string const& b) {
    size_t i = 0;
    while (i < b.size()) {
      unsigned char c = (unsigned char)b[i];
      if (c == 0x1b) {
        if (i + 1 >= b.size()) break;
        if (b[i + 1] != '[') { i += 2; continue; }
        i += 2;
        bool priv = false;
        if (i < b.size() && b[i] == '?') { priv = true; i++; }
        std::vector<int> ps;
        int cur = -1;
        while (i < b.size()) {
          char ch = b[i];
          if (ch >= '0' && ch <= '9') {
            if (cur < 0) cur = 0;
            cur = cur * 10 + (ch - '0');
          } else if (ch == ';') {
            ps.push_back(cur < 0 ? 0 : cur);
            cur = -1;
          } else {
            break;
          }
          i++;
        }
        if (cur >= 0) ps.push_back(cur);
        if (i >= b.size()) break;
        char fin = b[i++];
        if (!priv) csi(ps, fin);
        continue;
      }
      if (c == '\r') { col_ = 0; i++; continue; }
      if (c == '\n') { row_++; col_ = 0; i++; continue; }
      size_t used = 0;
      uint32_t cp = tui::utf8Decode(b.data() + i, b.size() - i, used);
      if (used == 0) used = 1;
      i += used;
      writeGlyph(cp);
    }
  }

  // Compare the emulated screen with the cell buffer the renderer diffed from.
  bool sameAs(tui::Screen const& s, std::string& why) const {
    char buf[160];
    if (s.cols() != cols_ || s.rows() != rows_) {
      std::snprintf(buf, sizeof buf, "size %dx%d vs %dx%d", cols_, rows_, s.cols(), s.rows());
      why = buf;
      return false;
    }
    for (int y = 0; y < rows_; y++) {
      for (int x = 0; x < cols_; x++) {
        VC const& m = at(x, y);
        tui::Cell const& c = s.cell(x, y);
        if (m.cont != c.cont) {
          std::snprintf(buf, sizeof buf, "(%d,%d) cont term=%u screen=%u", x, y, m.cont, c.cont);
          why = buf;
          return false;
        }
        if (c.cont) continue;
        uint32_t mch = (m.ch == ' ') ? 0 : m.ch;
        uint32_t sch = (c.ch == ' ') ? 0 : c.ch;
        if (mch != sch) {
          std::snprintf(buf, sizeof buf, "(%d,%d) ch term=U+%04X screen=U+%04X", x, y, mch, sch);
          why = buf;
          return false;
        }
        if (m.bg.v != c.st.bgColor().v) {
          std::snprintf(buf, sizeof buf, "(%d,%d) bg term=%04X screen=%04X", x, y, m.bg.v,
                        c.st.bgColor().v);
          why = buf;
          return false;
        }
        if (sch && m.fg.v != c.st.fgColor().v) {
          std::snprintf(buf, sizeof buf, "(%d,%d) fg term=%04X screen=%04X", x, y, m.fg.v,
                        c.st.fgColor().v);
          why = buf;
          return false;
        }
      }
    }
    return true;
  }

 private:
  void clearCell(int x, int y) {
    if (x < 0 || x >= cols_ || y < 0 || y >= rows_) return;
    VC& v = cells_[(size_t)y * cols_ + x];
    v.ch = 0;
    v.cont = 0;
    v.fg = curFg_;
    v.bg = curBg_;
  }

  void writeGlyph(uint32_t cp) {
    if (row_ < 0 || row_ >= rows_) return;
    int w = tui::charWidth(cp);
    if (col_ < 0) col_ = 0;
    if (col_ >= cols_) { col_ += w; return; }  // autowrap off
    size_t idx = (size_t)row_ * cols_ + col_;
    // Overwriting the right half of a wide glyph makes its left half blank.
    if (cells_[idx].cont && col_ > 0) {
      VC& l = cells_[idx - 1];
      l.ch = 0;
      l.cont = 0;
      l.fg = curFg_;
      l.bg = curBg_;
    }
    // ... and overwriting its left half drops the right half.
    if (cells_[idx].ch && tui::charWidth(cells_[idx].ch) == 2 && col_ + 1 < cols_) {
      VC& r = cells_[idx + 1];
      r.ch = 0;
      r.cont = 0;
      r.fg = curFg_;
      r.bg = curBg_;
    }
    // A wide glyph that takes this cell and the next one also replaces a wide
    // glyph starting at the next cell: its own continuation has to go too
    // (xterm replaces the whole character when its placeholder is reused).
    if (w == 2 && col_ + 2 < cols_ && cells_[idx + 1].ch &&
        tui::charWidth(cells_[idx + 1].ch) == 2) {
      VC& nn = cells_[idx + 2];
      if (nn.cont) {
        nn.ch = 0;
        nn.cont = 0;
        nn.fg = curFg_;
        nn.bg = curBg_;
      }
    }
    VC& v = cells_[idx];
    v.ch = cp;
    v.cont = 0;
    v.fg = curFg_;
    v.bg = curBg_;
    if (w == 2 && col_ + 1 < cols_) {
      VC& r = cells_[idx + 1];
      r.ch = 0;
      r.cont = 1;
      r.fg = curFg_;
      r.bg = curBg_;
    } else if (col_ + 1 < cols_ && cells_[idx + 1].cont) {
      VC& r = cells_[idx + 1];
      r.ch = 0;
      r.cont = 0;
      r.fg = curFg_;
      r.bg = curBg_;
    }
    col_ += w;
  }

  void csi(std::vector<int> const& ps, char fin) {
    auto p = [&](size_t i, int def) {
      if (i >= ps.size() || ps[i] <= 0) return def;
      return ps[i];
    };
    switch (fin) {
      case 'H':
      case 'f':
        row_ = p(0, 1) - 1;
        col_ = p(1, 1) - 1;
        break;
      case 'A': row_ -= p(0, 1); break;
      case 'B': row_ += p(0, 1); break;
      case 'C': col_ += p(0, 1); break;
      case 'D': col_ -= p(0, 1); break;
      case 'G': col_ = p(0, 1) - 1; break;
      case 'K': {
        int mode = ps.empty() ? 0 : ps[0];
        int from = mode == 1 ? 0 : col_;
        int to = mode == 2 ? cols_ - 1 : cols_ - 1;
        if (mode == 1) to = col_;
        for (int x = from; x <= to; x++) clearCell(x, row_);
        break;
      }
      case 'J': {
        int mode = ps.empty() ? 0 : ps[0];
        if (mode == 2 || mode == 3) {
          for (int y = 0; y < rows_; y++)
            for (int x = 0; x < cols_; x++) clearCell(x, y);
        }
        break;
      }
      case 'm': sgr(ps); break;
      default: break;
    }
  }

  void sgr(std::vector<int> const& ps) {
    if (ps.empty()) {
      curFg_ = tui::Color::def();
      curBg_ = tui::Color::def();
      return;
    }
    for (size_t i = 0; i < ps.size();) {
      int p = ps[i];
      if (p == 0) {
        curFg_ = tui::Color::def();
        curBg_ = tui::Color::def();
        i++;
      } else if (p == 39) {
        curFg_ = tui::Color::def();
        i++;
      } else if (p == 49) {
        curBg_ = tui::Color::def();
        i++;
      } else if (p == 38 || p == 48) {
        tui::Color c = tui::Color::def();
        if (i + 4 < ps.size() && ps[i + 1] == 2) {
          c = tui::Color::rgb((uint8_t)ps[i + 2], (uint8_t)ps[i + 3], (uint8_t)ps[i + 4]);
          i += 5;
        } else if (i + 2 < ps.size() && ps[i + 1] == 5) {
          c = tui::Color::index((uint8_t)ps[i + 2]);
          i += 3;
        } else {
          i += 2;
        }
        if (p == 38) curFg_ = c;
        else curBg_ = c;
      } else {
        i++;  // bold/dim/... do not affect the cell contract here
      }
    }
  }

  int cols_, rows_;
  std::vector<VC> cells_;
  int col_ = 0, row_ = 0;
  tui::Color curFg_ = tui::Color::def();
  tui::Color curBg_ = tui::Color::def();
};

// One frame through the renderer into the emulator, then compare.
static bool step(tui::Renderer& r, tui::Screen& s, VTerm& vt, tui::Out& out, std::string& why) {
  out.clear();
  r.frame(out, s);
  vt.feed(out.str());
  return vt.sameAs(s, why);
}

static std::string rowText(tui::Screen const& s, int y) {
  std::string o;
  for (int x = 0; x < s.cols(); x++) {
    tui::Cell const& c = s.cell(x, y);
    if (c.cont) continue;
    o += c.ch ? (char)(c.ch < 0x80 ? c.ch : '#') : ' ';
  }
  return o;
}

static void dumpDiff(tui::Screen const& s, std::string const& why) {
  std::printf("  mismatch: %s\n", why.c_str());
  for (int y = 0; y < s.rows(); y++) std::printf("  |%s|\n", rowText(s, y).c_str());
}

static void test_partial_repaint_keeps_card() {
  tui::Capabilities caps;
  caps.colorBits = 24;
  caps.ansi = true;
  tui::Screen s;
  s.resize(16, 3);
  tui::Renderer r(caps);
  tui::Out out;
  VTerm vt(16, 3);
  std::string why;

  tui::Style card = tui::Style::plain().fg(tui::Color::rgb(238, 238, 238))
                        .bg(tui::Color::rgb(20, 20, 20));
  s.fill(tui::Rect(0, 0, 16, 1), tui::Cell{0, card});
  s.putText(2, 0, "hello", card);
  CHECK(step(r, s, vt, out, why));
  if (!why.empty()) dumpDiff(s, why);
  why.clear();

  // Touch one cell in the middle: everything right of it is unchanged and must
  // survive the diff, including the card background's blank tail.
  s.put(3, 0, 'E', card);
  CHECK(step(r, s, vt, out, why));
  if (!why.empty()) dumpDiff(s, why);
  why.clear();

  // Retracting the text must still clear the old tail (there the EL is right).
  s.fill(tui::Rect(0, 0, 16, 1), tui::Cell{0, card});
  s.putText(2, 0, "h", card);
  CHECK(step(r, s, vt, out, why));
  if (!why.empty()) dumpDiff(s, why);
}

static void test_wide_glyph_tail() {
  tui::Capabilities caps;
  caps.colorBits = 24;
  caps.ansi = true;
  tui::Screen s;
  s.resize(12, 2);
  tui::Renderer r(caps);
  tui::Out out;
  VTerm vt(12, 2);
  std::string why;

  tui::Style st = tui::Style::plain().fg(tui::Color::rgb(230, 230, 230));
  s.putText(1, 0, "a\xE4\xB8\x80\xE4\xB8\x81" "b", st);  // a, two CJK, b
  CHECK(step(r, s, vt, out, why));
  if (!why.empty()) dumpDiff(s, why);
  why.clear();

  s.putText(1, 0, "ab", st);
  CHECK(step(r, s, vt, out, why));
  if (!why.empty()) dumpDiff(s, why);
}

// One frame through the renderer, then compare. When parkX/parkY are >= 0 the
// app-style "park the cursor on the input line" step is emulated too: the
// physical cursor moves (so the renderer's tracked position has to follow) but
// the cells do not change.
static bool stepParked(tui::Renderer& r, tui::Screen& s, VTerm& vt, tui::Out& out,
                       int parkX, int parkY, std::string& why) {
  out.clear();
  r.frame(out, s);
  vt.feed(out.str());
  if (parkX >= 0 && parkY >= 0) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "\x1b[%d;%dH", parkY + 1, parkX + 1);
    vt.feed(buf);
    r.noteCursor(parkX, parkY);
  }
  return vt.sameAs(s, why);
}

// The app parks the cursor on the input line after every frame. A later frame
// that starts on the row below the parked cursor must not take the "previous
// row" shortcut, or it paints one row too low.
static void test_parked_cursor_adjacency() {
  tui::Capabilities caps;
  caps.colorBits = 24;
  caps.ansi = true;
  tui::Screen s;
  s.resize(12, 6);
  tui::Renderer r(caps);
  tui::Out out;
  VTerm vt(12, 6);
  std::string why;
  tui::Style st = tui::Style::plain().fg(tui::Color::rgb(230, 230, 230));

  s.putText(0, 0, "hello", st);
  CHECK(stepParked(r, s, vt, out, 2, 4, why));  // cursor parked on row 4
  if (!why.empty()) dumpDiff(s, why);
  why.clear();

  // Only the row under the parked cursor changes: that is exactly the row an
  // unchecked CR+CUD(1) would skip and paint over instead.
  s.putText(0, 5, "world", st);
  CHECK(stepParked(r, s, vt, out, 2, 4, why));
  if (!why.empty()) dumpDiff(s, why);
  why.clear();

  s.putText(0, 1, "abc", st);
  CHECK(stepParked(r, s, vt, out, 2, 4, why));
  if (!why.empty()) dumpDiff(s, why);
}

// Random cell-buffer edits and resizes: every frame's diff has to converge the
// terminal, including the blank tail of card rows and wide-glyph halves.
static void fuzzOnce(unsigned seed, int steps) {
  tui::Capabilities caps;
  caps.colorBits = 24;
  caps.ansi = true;
  int W = 14, H = 5;
  tui::Screen s;
  s.resize(W, H);
  tui::Renderer r(caps);
  tui::Out out;
  VTerm vt(W, H);
  std::string why;

  tui::Style styles[] = {
      tui::Style::plain(),
      tui::Style::plain().fg(tui::Color::rgb(255, 100, 100)),
      tui::Style::plain().bg(tui::Color::rgb(20, 20, 20)),
      tui::Style::plain().fg(tui::Color::rgb(90, 156, 245)).bg(tui::Color::rgb(20, 20, 20)),
  };
  char const* texts[] = {"abc", "x y", "\xE4\xB8\x80\xE4\xB8\x81", "a\xE4\xB8\x80" "b", "  ", ""};

  std::mt19937 rng(seed);
  auto rnd = [&](int n) { return (int)(rng() % (unsigned)n); };
  for (int stepNo = 0; stepNo < steps; stepNo++) {
    if (stepNo > 0 && rnd(40) == 0) {
      // Resize: the cell grid is reallocated (everything blank), while the
      // terminal keeps its old cells. A full repaint must converge the two.
      W = 6 + rnd(16);
      H = 2 + rnd(7);
      s.resize(W, H);
      vt.resize(W, H);
    } else {
      switch (rnd(5)) {
        case 0: {
          int x = rnd(W), y = rnd(H), w = 1 + rnd(W - x), h = 1 + rnd(H - y);
          s.fill(tui::Rect(x, y, w, h), tui::Cell{0, styles[rnd(4)]});
          break;
        }
        case 1:
          s.putText(rnd(W), rnd(H), texts[rnd(6)], styles[rnd(4)]);
          break;
        case 2:
          s.put(rnd(W), rnd(H), (uint32_t)(0x20 + rnd(95)), styles[rnd(4)]);
          break;
        case 3:
          // wide glyphs, occasionally at the last column
          s.put(rnd(W), rnd(H), 0x4E00, styles[rnd(4)]);
          break;
        default:
          s.put(rnd(W), rnd(H), 0, styles[rnd(4)]);
          break;
      }
    }
    int const parkX = (rnd(3) == 0) ? rnd(W) : -1;
    int const parkY = (parkX >= 0) ? rnd(H) : -1;
    why.clear();
    if (!stepParked(r, s, vt, out, parkX, parkY, why)) {
      std::printf("fuzz seed %u step %d: %s\n", seed, stepNo, why.c_str());
      dumpDiff(s, why);
      for (int y = 0; y < H; y++) {
        std::printf("  row %d cells:", y);
        for (int x = 0; x < W; x++) {
          tui::Cell const& c = s.cell(x, y);
          std::printf(" [%d:%c%u]", x, c.ch ? (char)(c.ch < 128 ? c.ch : '#') : '.', c.cont);
        }
        std::printf("\n");
        std::printf("  term %d     :", y);
        for (int x = 0; x < W; x++) {
          VC const& v = vt.at(x, y);
          std::printf(" [%d:%c%u]", x, v.ch ? (char)(v.ch < 128 ? v.ch : '#') : '.', v.cont);
        }
        std::printf("\n");
      }
      CHECK(false);
      return;
    }
  }
  CHECK(true);

  // A frame with nothing dirty must emit nothing at all.
  out.clear();
  r.frame(out, s);
  CHECK(out.size() == 0);
}

static void test_fuzz() {
  for (unsigned seed : {1u, 7u, 20241213u, 424242u, 998877u}) fuzzOnce(seed, 500);
}

}  // namespace

int main() {
  test_partial_repaint_keeps_card();
  test_wide_glyph_tail();
  test_parked_cursor_adjacency();
  test_fuzz();
  if (failures == 0) std::printf("renderdiff: OK (%d checks)\n", checks);
  else std::printf("renderdiff: %d failure(s) of %d checks\n", failures, checks);
  return failures == 0 ? 0 : 1;
}
