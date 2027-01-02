// Tests for the TUI layout + controls upgrade (0.16.0).
#include "tui/controls.hpp"
#include "tui/layout.hpp"
#include "tui/tui.hpp"
#include <cstdio>
#include <string>
#include <vector>

static int failures = 0;
static int checks = 0;
#define CHECK(...)                                                       \
  do {                                                                    \
    checks++;                                                             \
    if (!(__VA_ARGS__)) {                                                        \
      failures++;                                                         \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #__VA_ARGS__);          \
    }                                                                     \
  } while (0)

static tui::Event key(uint32_t ch, bool ctrl = false) {
  tui::Event e;
  e.type = tui::EventType::Key;
  e.ch = ch;
  e.ctrl = ctrl;
  return e;
}

static tui::Event mouse(int x, int y, bool press = true, bool motion = false,
                        bool release = false) {
  tui::Event e;
  e.type = tui::EventType::Mouse;
  e.mouse.x = x;
  e.mouse.y = y;
  e.mouse.press = press;
  e.mouse.motion = motion;
  e.mouse.release = release;
  e.mouse.buttons = 1;
  return e;
}

static tui::Event wheel(int x, int y, int dir) {
  tui::Event e;
  e.type = tui::EventType::Mouse;
  e.mouse.x = x;
  e.mouse.y = y;
  e.mouse.wheel = dir;
  return e;
}

static void test_layout() {
  CHECK(tui::inset(tui::Rect{0, 0, 80, 24}, 1, 2, 1, 2) == tui::Rect{2, 1, 76, 22});
  CHECK(tui::inset(tui::Rect{0, 0, 2, 2}, 5, 5, 5, 5) == tui::Rect{5, 5, 0, 0});
  CHECK(tui::center(tui::Rect{0, 0, 80, 24}, 20, 5) == tui::Rect{30, 9, 20, 5});
  CHECK(tui::center(tui::Rect{0, 0, 10, 4}, 30, 9) == tui::Rect{0, 0, 10, 4});

  auto r = tui::flex(tui::Rect{0, 0, 100, 10}, tui::Dir::Row,
                     {tui::Constraint{0, 1.0}, tui::Constraint{0, 3.0}}, 0);
  CHECK(r.size() == 2);
  CHECK(r[0] == tui::Rect{0, 0, 25, 10});
  CHECK(r[1] == tui::Rect{25, 0, 75, 10});

  r = tui::flex(tui::Rect{0, 0, 60, 30}, tui::Dir::Column,
                {tui::Constraint{10, 0.0, 5, 20}, tui::Constraint{0, 1.0},
                 tui::Constraint{0, 0.0, 8, 8}}, 2);
  CHECK(r.size() == 3);
  CHECK(r[0].h == 10);
  CHECK(r[2].h == 8);
  CHECK(r[1].y == r[0].y + 12);
  CHECK(r[1].h == 8);  // 30 - 2*gap - 10 - 8

  // Extreme constraints: nothing overflows the parent.
  r = tui::flex(tui::Rect{0, 0, 20, 4}, tui::Dir::Row,
                {tui::Constraint{0, 1, 15, 40}, tui::Constraint{0, 1, 15, 40}}, 1);
  CHECK(r[0].w + r[1].w + 1 <= 20);
}

static void test_split_pane() {
  tui::SplitPane sp(tui::Dir::Row, 0.5);
  sp.setBox(tui::Rect{0, 0, 80, 20});
  CHECK(sp.ratio() == 0.5);
  CHECK(sp.divider() == tui::Rect{40, 0, 1, 20});
  CHECK(sp.first().w == 40);
  CHECK(sp.second().x == 41 && sp.second().w == 39);

  sp.setRatio(0.01);
  CHECK(sp.ratio() == 0.15);
  sp.setRatio(0.99);
  CHECK(sp.ratio() == 0.85);

  sp.setRatio(0.5);
  CHECK(sp.handle(key(tui::KeyRight, true)));
  CHECK(sp.ratio() > 0.5);
  CHECK(!sp.handle(key(tui::KeyRight)));  // without Ctrl: not consumed

  sp.setRatio(0.5);
  int dx = sp.divider().x;
  CHECK(sp.handle(mouse(dx, 5)));              // press divider
  CHECK(sp.handle(mouse(20, 5, false, true))); // drag left
  CHECK(sp.ratio() == 0.25);
  CHECK(sp.handle(mouse(20, 5, false, false, true)));  // release

  tui::Screen s;
  s.resize(80, 20);
  sp.setRatio(0.5);
  sp.renderDivider(s, tui::Style::plain(), tui::Style::plain());
  CHECK(s.cell(sp.divider().x, 5).ch == 0x2502);
}

