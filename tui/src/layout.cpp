#include "tui/layout.hpp"
#include "tui/utf8.hpp"
#include <algorithm>
#include <cmath>

namespace tui {

Rect inset(Rect r, int top, int right, int bottom, int left) {
  r.x += left;
  r.y += top;
  r.w = std::max(0, r.w - left - right);
  r.h = std::max(0, r.h - top - bottom);
  return r;
}

Rect center(Rect box, int w, int h) {
  w = std::min(w, box.w);
  h = std::min(h, box.h);
  return Rect{box.x + (box.w - w) / 2, box.y + (box.h - h) / 2, w, h};
}

std::vector<Rect> flex(Rect box, Dir dir, std::vector<Constraint> const& kids, int gap) {
  int const main = (dir == Dir::Row) ? box.w : box.h;
  int const cross = (dir == Dir::Row) ? box.h : box.w;
  size_t const n = kids.size();
  std::vector<Rect> out(n, Rect{});
  if (n == 0 || main <= 0 || cross <= 0) return out;

  int gaps = std::max(0, (int)n - 1) * std::max(0, gap);
  int avail = std::max(0, main - gaps);

  // Start with basis clamped to [min,max] within the available space, then
  // distribute any remainder proportionally to weight. Both min and max are
  // clamped to `avail` so children never overflow the parent, even when the
  // caller's constraints are impossible to satisfy simultaneously.
  std::vector<int> size(n, 0);
  double totalWeight = 0;
  int used = 0;
  for (size_t i = 0; i < n; i++) {
    int lo = std::min(kids[i].min, avail);
    int hi = std::min(kids[i].max, avail);
    size[i] = std::clamp(kids[i].basis, lo, std::max(lo, hi));
    used += size[i];
    if (kids[i].weight > 0) totalWeight += kids[i].weight;
  }
  // Distribute surplus/deficit proportionally to weight within [min,max].
  int delta = avail - used;
  if (delta != 0 && totalWeight > 0) {
    std::vector<bool> fixed(n, false);
    for (int pass = 0; pass < n + 1 && delta != 0; pass++) {
      double wsum = 0;
      for (size_t i = 0; i < n; i++)
        if (!fixed[i] && kids[i].weight > 0) wsum += kids[i].weight;
      if (wsum <= 0) break;
      int moved = 0;
      for (size_t i = 0; i < n; i++) {
        if (fixed[i] || kids[i].weight <= 0) continue;
        int want = (int)std::llround(delta * kids[i].weight / wsum);
        int lo = std::min(kids[i].min, avail);
        int hi = std::min(kids[i].max, avail);
        int next = std::clamp(size[i] + want, lo, std::max(lo, hi));
        int actual = next - size[i];
        size[i] = next;
        moved += actual;
        if (actual != want) fixed[i] = true;
      }
      delta -= moved;
      if (moved == 0) break;
    }
    for (size_t i = 0; delta != 0 && i < n; i++) {
      int room = delta > 0 ? std::min(kids[i].max, avail) - size[i]
                           : std::min(kids[i].min, avail) - size[i];
      int give = std::clamp(delta, -std::max(0, -room), std::max(0, room));
      size[i] += give;
      delta -= give;
    }
  }
  // Final safety pass: if even the min constraints do not fit the parent,
  // relax them proportionally to current size down to zero.
  used = 0;
  for (int x : size) used += x;
  for (int pass = 0; used > avail && pass < n + 1; pass++) {
    int excess = used - avail;
    int shrinkable = 0, moved = 0;
    for (int x : size) shrinkable += x;
    if (shrinkable <= 0) break;
    for (size_t i = 0; i < n && excess > 0; i++) {
      int take = (int)std::llround((double)excess * size[i] / shrinkable);
      take = std::clamp(take, 0, size[i]);
      size[i] -= take;
      moved += take;
    }
    used -= moved;
    if (moved == 0) break;
  }

  int pos = (dir == Dir::Row) ? box.x : box.y;
  for (size_t i = 0; i < n; i++) {
    if (dir == Dir::Row)
      out[i] = Rect{pos, box.y, size[i], cross};
    else
      out[i] = Rect{box.x, pos, cross, size[i]};
    pos += size[i] + std::max(0, gap);
  }
  return out;
}

void SplitPane::setRatio(double r) {
  ratio_ = std::clamp(r, minRatio_, maxRatio_);
}

Rect SplitPane::divider() const {
  int main = (dir_ == Dir::Row) ? box_.w : box_.h;
  if (main < 3) return Rect{};
  int at = box_.x + std::max(1, std::min(main - 2, (int)std::llround(main * ratio_)));
  return dir_ == Dir::Row ? Rect{at, box_.y, 1, box_.h}
                          : Rect{box_.x, at, box_.w, 1};
}

Rect SplitPane::first() const {
  Rect d = divider();
  if (d.w == 0 && d.h == 0) return box_;
  return dir_ == Dir::Row ? Rect{box_.x, box_.y, std::max(0, d.x - box_.x), box_.h}
                          : Rect{box_.x, box_.y, box_.w, std::max(0, d.y - box_.y)};
}

Rect SplitPane::second() const {
  Rect d = divider();
  if (d.w == 0 && d.h == 0) return Rect{};
  return dir_ == Dir::Row
             ? Rect{d.x + 1, box_.y, std::max(0, box_.x + box_.w - (d.x + 1)), box_.h}
             : Rect{box_.x, d.y + 1, box_.w, std::max(0, box_.y + box_.h - (d.y + 1))};
}

void SplitPane::dragTo(int pos) {
  int main = (dir_ == Dir::Row) ? box_.w : box_.h;
  int origin = (dir_ == Dir::Row) ? box_.x : box_.y;
  if (main < 3) return;
  setRatio((double)(pos - origin) / (double)main);
}

bool SplitPane::handle(Event const& e) {
  if (box_.w <= 0 || box_.h <= 0) return false;
  if (e.type == EventType::Mouse) {
    Rect d = divider();
    bool inDiv = d.w > 0 && d.h > 0 &&
                 e.mouse.x >= d.x && e.mouse.x < d.x + d.w &&
                 e.mouse.y >= d.y && e.mouse.y < d.y + d.h;
    if (e.mouse.press && (e.mouse.buttons & 1) && inDiv) {
      dragging_ = true;
      return true;
    }
    if (dragging_ && e.mouse.motion && (e.mouse.buttons & 1)) {
      dragTo(dir_ == Dir::Row ? e.mouse.x : e.mouse.y);
      return true;
    }
    if (dragging_ && e.mouse.release) {
      dragging_ = false;
      return true;
    }
  } else if (e.type == EventType::Key && e.ctrl) {
    if (dir_ == Dir::Row && (e.ch == KeyLeft || e.ch == KeyRight)) {
      setRatio(ratio_ + (e.ch == KeyLeft ? -0.05 : 0.05));
      return true;
    }
    if (dir_ == Dir::Column && (e.ch == KeyUp || e.ch == KeyDown)) {
      setRatio(ratio_ + (e.ch == KeyUp ? -0.05 : 0.05));
      return true;
    }
  }
  return false;
}

void SplitPane::renderDivider(Screen& s, Style normal, Style active) {
  Rect d = divider();
  if (d.w == 0 || d.h == 0) return;
  char32_t glyph = (dir_ == Dir::Row)
                       ? U'\u2502'  // │
                       : U'\u2500';  // ─
  std::string g;
  tui::utf8Append(g, glyph);
  s.fill(d, Cell{0, dragging_ ? active : normal, 0});
  if (dir_ == Dir::Row) {
    for (int y = d.y; y < d.y + d.h; y++) s.putText(d.x, y, g.c_str(), dragging_ ? active : normal);
  } else {
    for (int x = d.x; x < d.x + d.w; x++) s.putText(x, d.y, g.c_str(), dragging_ ? active : normal);
  }
}

}  // namespace tui
