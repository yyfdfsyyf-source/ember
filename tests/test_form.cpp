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

int main() {
  test_navigation();
  test_toggle();
  test_edit();
  test_edit_escape_restores();
  test_render();
  if (failures == 0) {
    std::printf("test_form: all %d checks passed\n", checks);
    return 0;
  }
  std::printf("test_form: %d/%d FAILED\n", failures, checks);
  return 1;
}
