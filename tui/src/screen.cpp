#include "tui/screen.hpp"
#include "tui/utf8.hpp"
#include "wcwidth.hpp"
#include <algorithm>
#include <cstring>

namespace tui {

void Screen::resize(int cols, int rows) {
  if (cols <= 0) cols = 1;
  if (rows <= 0) rows = 1;
  if (cols == cols_ && rows == rows_) return;
  cols_ = cols;
  rows_ = rows;
  cells_.assign((size_t)cols * rows, Cell{});
  dirty_.assign((size_t)rows, 1);
  dmin_.assign((size_t)rows, 0);
  dmax_.assign((size_t)rows, cols - 1);
}

void Screen::clearAll() {
  std::fill(cells_.begin(), cells_.end(), Cell{});
  std::fill(dirty_.begin(), dirty_.end(), 1);
  std::fill(dmin_.begin(), dmin_.end(), 0);
  std::fill(dmax_.begin(), dmax_.end(), cols_ - 1);
}

void Screen::extendDirty(int y, int x0, int x1) {
  dirty_[y] = 1;
  if (x0 < dmin_[y]) dmin_[y] = x0;
  if (x1 > dmax_[y]) dmax_[y] = x1;
}

static int glyphWidth(uint32_t ch) {
  return (ch >= 0x20 && ch < 0x7F) ? 1 : (int)tui_ww::wcwidth(ch);
}

void Screen::fill(Rect const& r, Cell c) {
  int x0 = std::max(r.x, 0);
  int y0 = std::max(r.y, 0);
  int x1 = std::min(r.x + r.w, cols_);
  int y1 = std::min(r.y + r.h, rows_);
  if (x0 >= x1) return;
  for (int y = y0; y < y1; y++) {
    int rmin = cols_, rmax = -1;
    // A wide glyph that straddles the left or right edge of the rect keeps one
    // half outside the filled area. Clear that half: the grid must never hold
    // a lone lead or a dangling continuation cell, because the renderer skips
    // continuation cells and would otherwise paint half a glyph.
    if (x0 > 0) {
      auto& L = cells_[(size_t)y * cols_ + x0 - 1];
      if (cells_[(size_t)y * cols_ + x0].cont &&
          (L.ch != 0 || L.cont != 0 || L.st.v != Style::plain().v)) {
        L = Cell{};
        if (x0 - 1 < rmin) rmin = x0 - 1;
        if (x0 - 1 > rmax) rmax = x0 - 1;
      }
    }
    {
      int const ex = x1 - 1;
      auto& last = cells_[(size_t)y * cols_ + ex];
      if (ex + 1 < cols_ && last.ch != 0 && glyphWidth(last.ch) == 2) {
        auto& R = cells_[(size_t)y * cols_ + ex + 1];
        if (R.cont) {
          R = Cell{};
          if (ex + 1 < rmin) rmin = ex + 1;
          if (ex + 1 > rmax) rmax = ex + 1;
        }
      }
    }
    for (int x = x0; x < x1; x++) {
      auto& cc = cells_[(size_t)y * cols_ + x];
      if (cc.ch != c.ch || cc.st.v != c.st.v || cc.cont != c.cont) {
        cc = c;
        if (x < rmin) rmin = x;
        if (x > rmax) rmax = x;
      }
    }
    if (rmax >= rmin) extendDirty(y, rmin, rmax);
  }
}

void Screen::touch(int x, int y) {
  if (x >= 0 && x < cols_ && y >= 0 && y < rows_) extendDirty(y, x, x);
}

void Screen::put(int x, int y, uint32_t ch, Style st) {
  if (!inBounds(x, y)) return;
  size_t idx = (size_t)y * cols_ + x;
  auto& c = cells_[idx];
  uint32_t const oldCh = c.ch;
  bool wasCont = c.cont != 0;
  bool changed = (c.ch != ch || c.st.v != st.v || wasCont);
  c.ch = ch;
  c.st = st;
  c.cont = 0;
  int d0 = x, d1 = x;
  if (ch == 0) {
    // Blanking one half of a wide glyph has to blank the other half too.
    // Leaving a lone lead (or a dangling continuation) would make the next
    // diff draw the glyph again while the terminal shows only half of it.
    // Callers that recolour a wide glyph's second column pass the lead
    // codepoint, not 0, so trimming the orphaned half is safe here.
    if (wasCont && x > 0) {
      auto& L = cells_[idx - 1];
      if (L.ch != 0 || L.cont != 0 || L.st.v != Style::plain().v) {
        L = Cell{};
        d0 = x - 1;
        changed = true;
      }
    } else if (oldCh != 0 && glyphWidth(oldCh) == 2 && x + 1 < cols_) {
      auto& R = cells_[idx + 1];
      if (R.cont) {
        R = Cell{};
        d1 = x + 1;
        changed = true;
      }
    }
    if (changed) extendDirty(y, d0, d1);
    return;
  }
  int w = glyphWidth(ch);
  // Writing over the right half of a wide glyph orphans its left half, no
  // matter what the new glyph is: the new glyph starts here, so the pair it
  // spans can never be the old one. Blank the old lead.
  if (wasCont && x > 0) {
    auto& L = cells_[idx - 1];
    if (L.ch != 0 || L.cont != 0 || L.st.v != Style::plain().v) {
      L.ch = 0;
      L.cont = 0;
      L.st = Style::plain();
      changed = true;
      d0 = x - 1;
    }
  }
  if (w == 2) {
    if (x + 1 < cols_) {
      auto& n = cells_[idx + 1];
      // x+1 may itself have been the lead of a wide glyph; taking it as this
      // glyph's continuation leaves that glyph's own continuation at x+2
      // dangling.
      if (n.ch != 0 && glyphWidth(n.ch) == 2 && x + 2 < cols_) {
        auto& nn = cells_[idx + 2];
        if (nn.cont) {
          nn.ch = 0;
          nn.cont = 0;
          nn.st = Style::plain();
          changed = true;
          if (x + 2 > d1) d1 = x + 2;
        }
      }
      if (n.ch != 0 || n.st.v != st.v || n.cont != 1) {
        n.ch = 0;
        n.st = st;
        n.cont = 1;
        changed = true;
        if (x + 1 > d1) d1 = x + 1;
      }
    }
  } else if (x + 1 < cols_) {
    // Narrow glyph (w==1): drop a leftover continuation cell, e.g. when a
    // narrow char replaces the leading half of a previous wide glyph.
    auto& n = cells_[idx + 1];
    if (n.cont) {
      n.cont = 0;
      n.ch = 0;
      n.st = Style::plain();
      changed = true;
      d1 = x + 1;
    }
  }
  if (changed) extendDirty(y, d0, d1);
}

void Screen::putText(int x, int y, char const* utf8, Style st, int* outW) {
  size_t i = 0;
  size_t n = strlen(utf8);
  int cx = x;
  while (i < n) {
    size_t con = 0;
    uint32_t cp = utf8Decode(utf8 + i, n - i, con);
    // ASCII fast path: the wcwidth table lookup dominates on pure-ASCII text.
    int w = (cp >= 0x20 && cp < 0x7F) ? 1 : (int)tui_ww::wcwidth(cp);
    if (w < 0) w = 1;
    if (cx + w > cols_) break;
    put(cx, y, cp, st);
    cx += w;
    i += con;
  }
  if (outW) *outW = cx - x;
}

void Screen::putTextWrapped(Rect const& box, char const* utf8, Style st, int* outLines) {
  int maxLines = box.w > 0 ? box.h : 0;
  size_t n = strlen(utf8);
  std::vector<std::pair<size_t, size_t>> segs;
  segs.reserve(16);
  int col = 0;
  size_t segStart = 0;
  size_t lastSpaceByte = 0;
  int colAtSpace = 0;  // col value AFTER adding the space at lastSpaceByte
  size_t i = 0;

  while (i < n && (int)segs.size() < maxLines) {
    size_t con = 0;
    uint32_t cp = utf8Decode(utf8 + i, n - i, con);
    int w = (cp >= 0x20 && cp < 0x7F) ? 1 : (int)tui_ww::wcwidth(cp);
    if (w < 0) w = 1;

    if (cp == '\n') {
      segs.push_back({segStart, i});
      segStart = i + con;
      col = 0;
      lastSpaceByte = 0;
      i += con;
      continue;
    }

    // Record a space as a wrap candidate BEFORE the overflow check so a
    // space that itself overflows the line is still eligible.
    if (cp == ' ') { lastSpaceByte = i; colAtSpace = col + w; }

    if (col + w > box.w) {
      if (cp == ' ') { i += con; continue; }  // trailing space that would overflow: skip
      if (lastSpaceByte > segStart) {
        segs.push_back({segStart, lastSpaceByte});
        segStart = lastSpaceByte + 1;
        // Width of the new tail is current col minus everything up to and
        // including the wrapped-at space (avoids a second UTF-8 scan).
        col = col - colAtSpace;
        lastSpaceByte = 0;
      } else if (col > 0) {
        segs.push_back({segStart, i});
        segStart = i;
        col = 0;
        lastSpaceByte = 0;
      }
    }
    col += w;
    i += con;
  }
  if (segStart < n) segs.push_back({segStart, n});

  int y = box.y;
  for (auto const& s : segs) {
    if (y >= box.y + box.h) break;
    std::string tmp(utf8 + s.first, s.second - s.first);
    putText(box.x, y, tmp.c_str(), st);
    y++;
  }
  if (outLines) *outLines = (int)segs.size();
}

int Screen::firstDirtyRow(int from) const {
  for (int y = from; y < rows_; y++)
    if (dirty_[y]) return y;
  return -1;
}

bool Screen::rowDirtyRange(int y, int& x0, int& x1) const {
  if (!dirty_[y]) return false;
  x0 = dmin_[y];
  x1 = dmax_[y];
  return true;
}

void Screen::clearDirty() {
  std::fill(dirty_.begin(), dirty_.end(), 0);
  // Sentinel "clean" range: invalid column pair that nothing can match.
  std::fill(dmin_.begin(), dmin_.end(), cols_);
  std::fill(dmax_.begin(), dmax_.end(), -1);
}

void Screen::markRowDirty(int y) {
  if (y >= 0 && y < rows_) {
    dirty_[y] = 1;
    dmin_[y] = 0;
    dmax_[y] = cols_ - 1;
  }
}

void Screen::markRectDirty(Rect const& r) {
  int y0 = std::max(r.y, 0);
  int y1 = std::min(r.y + r.h, rows_);
  int x0 = std::max(r.x, 0);
  int x1 = std::min(r.x + r.w, cols_) - 1;
  if (x1 < x0) return;  // rect entirely right of the screen
  for (int y = y0; y < y1; y++) {
    if (!dirty_[y]) {
      // Clean row: its stored range is stale, start from this rect alone.
      dirty_[y] = 1;
      dmin_[y] = x0;
      dmax_[y] = x1;
    } else {
      if (x0 < dmin_[y]) dmin_[y] = x0;
      if (x1 > dmax_[y]) dmax_[y] = x1;
    }
  }
}

void Screen::reset() {
  std::fill(dirty_.begin(), dirty_.end(), 1);
  std::fill(dmin_.begin(), dmin_.end(), 0);
  std::fill(dmax_.begin(), dmax_.end(), cols_ - 1);
}

}  // namespace tui
