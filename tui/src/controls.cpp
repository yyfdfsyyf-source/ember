#include "tui/controls.hpp"
#include "tui/drawing.hpp"
#include "tui/utf8.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace tui {

namespace {

void putClipped(Screen& s, Rect clip, int x, int y, std::string const& text, Style st) {
  if (clip.w <= 0 || clip.h <= 0 || y < clip.y || y >= clip.y + clip.h) return;
  int maxW = clip.x + clip.w - x;
  if (maxW <= 0) return;
  int usedW = 0;
  std::string out;
  for (size_t i = 0; i < text.size();) {
    size_t n = 0;
    uint32_t cp = utf8Decode(text.data() + i, text.size() - i, n);
    if (n == 0) n = 1;
    int w = charWidth(cp);
    if (usedW + w > maxW) break;
    out.append(text, i, n);
    usedW += w;
    i += n;
  }
  if (!out.empty()) s.putText(x, y, out.c_str(), st);
}

std::string ellipsize(std::string const& s, int maxW) {
  if (maxW <= 0) return "";
  if (utf8Width(s) <= maxW) return s;
  std::string out;
  int w = 0;
  for (size_t i = 0; i < s.size();) {
    size_t n = 0;
    uint32_t cp = utf8Decode(s.data() + i, s.size() - i, n);
    if (n == 0) n = 1;
    int cw = charWidth(cp);
    if (w + cw > maxW - 1) break;
    out.append(s, i, n);
    w += cw;
    i += n;
  }
  out += "\xE2\x80\xA6";  // …
  return out;
}

bool inRect(Rect r, int x, int y) {
  return r.w > 0 && r.h > 0 && x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

}  // namespace

// ---------------------------------------------------------------------------
// ScrollView
// ---------------------------------------------------------------------------
void ScrollView::clamp() {
  int maxOff = std::max(0, content_ - view_.h);
  offset_ = std::clamp(offset_, 0, maxOff);
  if (follow_) offset_ = maxOff;
}

void ScrollView::ensureVisible(int y, int h) {
  if (view_.h <= 0) return;
  if (y < offset_) setOffset(y);
  else if (y + h > offset_ + view_.h) setOffset(y + h - view_.h);
}

bool ScrollView::handle(Event const& e) {
  int page = std::max(1, view_.h - 1);
  if (e.type == EventType::Key) {
    switch (e.ch) {
      case KeyUp: scrollBy(-1); return true;
      case KeyDown: scrollBy(1); return true;
      case KeyPageUp: scrollBy(-page); return true;
      case KeyPageDown: scrollBy(page); return true;
      case KeyHome: setOffset(0); return true;
      case KeyEnd: setOffset(content_); return true;
      default: break;
    }
  } else if (e.type == EventType::Mouse) {
    if (e.mouse.wheel != 0) {
      scrollBy(-e.mouse.wheel * 3);
      return true;
    }
    if (view_.w > 0) {
      int sbx = view_.x + view_.w - 1;
      bool inTrack = inRect(Rect{sbx, view_.y, 1, view_.h}, e.mouse.x, e.mouse.y);
      if (e.mouse.press && (e.mouse.buttons & 1) && inTrack) {
        dragging_ = true;
        int maxOff = std::max(0, content_ - view_.h);
        int thumbH = std::max(1, (view_.h * view_.h) / std::max(1, content_));
        int travel = std::max(1, view_.h - thumbH);
        setOffset((int)std::llround((double)(e.mouse.y - view_.y - thumbH / 2) * maxOff / travel));
        return true;
      }
      if (dragging_ && e.mouse.motion && (e.mouse.buttons & 1)) {
        int maxOff = std::max(0, content_ - view_.h);
        int thumbH = std::max(1, (view_.h * view_.h) / std::max(1, content_));
        int travel = std::max(1, view_.h - thumbH);
        setOffset((int)std::llround((double)(e.mouse.y - view_.y - thumbH / 2) * maxOff / travel));
        return true;
      }
      if (dragging_ && e.mouse.release) { dragging_ = false; return true; }
    }
  }
  return false;
}

void ScrollView::renderScrollbar(Screen& s, Style track, Style thumb) {
  if (view_.w < 2 || view_.h <= 0 || content_ <= view_.h) return;
  int x = view_.x + view_.w - 1;
  s.fill(Rect{x, view_.y, 1, view_.h}, Cell{0, track, 0});
  int maxOff = content_ - view_.h;
  int thumbH = std::clamp((view_.h * view_.h) / content_, 1, view_.h);
  int y = view_.y + (int)std::llround((double)offset_ * (view_.h - thumbH) / maxOff);
  s.fill(Rect{x, y, 1, thumbH}, Cell{0, thumb, 0});
}

// ---------------------------------------------------------------------------
// Tabs
// ---------------------------------------------------------------------------
void Tabs::setItems(std::vector<std::string> items) {
  items_ = std::move(items);
  hits_.clear();
  if (selected_ >= (int)items_.size()) selected_ = (int)items_.size() - 1;
  if (selected_ < 0) selected_ = 0;
}

void Tabs::setSelected(int i) {
  if (items_.empty()) { selected_ = 0; return; }
  selected_ = std::clamp(i, 0, (int)items_.size() - 1);
}

std::string const* Tabs::selectedLabel() const {
  if (selected_ < 0 || selected_ >= (int)items_.size()) return nullptr;
  return &items_[selected_];
}

bool Tabs::hitTest(int x, int y) {
  for (size_t i = 0; i < hits_.size(); i++)
    if (inRect(hits_[i], x, y)) { setSelected((int)i); return true; }
  return false;
}

bool Tabs::handle(Event const& e) {
  if (items_.empty()) return false;
  if (e.type == EventType::Key) {
    if (e.ch == KeyLeft || e.ch == KeyBackTab) { setSelected(selected_ - 1); return true; }
    if (e.ch == KeyRight || e.ch == KeyTab) { setSelected(selected_ + 1); return true; }
    if (e.ch == KeyHome) { setSelected(0); return true; }
    if (e.ch == KeyEnd) { setSelected((int)items_.size() - 1); return true; }
    if (e.ch >= '1' && e.ch <= '9') {
      int idx = (int)(e.ch - '1');
      if (idx < (int)items_.size()) { setSelected(idx); return true; }
    }
  } else if (e.type == EventType::Mouse && e.mouse.press && (e.mouse.buttons & 1)) {
    return hitTest(e.mouse.x, e.mouse.y);
  }
  return false;
}

void Tabs::render(Screen& s, Rect box, Style normal, Style selectedSt,
                  Style underline, Style separator) {
  hits_.clear();
  if (box.w <= 0 || box.h <= 0 || items_.empty()) return;
  s.fill(box, Cell{0, normal, 0});
  int x = box.x;
  for (size_t i = 0; i < items_.size(); i++) {
    int labelW = utf8Width(items_[i]);
    int w = labelW + 2;
    if (x + w > box.x + box.w) break;
    Rect cell{x, box.y, w, box.h};
    hits_.push_back(cell);
    bool sel = (int)i == selected_;
    putClipped(s, cell, x + 1, box.y, items_[i], sel ? selectedSt : normal);
    if (sel && box.h > 1) s.fill(Rect{x, box.y + box.h - 1, w, 1}, Cell{0, underline, 0});
    x += w;
    if (i + 1 < items_.size() && x < box.x + box.w)
      s.putText(x, box.y, "\xE2\x94\x82", separator);  // │
    x++;
  }
}

// ---------------------------------------------------------------------------
// Table
// ---------------------------------------------------------------------------
void Table::setSelected(int i) {
  if (rows_.empty()) { selected_ = 0; return; }
  selected_ = std::clamp(i, 0, (int)rows_.size() - 1);
  if (scroll_.visibleRows() > 0) scroll_.ensureVisible(selected_, 1);
  else needEnsure_ = true;  // viewport not laid out yet: honor on first render
}

std::vector<std::string> const* Table::selectedRow() const {
  if (selected_ < 0 || selected_ >= (int)rows_.size()) return nullptr;
  return &rows_[selected_];
}

std::vector<int> Table::colWidths(int total) const {
  int n = (int)cols_.size();
  std::vector<int> w(n, 0);
  if (n == 0 || total <= 0) return w;
  int fixed = 0;
  double weight = 0;
  for (int i = 0; i < n; i++) {
    if (cols_[i].width > 0) { w[i] = cols_[i].width; fixed += w[i]; }
    else weight += cols_[i].weight;
  }
  int flexTotal = std::max(0, total - fixed - (n - 1));
  if (weight > 0) {
    double used = 0;
    for (int i = 0; i < n; i++) {
      if (cols_[i].width > 0) continue;
      double exact = flexTotal * cols_[i].weight / weight;
      w[i] = (int)std::floor(exact + used);
      used += exact;
    }
  }
  int sum = fixed;
  for (int x : w) sum += x;
  // Give leftover cells to flexible columns so the table fills its box.
  for (int i = 0; i < n && sum < total - (n - 1); i++)
    if (cols_[i].width == 0) { w[i] += total - (n - 1) - sum; break; }
  return w;
}

std::string Table::fit(std::string const& s, int w, Align a) const {
  if (w <= 0) return "";
  int sw = utf8Width(s);
  if (sw > w) return ellipsize(s, w);
  int pad = w - sw;
  std::string out;
  if (a == Align::Right) out.append((size_t)pad, ' ');
  out += s;
  if (a == Align::Center) {
    out.insert(0, (size_t)(pad / 2), ' ');
    out.append((size_t)(pad - pad / 2), ' ');
  } else if (a == Align::Left) {
    out.append((size_t)pad, ' ');
  }
  return out;
}

int Table::rowAt(int y) const {
  if (!inRect(lastBox_, 0, y) || lastBox_.h < 2) return -1;
  int headerY = lastBox_.y + 1;
  if (y < headerY) return -1;  // header row is not selectable
  int r = (y - headerY) + scroll_.offset();
  return (r >= 0 && r < (int)rows_.size()) ? r : -1;
}

bool Table::handle(Event const& e) {
  if (e.type == EventType::Mouse && e.mouse.press && (e.mouse.buttons & 1)) {
    int r = rowAt(e.mouse.y);
    if (r >= 0) { setSelected(r); return true; }
    if (inRect(lastBox_, e.mouse.x, e.mouse.y)) return scroll_.handle(e);
    return false;
  }
  if (e.type == EventType::Key) {
    int page = std::max(1, scroll_.visibleRows() - 1);
    switch (e.ch) {
      case KeyUp: setSelected(selected_ - 1); return true;
      case KeyDown: setSelected(selected_ + 1); return true;
      case KeyPageUp: setSelected(selected_ - page); return true;
      case KeyPageDown: setSelected(selected_ + page); return true;
      case KeyHome: setSelected(0); return true;
      case KeyEnd: setSelected((int)rows_.size() - 1); return true;
      default: break;
    }
  }
  return scroll_.handle(e);
}

void Table::render(Screen& s, Rect box, StyleSet const& st) {
  lastBox_ = box;
  if (box.w <= 0 || box.h <= 0) return;
  bool hasScroll = (int)rows_.size() > box.h - 1;
  int contentW = box.w - (hasScroll ? 1 : 0);
  std::vector<int> widths = colWidths(contentW);
  scroll_.setViewport(Rect{box.x, box.y + 1, box.w, std::max(0, box.h - 1)});
  scroll_.setContentHeight((int)rows_.size());
  if (needEnsure_) { scroll_.ensureVisible(selected_, 1); needEnsure_ = false; }

  // Header row
  int x = box.x;
  for (size_t i = 0; i < cols_.size() && i < widths.size(); i++) {
    putClipped(s, Rect{box.x, box.y, contentW, 1}, x, box.y,
               fit(cols_[i].title, widths[i], Align::Left), st.header);
    x += widths[i] + 1;
  }
  if (box.h > 1) s.fill(Rect{box.x, box.y + 1, box.w, 1}, Cell{U'\u2500', st.separator, 0});

  // Body rows (header takes row 0, separator the line below it is not consumed)
  int first = scroll_.offset();
  int last = std::min((int)rows_.size(), first + std::max(0, box.h - 1));
  for (int r = first; r < last; r++) {
    int y = box.y + 1 + (r - first);
    bool sel = r == selected_;
    if (sel) s.fill(Rect{box.x, y, contentW, 1}, Cell{0, st.selectedBg, 0});
    int cx = box.x;
    for (size_t i = 0; i < cols_.size() && i < widths.size(); i++) {
      std::string cell = (i < rows_[r].size()) ? rows_[r][i] : "";
      putClipped(s, Rect{box.x, y, contentW, 1}, cx, y,
                 fit(cell, widths[i], cols_[i].align),
                 sel ? st.selected : st.row);
      cx += widths[i] + 1;
    }
  }
  if (hasScroll) scroll_.renderScrollbar(s, st.track, st.thumb);
}

// ---------------------------------------------------------------------------
// Toggle / Checkbox / RadioGroup
// ---------------------------------------------------------------------------
bool Toggle::hitTest(int x, int y) const { return inRect(box_, x, y); }

bool Toggle::handle(Event const& e) {
  if (e.type == EventType::Key && (e.ch == ' ' || e.ch == KeyEnter)) {
    checked_ = !checked_;
    return true;
  }
  if (e.type == EventType::Mouse && e.mouse.press && (e.mouse.buttons & 1) &&
      hitTest(e.mouse.x, e.mouse.y)) {
    checked_ = !checked_;
    return true;
  }
  return false;
}

void Toggle::render(Screen& s, Style normal, Style onSt, Style offSt) {
  if (box_.w <= 0 || box_.h <= 0) return;
  std::string pill = checked_ ? " ON " : " OFF";
  putClipped(s, box_, box_.x, box_.y, label_, normal);
  int pillX = box_.x + std::max(0, box_.w - (int)pill.size());
  putClipped(s, box_, pillX, box_.y, pill, checked_ ? onSt : offSt);
}

bool Checkbox::hitTest(int x, int y) const { return inRect(box_, x, y); }

bool Checkbox::handle(Event const& e) {
  if (e.type == EventType::Key && (e.ch == ' ' || e.ch == KeyEnter)) {
    checked_ = !checked_;
    return true;
  }
  if (e.type == EventType::Mouse && e.mouse.press && (e.mouse.buttons & 1) &&
      hitTest(e.mouse.x, e.mouse.y)) {
    checked_ = !checked_;
    return true;
  }
  return false;
}

void Checkbox::render(Screen& s, Style normal, Style checkedSt) {
  if (box_.w <= 0 || box_.h <= 0) return;
  putClipped(s, box_, box_.x, box_.y,
             checked_ ? "[\xE2\x9C\x93] " : "[ ] ", checked_ ? checkedSt : normal);
  putClipped(s, box_, box_.x + 4, box_.y, label_, checked_ ? checkedSt : normal);
}

void RadioGroup::setItems(std::vector<std::string> items) {
  items_ = std::move(items);
  setSelected(selected_);
}

void RadioGroup::setSelected(int i) {
  if (items_.empty()) { selected_ = 0; return; }
  selected_ = std::clamp(i, 0, (int)items_.size() - 1);
}

int RadioGroup::hitTest(int x, int y) const {
  if (!inRect(box_, x, y)) return -1;
  int i = y - box_.y;
  return (i >= 0 && i < (int)items_.size()) ? i : -1;
}

bool RadioGroup::handle(Event const& e) {
  if (items_.empty()) return false;
  if (e.type == EventType::Key) {
    if (e.ch == KeyUp || e.ch == KeyLeft) { setSelected(selected_ - 1); return true; }
    if (e.ch == KeyDown || e.ch == KeyRight) { setSelected(selected_ + 1); return true; }
    if (e.ch >= '1' && e.ch <= '9' && e.ch - '1' < (int)items_.size()) {
      setSelected((int)(e.ch - '1')); return true;
    }
  } else if (e.type == EventType::Mouse && e.mouse.press && (e.mouse.buttons & 1)) {
    int i = hitTest(e.mouse.x, e.mouse.y);
    if (i >= 0) { setSelected(i); return true; }
  }
  return false;
}

void RadioGroup::render(Screen& s, Style normal, Style selectedSt) {
  for (size_t i = 0; i < items_.size(); i++) {
    int y = box_.y + (int)i;
    if (y < box_.y || y >= box_.y + box_.h) break;
    bool sel = (int)i == selected_;
    putClipped(s, box_, box_.x, y, sel ? "(\xE2\x97\x8F) " : "( ) ", sel ? selectedSt : normal);
    putClipped(s, box_, box_.x + 4, y, items_[i], sel ? selectedSt : normal);
  }
}

// ---------------------------------------------------------------------------
// Toast
// ---------------------------------------------------------------------------
void Toast::show(std::string message, Level level, int ttlMs) {
  message_ = std::move(message);
  level_ = level;
  ttl_ = std::max(0, ttlMs);
}

void Toast::tick(int deltaMs) { ttl_ = std::max(0, ttl_ - std::max(0, deltaMs)); }

void Toast::render(Screen& s, Rect parent, Style info, Style success, Style warn,
                   Style error, Style text) {
  if (ttl_ <= 0 || parent.w <= 0 || parent.h <= 0 || message_.empty()) return;
  Style bg = info;
  switch (level_) {
    case Level::Success: bg = success; break;
    case Level::Warn: bg = warn; break;
    case Level::Error: bg = error; break;
    default: break;
  }
  char const* icon = "i";
  if (level_ == Level::Success) icon = "\xE2\x9C\x93";   // ✓
  else if (level_ == Level::Warn) icon = "!";
  else if (level_ == Level::Error) icon = "\xE2\x9C\x98";  // ✘
  int y = parent.y + parent.h - 1;
  int rowW = std::min(parent.w, utf8Width(message_) + 6);
  Rect bar{parent.x + (parent.w - rowW) / 2, y, rowW, 1};
  s.fill(bar, Cell{0, bg, 0});
  putClipped(s, bar, bar.x + 1, y, std::string(icon) + " " + ellipsize(message_, rowW - 4), text);
}

// ---------------------------------------------------------------------------
// FocusRing
// ---------------------------------------------------------------------------
int FocusRing::indexOf(int id) const {
  for (size_t i = 0; i < targets_.size(); i++)
    if (targets_[i].first == id) return (int)i;
  return -1;
}

void FocusRing::setTargets(std::vector<std::pair<int, Rect>> targets) {
  bool had = indexOf(focused_) >= 0;
  targets_ = std::move(targets);
  if (!had) focused_ = targets_.empty() ? -1 : targets_[0].first;
}

void FocusRing::focus(int id) { if (indexOf(id) >= 0) focused_ = id; }

Rect FocusRing::focusedRect() const {
  int i = indexOf(focused_);
  return i >= 0 ? targets_[i].second : Rect{};
}

bool FocusRing::next() {
  if (targets_.empty()) return false;
  int i = indexOf(focused_);
  focused_ = targets_[(i + 1) % (int)targets_.size()].first;
  return true;
}

bool FocusRing::prev() {
  if (targets_.empty()) return false;
  int i = indexOf(focused_);
  focused_ = targets_[(i - 1 + (int)targets_.size()) % (int)targets_.size()].first;
  return true;
}

bool FocusRing::moveSpatial(Dir dir) {
  int cur = indexOf(focused_);
  if (cur < 0 || targets_.size() < 2) return false;
  Rect from = targets_[cur].second;
  int fromX = from.x + from.w / 2, fromY = from.y + from.h / 2;
  int best = cur;
  double bestScore = 1e30;
  for (size_t i = 0; i < targets_.size(); i++) {
    if ((int)i == cur) continue;
    Rect t = targets_[i].second;
    int dx = (t.x + t.w / 2) - fromX;
    int dy = (t.y + t.h / 2) - fromY;
    if (dir == Dir::Row && dx == 0) continue;
    if (dir == Dir::Column && dy == 0) continue;
    double primary = std::abs(dir == Dir::Row ? dx : dy);
    double cross = std::abs(dir == Dir::Row ? dy : dx);
    if ((dir == Dir::Row && dx < 0) || (dir == Dir::Column && dy < 0)) primary *= 3.0;
    double score = primary + cross * 2.0;
    if (score < bestScore) { bestScore = score; best = (int)i; }
  }
  if (best == cur) return false;
  focused_ = targets_[best].first;
  return true;
}

bool FocusRing::handle(Event const& e) {
  if (e.type != EventType::Key) return false;
  if (e.ch == KeyTab) return next();
  if (e.ch == KeyBackTab) return prev();
  if (e.ch == KeyLeft) return moveSpatial(Dir::Row);
  if (e.ch == KeyRight) return moveSpatial(Dir::Row);
  if (e.ch == KeyUp) return moveSpatial(Dir::Column);
  if (e.ch == KeyDown) return moveSpatial(Dir::Column);
  return false;
}

void FocusRing::renderFocus(Screen& s, Style st) {
  Rect r = focusedRect();
  if (r.w <= 0 || r.h <= 0) return;
  drawBorder(s, r, BorderStyle::Rounded, st);
}

}  // namespace tui
