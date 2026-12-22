#include "tui/tui.hpp"
#include "tui/widgets.hpp"
#include <cstdio>
#include <string>

static std::string rowText(tui::Screen& sc, int y, int ncols) {
  std::string row;
  for (int x = 0; x < ncols; x++) {
    if (sc.cell(x, y).cont) continue;  // continuation cell of a wide char
    uint32_t ch = sc.cell(x, y).ch;
    if (ch == 0) { row += '.'; continue; }
    char tmp[8];
    size_t k = 0;
    if (ch < 0x80) tmp[k++] = (char)ch;
    else if (ch < 0x800) { tmp[k++] = (char)(0xC0 | (ch >> 6)); tmp[k++] = (char)(0x80 | (ch & 0x3F)); }
    else { tmp[k++] = (char)(0xE0 | (ch >> 12)); tmp[k++] = (char)(0x80 | ((ch >> 6) & 0x3F)); tmp[k++] = (char)(0x80 | (ch & 0x3F)); }
    row.append(tmp, k);
  }
  return row;
}

static tui::Event key(uint32_t ch) {
  tui::Event e;
  e.type = tui::EventType::Key;
  e.ch = ch;
  return e;
}

int main() {
  int failures = 0;
  auto check = [&](bool cond, std::string const& what) {
    if (!cond) { std::printf("FAIL: %s\n", what.c_str()); failures++; }
  };

  // 1. ASCII
  {
    tui::Screen sc; sc.resize(80, 24);
    tui::Input in; in.setBox(tui::Rect(2, 20, 60, 1));
    for (char c : std::string("hello")) in.handle(key((uint32_t)c));
    in.render(sc, "\xE2\x9D\xAF ", tui::Style::plain(), tui::Style::plain(), tui::Style::plain());
    std::string r = rowText(sc, 20, 30);
    check(r.find("hello") != std::string::npos, "ascii hello visible: [" + r + "]");
  }

  // 2. mixed CJK + ascii
  {
    tui::Screen sc; sc.resize(80, 24);
    tui::Input in; in.setBox(tui::Rect(2, 20, 60, 1));
    in.handle(key(0x4F60));  // 你
    in.handle(key(0x597D));  // 好
    for (char c : std::string("hi")) in.handle(key((uint32_t)c));
    in.render(sc, "\xE2\x9D\xAF ", tui::Style::plain(), tui::Style::plain(), tui::Style::plain());
    std::string r = rowText(sc, 20, 30);
    check(r.find("\xe4\xbd\xa0\xe5\xa5\xbdhi") != std::string::npos, "mixed visible: [" + r + "]");
  }

  // 3. long text soft-wraps across rows (no horizontal scroll anymore)
  {
    tui::Screen sc; sc.resize(80, 24);
    // The widget anchors box_.y on the last visible row (grows upward).
    tui::Input in; in.setBox(tui::Rect(0, 21, 10, 3));
    std::string msg = "abcdefghijklmnopqrstuvwxyz";
    for (char c : msg) in.handle(key((uint32_t)c));
    check(in.rowCount(10) == 3, "26 cells wrap into 3 rows at width 10");
    in.render(sc, "", tui::Style::plain(), tui::Style::plain(), tui::Style::plain());
    std::string r1 = rowText(sc, 19, 10), r2 = rowText(sc, 20, 10), r3 = rowText(sc, 21, 10);
    check(r1.find("abcdefghij") != std::string::npos, "wrap row 1: [" + r1 + "]");
    check(r2.find("klmnopqrst") != std::string::npos, "wrap row 2: [" + r2 + "]");
    check(r3.find("uvwxyz") != std::string::npos, "wrap row 3: [" + r3 + "]");
  }

  // 4. long CJK text soft-wraps by cell width (8 CJK = 16 cells -> 2 rows)
  {
    tui::Screen sc; sc.resize(80, 24);
    tui::Input in; in.setBox(tui::Rect(0, 23, 10, 2));
    for (int i = 0; i < 8; i++) in.handle(key(0x4E00 + i));  // 一..万 (wide)
    check(in.rowCount(10) == 2, "8 CJK at width 10 -> 2 rows");
    in.render(sc, "", tui::Style::plain(), tui::Style::plain(), tui::Style::plain());
    std::string r = rowText(sc, 23, 20);
    check(r.find("\xe4\xb8\x87") != std::string::npos, "cjk wrap shows last char 万: [" + r + "]");
  }

  // 5. shortened buffer must not leave ghost cells (Backspace/Delete residue)
  {
    tui::Screen sc; sc.resize(80, 24);
    tui::Input in; in.setBox(tui::Rect(2, 23, 60, 1));
    for (char c : std::string("hello")) in.handle(key((uint32_t)c));
    in.render(sc, "\xE2\x9D\xAF ", tui::Style::plain(), tui::Style::plain(), tui::Style::plain());
    in.handle(key(tui::KeyBackspace));  // "hell"
    in.handle(key(tui::KeyDelete));     // "hel" (cursor at end; no-op) prev
    while (in.cursor() > 0) in.handle(key(tui::KeyBackspace));  // ""
    in.render(sc, "\xE2\x9D\xAF ", tui::Style::plain(), tui::Style::plain(), tui::Style::plain());
    std::string r = rowText(sc, 23, 30);
    check(r.find('h') == std::string::npos, "no ghost after delete-all: [" + r + "]");
    check(r.find('o') == std::string::npos, "no ghost 'o' after delete-all: [" + r + "]");
  }

  // 6. soft wrap: long single line grows the row count at the given width
  {
    tui::Input in;
    in.setText("abcdefghijklmnopqrstuvwxyz");  // 26 narrow cells
    check(in.rowCount(10) == 3, "soft wrap 26 cells at width 10 -> 3 rows");
    check(in.rowCount(26) == 1, "soft wrap 26 cells at width 26 -> 1 row");
    in.setText("aaaa\nbbbb");
    check(in.rowCount(10) == 2, "explicit newline keeps 2 rows");
    // CJK (2 cells each) wraps by display width, not byte count.
    in.setText("\xe4\xb8\x80\xe4\xb8\x80\xe4\xb8\x80");  // 3 CJK = 6 cells
    check(in.rowCount(4) == 2, "CJK soft wrap by cell width");
  }

  // 7. wrapped text is actually drawn across rows, caret on its display row
  {
    tui::Screen sc; sc.resize(40, 10);
    tui::Input in; in.setBox(tui::Rect(0, 8, 12, 3));
    in.setText("abcdefghijkl");  // exactly 12 cells -> 1 row at avail 12
    check(in.rowCount(12) == 1, "12 cells at width 12 -> 1 row");
    in.setText("abcdefghijklmno");  // 15 cells -> 2 rows
    check(in.rowCount(12) == 2, "15 cells at width 12 -> 2 rows");
    in.render(sc, "", tui::Style::plain(), tui::Style::plain(), tui::Style::plain());
    // The first wrapped row is drawn on line 7 (row 8 is the last of 2).
    std::string r1 = rowText(sc, 7, 12), r2 = rowText(sc, 8, 12);
    check(r1.find("abcdefghijkl") != std::string::npos, "first wrap row drawn: [" + r1 + "]");
    check(r2.find("mno") != std::string::npos, "second wrap row drawn: [" + r2 + "]");
    check(in.cursorDisplayRow(12) == 1, "caret on last display row");
  }

  std::printf("%s\n", failures ? "SOME FAILED" : "ALL OK");
  return failures ? 1 : 0;
}
