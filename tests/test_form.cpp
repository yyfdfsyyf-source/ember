#include "tui/form.hpp"
#include <cstdio>
#include <string>
#include <vector>

static tui::Style cardStyle() {
  return tui::Style::plain().fg(tui::Color::rgb(230, 230, 230))
      .bg(tui::Color::rgb(20, 20, 20));
}
static uint32_t glyphAt(tui::Screen const& s, int x, int y) {
  return s.cell(x, y).ch;
}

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

static tui::Event key(uint32_t ch) {
  tui::Event e;
  e.type = tui::EventType::Key;
  e.ch = ch;
  return e;
}

static void test_navigation() {
  tui::Form f;
  std::vector<tui::Field> fields;
  for (int i = 0; i < 25; i++) {
    tui::Field fd;
    fd.label = "field" + std::to_string(i);
    fd.tag = "f" + std::to_string(i);
    fd.value = "v" + std::to_string(i);
    fields.push_back(fd);
  }
  f.setFields(fields);
  CHECK(f.selected() == 0);

  f.handle(key(tui::KeyDown));
  CHECK(f.selected() == 1);
  f.handle(key(tui::KeyDown));
  f.handle(key(tui::KeyDown));
  CHECK(f.selected() == 3);

  f.handle(key(tui::KeyUp));
  CHECK(f.selected() == 2);

  f.handle(key(tui::KeyPageDown));
  CHECK(f.selected() == 12);
  f.handle(key(tui::KeyPageUp));
  CHECK(f.selected() == 2);

  f.handle(key(tui::KeyHome));
  CHECK(f.selected() == 0);
  f.handle(key(tui::KeyEnd));
  CHECK(f.selected() == 24);
}

static void test_toggle() {
  tui::Form f;
  std::vector<tui::Field> fields;
  tui::Field a;
  a.label = "json";
  a.kind = tui::FieldKind::Toggle;
  a.value = "0";
  fields.push_back(a);
  f.setFields(fields);

  f.handle(key(tui::KeyEnter));
  auto snap = f.fieldsSnapshot();
  CHECK(snap[0].value == "1");
  f.handle(key(' '));
  snap = f.fieldsSnapshot();
  CHECK(snap[0].value == "0");
  f.handle(key(tui::KeyLeft));
  snap = f.fieldsSnapshot();
  CHECK(snap[0].value == "1");
  f.handle(key(tui::KeyRight));
  snap = f.fieldsSnapshot();
  CHECK(snap[0].value == "0");
}

static void test_edit() {
  tui::Form f;
  std::vector<tui::Field> fields;
  tui::Field a;
  a.label = "model";
  a.kind = tui::FieldKind::Text;
  a.value = "llama";
  fields.push_back(a);
  f.setFields(fields);

  f.handle(key(tui::KeyEnter));
  CHECK(f.editing());
  for (char ch : std::string("3.1")) {
    f.handle(key((unsigned char)ch));
  }
  CHECK(f.editing());  // still editing while typing
  f.handle(key(tui::KeyEnter));
  CHECK(!f.editing());
  auto snap = f.fieldsSnapshot();
  CHECK(snap[0].value == "llama3.1");
}

static void test_edit_escape_restores() {
  tui::Form f;
  std::vector<tui::Field> fields;
  tui::Field a;
  a.label = "model";
  a.kind = tui::FieldKind::Text;
  a.value = "llama";
  fields.push_back(a);
  f.setFields(fields);

  f.handle(key(tui::KeyEnter));
  CHECK(f.editing());
  f.handle(key('x'));
  f.handle(key(tui::KeyEscape));
  CHECK(!f.editing());
  auto snap = f.fieldsSnapshot();
  CHECK(snap[0].value == "llama");
}

static void test_render() {
  tui::Form f;
  std::vector<tui::Field> fields;
  tui::Field a;
  a.label = "model";
  a.tag = "model";
  a.value = "llama3";
  fields.push_back(a);
  tui::Field b;
  b.label = "json mode";
  b.tag = "json";
  b.kind = tui::FieldKind::Toggle;
  b.value = "1";
  b.hint = "emit json";
  fields.push_back(b);
  f.setFields(fields);
  f.setGroup("connection", 0, 1);

  tui::Screen s;
  s.resize(40, 8);
  f.render(s, tui::Rect(0, 0, 40, 8),
           tui::Style::plain().fg(tui::Color::rgb(128, 128, 128)),
           cardStyle(), tui::Style::plain().fg(tui::Color::rgb(90, 156, 245)),
           tui::Style::plain().fg(tui::Color::rgb(200, 150, 80)),
           tui::Style::plain().fg(tui::Color::rgb(128, 128, 128)),
           tui::Style::plain(), tui::Style::plain());

  // First row is a group header with a ▍ marker (U+258D).
  CHECK(glyphAt(s, 0, 0) == 0x258D);

  // Selected row carries a ┃ rail (U+2503) on the left.
  CHECK(glyphAt(s, 0, 1) == 0x2503);

  // Toggle marker ◉ (U+25C9) is drawn for the enabled toggle; move onto it
  // and re-render so the toggle is the selected field.
  f.handle(key(tui::KeyDown));
  s.clearAll();
  f.render(s, tui::Rect(0, 0, 40, 8),
           tui::Style::plain().fg(tui::Color::rgb(128, 128, 128)),
           cardStyle(), tui::Style::plain().fg(tui::Color::rgb(90, 156, 245)),
           tui::Style::plain().fg(tui::Color::rgb(200, 150, 80)),
           tui::Style::plain().fg(tui::Color::rgb(128, 128, 128)),
           tui::Style::plain(), tui::Style::plain());
  bool onMarker = false;
  for (int x = 0; x < 40; x++)
    if (glyphAt(s, x, 2) == 0x25C9) onMarker = true;  // ◉
  CHECK(onMarker);

  // The last row shows the selected field's hint ("emit json").
  std::string bottom;
  for (int x = 0; x < 40; x++) {
    uint32_t ch = glyphAt(s, x, 7);
    if (ch < 0x80 && ch) bottom += (char)ch;
  }
  CHECK(bottom.find("emit json") != std::string::npos);
}