static void test_scroll_view() {
  tui::ScrollView sv;
  sv.setViewport(tui::Rect{0, 0, 20, 5});
  sv.setContentHeight(20);
  CHECK(sv.visibleRows() == 5);
  CHECK(sv.offset() == 0);
  CHECK(sv.handle(key(tui::KeyDown)));
  CHECK(sv.offset() == 1);
  CHECK(sv.handle(key(tui::KeyPageDown)));
  CHECK(sv.offset() == 5);
  CHECK(sv.handle(key(tui::KeyEnd)));
  CHECK(sv.offset() == 15);
  CHECK(sv.atBottom());
  CHECK(sv.handle(key(tui::KeyHome)));
  CHECK(sv.offset() == 0);
  CHECK(sv.handle(wheel(5, 2, -1)));
  CHECK(sv.offset() == 3);
  sv.ensureVisible(17, 2);
  CHECK(sv.offset() == 14);
  sv.followBottom(true);
  CHECK(sv.atBottom());
  sv.setContentHeight(40);
  CHECK(sv.atBottom());  // stays pinned

  tui::Screen s;
  s.resize(20, 5);
  tui::Style track = tui::Style::plain().bg(tui::Color::rgb(20, 20, 20));
  tui::Style thumb = tui::Style::plain().bg(tui::Color::rgb(90, 150, 220));
  sv.renderScrollbar(s, track, thumb);
  bool sawThumb = false;
  for (int y = 0; y < 5; y++) if (s.cell(19, y).st.v == thumb.v) sawThumb = true;
  CHECK(sawThumb);  // thumb on the right column
  sv.setContentHeight(3);
  s.reset();
  sv.renderScrollbar(s, tui::Style::plain(), tui::Style::plain());
  CHECK(s.cell(19, 4).ch == 0);  // no scrollbar when content fits
}

static void test_tabs() {
  tui::Tabs tabs;
  tabs.setItems({"one", "two", "three"});
  CHECK(tabs.count() == 3 && tabs.selected() == 0);
  CHECK(tabs.handle(key(tui::KeyRight)));
  CHECK(tabs.selected() == 1);
  CHECK(tabs.handle(key('3')));
  CHECK(tabs.selected() == 2);
  CHECK(tabs.handle(key(tui::KeyLeft)));
  CHECK(tabs.selected() == 1);
  CHECK(tabs.handle(key(tui::KeyEnd)));
  CHECK(tabs.selected() == 2);
  CHECK(tabs.handle(key(tui::KeyHome)));
  CHECK(tabs.selected() == 0);
  CHECK(tabs.selectedLabel() && *tabs.selectedLabel() == "one");

  tui::Screen s;
  s.resize(40, 2);
  tabs.render(s, tui::Rect{0, 0, 40, 2}, tui::Style::plain(), tui::Style::plain(),
              tui::Style::plain(), tui::Style::plain());
  CHECK(tabs.hitTest(1, 0));
  CHECK(tabs.selected() == 0);
  CHECK(tabs.handle(mouse(6, 0)));
  CHECK(tabs.selected() == 1);
  tabs.setItems({"a"});
  CHECK(tabs.selected() == 0);
}

static void test_table() {
  tui::Table t;
  t.setColumns({{"NAME", 10, 1, tui::Table::Align::Left},
                {"VALUE", 0, 1, tui::Table::Align::Right}});
  std::vector<std::vector<std::string>> rows;
  for (int i = 0; i < 12; i++)
    rows.push_back({"item " + std::to_string(i), std::to_string(i * 100)});
  t.setRows(rows);
  CHECK(t.rowCount() == 12);
  CHECK(t.selected() == 0);
  CHECK(t.handle(key(tui::KeyDown)));
  CHECK(t.selected() == 1);
  CHECK(t.selectedRow() && (*t.selectedRow())[0] == "item 1");
  CHECK(t.handle(key(tui::KeyEnd)));
  CHECK(t.selected() == 11);

  tui::Screen s;
  s.resize(40, 6);
  tui::Table::StyleSet st;
  t.render(s, tui::Rect{0, 0, 40, 6}, st);
  CHECK(t.scroll().offset() > 0);  // scrolled to reveal last row
  CHECK(t.rowAt(0) == -1);   // header
  CHECK(t.rowAt(1) >= 0);    // first visible row
  CHECK(s.cell(0, 0).ch == 'N');
  CHECK(t.handle(mouse(3, 2)));
  CHECK(t.selected() == t.rowAt(2));
}

