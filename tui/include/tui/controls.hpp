#pragma once
#include "tui/input.hpp"
#include "tui/layout.hpp"
#include "tui/screen.hpp"
#include <chrono>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace tui {

// ---------------------------------------------------------------------------
// ScrollView: viewport over a virtual content height with a 1-cell scrollbar.
// Keyboard: Up/Down, PageUp/PageDown, Home/End, mouse wheel.
// Mouse: click or drag the scrollbar track to jump.
// ---------------------------------------------------------------------------
class ScrollView {
 public:
  void setViewport(Rect r) { view_ = r; }
  Rect viewport() const { return view_; }
  void setContentHeight(int h) {
    content_ = std::max(0, h);
    clamp();
  }
  int contentHeight() const { return content_; }
  int offset() const { return offset_; }
  void setOffset(int o) { offset_ = std::max(0, o); clamp(); }
  void scrollBy(int delta) { setOffset(offset_ + delta); }
  bool atBottom() const { return offset_ + view_.h >= content_; }
  void followBottom(bool on) { follow_ = on; if (on) setOffset(content_); }
  void ensureVisible(int y, int h = 1);

  bool handle(Event const& e);
  // Paints the scrollbar in the rightmost column of view_, if needed.
  void renderScrollbar(Screen& s, Style track, Style thumb);
  int visibleRows() const { return std::max(0, view_.h); }

 private:
  void clamp();
  Rect view_;
  int content_ = 0;
  int offset_ = 0;
  bool follow_ = false;
  bool dragging_ = false;
};

// ---------------------------------------------------------------------------
// Tabs: horizontal tab strip with keyboard, numeric and mouse navigation.
// ---------------------------------------------------------------------------
class Tabs {
 public:
  void setItems(std::vector<std::string> items);
  int count() const { return (int)items_.size(); }
  void setSelected(int i);
  int selected() const { return selected_; }
  std::string const* selectedLabel() const;
  bool handle(Event const& e);
  bool hitTest(int x, int y);
  void render(Screen& s, Rect box, Style normal, Style selectedSt, Style underline,
              Style separator);

 private:
  std::vector<std::string> items_;
  std::vector<Rect> hits_;
  int selected_ = 0;
};

// ---------------------------------------------------------------------------
// Table: header + selectable rows with aligned, UTF-8-aware columns.
// Reuses ScrollView for viewport scrolling and scrollbar painting.
// ---------------------------------------------------------------------------
class Table {
 public:
  enum class Align { Left, Right, Center };
  struct Column {
    std::string title;
    int width = 0;      // fixed width in cells; 0 = flexible via `weight`
    double weight = 1.0;
    Align align = Align::Left;
  };
  struct StyleSet {
    Style header;
    Style row;
    Style selected;
    Style selectedBg;
    Style separator;
    Style track;
    Style thumb;
  };

  void setColumns(std::vector<Column> cols) { cols_ = std::move(cols); }
  void setRows(std::vector<std::vector<std::string>> rows) {
    rows_ = std::move(rows);
    setSelected(selected_);
    scroll_.setContentHeight((int)rows_.size());
  }
  int rowCount() const { return (int)rows_.size(); }
  void setSelected(int i);
  int selected() const { return selected_; }
  std::vector<std::string> const* selectedRow() const;
  ScrollView& scroll() { return scroll_; }
  bool handle(Event const& e);
  void render(Screen& s, Rect box, StyleSet const& st);
  int rowAt(int y) const;  // -1 if y is header or out of rows

 private:
  std::vector<int> colWidths(int total) const;
  std::string fit(std::string const& s, int w, Align a) const;
  std::vector<Column> cols_;
  std::vector<std::vector<std::string>> rows_;
  int selected_ = 0;
  ScrollView scroll_;
  Rect lastBox_;
  bool needEnsure_ = false;
};

// ---------------------------------------------------------------------------
// Toggle / Checkbox / RadioGroup: clickable + keyboard-operable switches.
// ---------------------------------------------------------------------------
class Toggle {
 public:
  void setLabel(std::string s) { label_ = std::move(s); }
  void setChecked(bool on) { checked_ = on; }
  bool checked() const { return checked_; }
  void setBox(Rect r) { box_ = r; }
  bool handle(Event const& e);
  bool hitTest(int x, int y) const;
  void render(Screen& s, Style normal, Style onSt, Style offSt);

 private:
  std::string label_;
  bool checked_ = false;
  Rect box_;
};

class Checkbox {
 public:
  void setLabel(std::string s) { label_ = std::move(s); }
  void setChecked(bool on) { checked_ = on; }
  bool checked() const { return checked_; }
  void setBox(Rect r) { box_ = r; }
  bool handle(Event const& e);
  bool hitTest(int x, int y) const;
  void render(Screen& s, Style normal, Style checkedSt);

 private:
  std::string label_;
  bool checked_ = false;
  Rect box_;
};

class RadioGroup {
 public:
  void setItems(std::vector<std::string> items);
  void setSelected(int i);
  int selected() const { return selected_; }
  void setBox(Rect r) { box_ = r; }
  int count() const { return (int)items_.size(); }
  bool handle(Event const& e);
  void render(Screen& s, Style normal, Style selectedSt);
  int hitTest(int x, int y) const;  // item index or -1

 private:
  std::vector<std::string> items_;
  int selected_ = 0;
  Rect box_;
};

// ---------------------------------------------------------------------------
// Toast: short-lived status notification (auto-expires via tick()).
// ---------------------------------------------------------------------------
class Toast {
 public:
  enum class Level { Info, Success, Warn, Error };
  void show(std::string message, Level level = Level::Info, int ttlMs = 3000);
  void tick(int deltaMs);
  bool active() const { return ttl_ > 0; }
  Level level() const { return level_; }
  std::string const& message() const { return message_; }
  void dismiss() { ttl_ = 0; }

  // Renders a compact bar at the bottom of `parent` when active.
  void render(Screen& s, Rect parent, Style info, Style success, Style warn,
              Style error, Style text);

 private:
  std::string message_;
  Level level_ = Level::Info;
  int ttl_ = 0;
};

// ---------------------------------------------------------------------------
// FocusRing: ordered focus set with Tab/BackTab and spatial arrow navigation.
// Widgets register their id + hit rect each frame; the ring keeps the focused
// id across relayouts and moves focus using geometry when arrows are pressed.
// ---------------------------------------------------------------------------
class FocusRing {
 public:
  void setTargets(std::vector<std::pair<int, Rect>> targets);
  void focus(int id);
  int focused() const { return focused_; }
  bool hasFocus() const { return !targets_.empty(); }
  bool next();
  bool prev();
  Rect focusedRect() const;
  bool handle(Event const& e);
  void renderFocus(Screen& s, Style st);

 private:
  int indexOf(int id) const;
  bool moveSpatial(Dir dir);
  std::vector<std::pair<int, Rect>> targets_;
  int focused_ = -1;
};

}  // namespace tui