static void test_mouse_api() {
  tui::Form f;
  std::vector<tui::Field> fields;
  tui::Field a;
  a.label = "model";
  a.tag = "model";
  a.value = "llama";
  fields.push_back(a);
  tui::Field b;
  b.label = "json";
  b.tag = "json";
  b.kind = tui::FieldKind::Toggle;
  b.value = "1";
  fields.push_back(b);
  for (int i = 0; i < 10; i++) {
    tui::Field fd;
    fd.label = "extra" + std::to_string(i);
    fd.tag = "e" + std::to_string(i);
    fd.value = "v";
    fields.push_back(fd);
  }
  f.setFields(fields);

  // setSelected + activateSelected behave like keyboard selection + Enter.
  f.setSelected(1);
  CHECK(f.selected() == 1);
  CHECK(f.activateSelected() == false);  // toggle flips, no editing
  auto snap = f.fieldsSnapshot();
  CHECK(snap[1].value == "0");
  f.setSelected(0);
  CHECK(f.activateSelected() == true);  // text field starts editing
  CHECK(f.editing());
  f.cancelEditing();

  // clickRow = select + act; out-of-range indexes clamp instead of crashing.
  CHECK(f.clickRow(1) == false);
  snap = f.fieldsSnapshot();
  CHECK(snap[1].value == "1");  // flipped back on
  f.setSelected(0);
  (void)f.clickRow(9999);   // clamped to the last row (extra9, a text field)
  CHECK(f.selected() == 11);
  CHECK(f.editing());
  f.cancelEditing();
  (void)f.clickRow(-5);
  CHECK(f.selected() == 0);

  // render() records absolute row rectangles for mouse hit zones; group
  // headers occupy a row but produce no rect.
  tui::Screen s;
  s.resize(40, 7);
  f.setFields(fields);
  f.setGroup("connection", 0, 1);
  f.render(s, tui::Rect(2, 1, 36, 5),
           tui::Style::plain().fg(tui::Color::rgb(128, 128, 128)),
           cardStyle(), tui::Style::plain().fg(tui::Color::rgb(90, 156, 245)),
           tui::Style::plain().fg(tui::Color::rgb(200, 150, 80)),
           tui::Style::plain().fg(tui::Color::rgb(128, 128, 128)),
           tui::Style::plain(), tui::Style::plain());
  auto rects = f.rowRects();
  CHECK(rects.size() == 3);  // 4 visible rows minus the group header
  if (rects.size() == 3) {
    CHECK(rects[0].index == 0 && rects[0].y == 2);  // below the header
    CHECK(rects[1].index == 1 && rects[1].y == 3);
    CHECK(rects[2].index == 2 && rects[2].y == 4);
    CHECK(rects[0].x == 2 && rects[0].w == 36);
  }
}

static void test_scroll() {
  tui::Form f;
  std::vector<tui::Field> fields;
  for (int i = 0; i < 20; i++) {
    tui::Field fd;
    fd.label = "field" + std::to_string(i);
    fd.tag = "f" + std::to_string(i);
    fd.value = "v";
    fields.push_back(fd);
  }
  f.setFields(fields);
  // lastVisibleRows_ comes from the last render; simulate a 5-row page.
  tui::Screen s;
  s.resize(30, 6);
  f.render(s, tui::Rect(0, 0, 30, 6),
           tui::Style::plain().fg(tui::Color::rgb(128, 128, 128)),
           cardStyle(), tui::Style::plain().fg(tui::Color::rgb(90, 156, 245)),
           tui::Style::plain().fg(tui::Color::rgb(200, 150, 80)),
           tui::Style::plain().fg(tui::Color::rgb(128, 128, 128)),
           tui::Style::plain(), tui::Style::plain());

  f.scroll(3);                 // wheel down: window moves past fields 0-2
  CHECK(f.selected() == 3);    // selection clamps to stay inside the window
  f.scroll(-3);                // wheel back up: selection stays at 3 (in window)
  CHECK(f.selected() == 3);
  f.scroll(100);               // clamps to the bottom of the list
  CHECK(f.selected() == 15);   // window top = 20 - 5 visible rows
  f.scroll(-100);
  CHECK(f.selected() == 4);    // window back at top; selection clamps to row 4
  f.handle(key(tui::KeyHome)); // keyboard nav still works after wheeling
  CHECK(f.selected() == 0);
  f.scroll(0);                 // no-op
  CHECK(f.selected() == 0);
}

int main() {
  test_navigation();
  test_toggle();
  test_edit();
  test_edit_escape_restores();
  test_render();
  test_mouse_api();
  test_scroll();
  if (failures == 0) {
    std::printf("test_form: all %d checks passed\n", checks);
    return 0;
  }
  std::printf("test_form: %d/%d FAILED\n", failures, checks);
  return 1;
}