static void test_switches() {
  tui::Toggle tg;
  tg.setLabel("auto continue");
  tg.setBox(tui::Rect{0, 0, 30, 1});
  CHECK(!tg.checked());
  CHECK(tg.handle(key(' ')));
  CHECK(tg.checked());
  CHECK(tg.handle(mouse(3, 0)));
  CHECK(!tg.checked());
  CHECK(!tg.handle(mouse(40, 0)));

  tui::Checkbox cb;
  cb.setLabel("enable mouse");
  cb.setBox(tui::Rect{0, 0, 30, 1});
  CHECK(cb.handle(key(tui::KeyEnter)));
  CHECK(cb.checked());
  CHECK(cb.handle(mouse(3, 0)));
  CHECK(!cb.checked());

  tui::RadioGroup rg;
  rg.setItems({"plan", "build", "review"});
  rg.setBox(tui::Rect{0, 1, 30, 3});
  CHECK(rg.selected() == 0);
  CHECK(rg.handle(key(tui::KeyDown)));
  CHECK(rg.selected() == 1);
  CHECK(rg.handle(mouse(2, 3)));
  CHECK(rg.selected() == 2);
  CHECK(rg.hitTest(2, 9) == -1);

  tui::Screen s;
  s.resize(30, 4);
  cb.render(s, tui::Style::plain(), tui::Style::plain());
  rg.render(s, tui::Style::plain(), tui::Style::plain());
  CHECK(s.cell(0, 0).ch == '[');
  CHECK(s.cell(0, 1).ch == '(');
}

static void test_toast_and_focus() {
  tui::Toast toast;
  CHECK(!toast.active());
  toast.show("settings saved", tui::Toast::Level::Success, 1000);
  CHECK(toast.active() && toast.level() == tui::Toast::Level::Success);
  tui::Screen s;
  s.resize(60, 5);
  toast.render(s, tui::Rect{0, 0, 60, 5}, tui::Style::plain(), tui::Style::plain(),
               tui::Style::plain(), tui::Style::plain(), tui::Style::plain());
  CHECK(s.cell(21, 4).ch == 0x2713);  // ✓ success icon
  toast.tick(500);
  CHECK(toast.active());
  toast.tick(600);
  CHECK(!toast.active());

  tui::FocusRing ring;
  ring.setTargets({{1, tui::Rect{0, 0, 10, 1}},
                   {2, tui::Rect{20, 0, 10, 1}},
                   {3, tui::Rect{0, 5, 10, 1}}});
  CHECK(ring.focused() == 1);
  CHECK(ring.handle(key(tui::KeyTab)));
  CHECK(ring.focused() == 2);
  CHECK(ring.handle(key(tui::KeyBackTab)));
  CHECK(ring.focused() == 1);
  CHECK(ring.handle(key(tui::KeyDown)));
  CHECK(ring.focused() == 3);  // spatial navigation picks below target
  CHECK(ring.handle(key(tui::KeyRight)));
  CHECK(ring.focused() == 2);  // and the right-hand target
  ring.focus(1);
  CHECK(ring.focusedRect() == tui::Rect{0, 0, 10, 1});
  ring.renderFocus(s, tui::Style::plain());
  CHECK(s.cell(0, 0).ch == 0x2500);  // 1-row target: drawBorder paints top edge
  s.resize(60, 15);
  ring.setTargets({{1, tui::Rect{0, 10, 10, 3}}});
  ring.focus(1);
  ring.renderFocus(s, tui::Style::plain());
  CHECK(s.cell(0, 10).ch == 0x256D);  // ╭ rounded corner when h >= 2
}

void test_color_quant() {
  tui::Capabilities caps{};
  caps.colorBits = 8;
  tui::Renderer r(caps);
  tui::Out out;
  r.setStyleRaw(out, tui::Style::plain().fg(tui::Color::rgb(56, 189, 248)));
  CHECK(out.str().find("\x1b[38;5;81m") != std::string::npos);
  out.clear();
  r.setStyleRaw(out, tui::Style::plain().fg(tui::Color::rgb(74, 222, 128)));
  CHECK(out.str().find("\x1b[38;5;79m") != std::string::npos);
  out.clear();
  r.setStyleRaw(out, tui::Style::plain().fg(tui::Color::rgb(230, 234, 240)));
  CHECK(out.str().find("\x1b[38;5;254m") != std::string::npos);
}

void test_progress_bar() {
  tui::Screen s;
  s.resize(20, 3);
  tui::Color fill = tui::Color::rgb(74, 222, 128);
  tui::Color track = tui::Color::rgb(24, 27, 34);
  tui::drawProgressSmooth(s, tui::Rect{0, 0, 10, 1}, 0.5f, fill, track);
  CHECK(s.cell(0, 0).ch == 0x2588);
  CHECK(s.cell(0, 0).st.fgColor() == fill);  // block glyph shows the fill color
  CHECK(s.cell(5, 0).ch == ' ');
  CHECK(s.cell(5, 0).st.fgColor() == track);
}

int main() {
  test_color_quant();
  test_progress_bar();
  test_layout();
  test_split_pane();
  test_scroll_view();
  test_tabs();
  test_table();
  test_switches();
  test_toast_and_focus();
  if (failures == 0) {
    std::printf("test_controls: all %d checks passed\n", checks);
    return 0;
  }
  std::printf("test_controls: %d/%d FAILED\n", failures, checks);
  return 1;
}
