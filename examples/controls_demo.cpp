// Interactive showcase of the TUI layout + controls upgrade (0.16.0).
// Build: cmake --build build --target controls_demo
// Run in a >=100x30 terminal; Tab / arrows / mouse / number keys all work.
#include "tui/controls.hpp"
#include "tui/drawing.hpp"
#include "tui/layout.hpp"
#include "tui/tui.hpp"
#include "tui/widgets.hpp"
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

using namespace tui;

static std::atomic<bool> g_quit{false};
static void onSig(int) { g_quit.store(true); }

int main() {
  std::signal(SIGINT, onSig);
  std::signal(SIGTERM, onSig);
  if (!platform::enterRaw()) { std::fprintf(stderr, "raw mode failed\n"); return 1; }
  Capabilities caps = detectCapabilities();
  platform::enterAlternateScreen();
  if (caps.ansi) {
    if (caps.mouse) platform::writeAll("\x1b[?1000h\x1b[?1002h\x1b[?1006h", 24);
    if (caps.bracketedPaste) platform::writeAll("\x1b[?2004h", 8);
    if (caps.focusEvents) platform::writeAll("\x1b[?1004h", 8);
  }

  Screen screen;
  Renderer renderer(caps);
  Out out;
  InputParser input;
  int cols = 100, rows = 30;
  platform::getSize(cols, rows);
  screen.resize(cols, rows);

  Tabs tabs;
  tabs.setItems({"概览", "表格", "控件"});
  SplitPane split(Dir::Row, 0.32, 0.2, 0.6);
  ScrollView scroll;
  Table table;
  Toggle toggle;
  Checkbox checkbox;
  RadioGroup radio;
  Toast toast;
  FocusRing ring;
  int phase = 0;
  float progress = 0.35f;

  table.setColumns({{"MODULE", 18, 1, Table::Align::Left},
                    {"LINES", 8, 0, Table::Align::Right},
                    {"STATE", 0, 1, Table::Align::Left}});
  table.setRows({{"app_theme.cpp", "918", "ok"},
                 {"app_input.cpp", "881", "ok"},
                 {"app_session.cpp", "859", "ok"},
                 {"app_command.cpp", "719", "ok"},
                 {"app_render.cpp", "670", "ok"},
                 {"app_turn.cpp", "646", "ok"},
                 {"app_serve.cpp", "521", "ok"},
                 {"controls.cpp", "630", "new"},
                 {"layout.cpp", "190", "new"}});
  toggle.setLabel("auto continue");
  toggle.setChecked(true);
  checkbox.setLabel("mouse support");
  checkbox.setChecked(true);
  radio.setItems({"explore", "plan", "build", "review"});

  Style panelBg = Style::plain().bg(Color::rgb(22, 26, 34));
  Style panelBorder = Style::plain().fg(Color::rgb(60, 70, 88));
  Style title = Style::plain().fg(Color::rgb(120, 200, 255)).attr(AttrBold, true);
  Style accent = Style::plain().fg(Color::rgb(90, 220, 140)).attr(AttrBold, true);
  Style dim = Style::plain().fg(Color::rgb(120, 132, 150));
  Style text = Style::plain().fg(Color::rgb(226, 232, 240));
  Style selBg = Style::plain().bg(Color::rgb(40, 62, 88));
  Style header = Style::plain().fg(Color::rgb(150, 190, 240)).attr(AttrBold, true);
  Style track = Style::plain().bg(Color::rgb(32, 36, 46));
  Style thumb = Style::plain().bg(Color::rgb(90, 150, 220));
  Style toastOk = Style::plain().bg(Color::rgb(28, 92, 60));

  Table::StyleSet tableSt{header, text, accent, selBg, dim, track, thumb};

  auto drawPanel = [&](Rect r, std::string const& label) {
    screen.fill(r, Cell{0, panelBg, 0});
    drawBorder(screen, r, BorderStyle::Rounded, panelBorder);
    if (r.w > (int)label.size() + 4)
      screen.putText(r.x + 2, r.y, label.c_str(), title);
  };

  while (!g_quit.load()) {
    platform::getSize(cols, rows);
    if (screen.cols() != cols || screen.rows() != rows) screen.resize(cols, rows);
    screen.reset();

    // Top title + tabs
    screen.putText(2, 0, " Ember TUI Controls ", title);
    tabs.render(screen, Rect{0, 1, cols, 2}, text, accent, accent, dim);

    // Main area: split into left controls / right content
    auto body = inset(Rect{0, 4, cols, std::max(0, rows - 7)}, 0, 1, 0, 1);
    split.setBox(body);
    split.renderDivider(screen, panelBorder, accent);
    Rect left = inset(split.first(), 0, 1, 0, 0);
    Rect right = inset(split.second(), 0, 0, 0, 1);

    drawPanel(left, " 选项 ");
    drawPanel(right, " 内容 ");

    auto controls = flex(inset(left, 2, 2, 1, 2), Dir::Column,
                         {{2, 0}, {1, 0}, {1, 0}, {4, 0}, {1, 0}}, 1);
    toggle.setBox(controls[0]);
    checkbox.setBox(controls[1]);
    radio.setBox(controls[3]);

    toggle.render(screen, text, accent, dim);
    checkbox.render(screen, text, accent);
    radio.render(screen, text, accent);

    // Progress + spinner in the left panel's bottom row
    int py = left.y + left.h - 2;
    if (py > left.y + 2) {
      screen.putText(left.x + 2, py, "进度", dim);
      drawProgressSmooth(screen, Rect{left.x + 8, py, std::max(4, left.w - 12), 1},
                         progress, Color::rgb(80, 200, 140), Color::rgb(36, 42, 54));
      std::string sp = utf8Encode(spinnerFrame(spinnerBraille(), phase));
      screen.putText(left.x + 2, py + 1, ("状态 " + sp + " 运行中").c_str(), dim);
    }

    // Right panel: Table on tab 2, ScrollView on tab 1, mixed on tab 0
    Rect inner = inset(right, 2, 2, 1, 2);
    if (tabs.selected() == 1) {
      table.render(screen, Rect{inner.x, inner.y, inner.w, std::max(0, inner.h - 2)}, tableSt);
      screen.putText(inner.x, inner.y + inner.h - 1,
                     "↑↓ 选择行 · 鼠标点击行 · / 滚动条", dim);
    } else {
      std::vector<std::string> lines = {
          "TUI 控件库升级 — 零依赖、可组合、样式一致",
          "",
          "布局: inset / center / flex / SplitPane",
          "视口: ScrollView (键盘、滚轮、拖动滚动条)",
          "导航: Tabs (数字键/方向键/鼠标) + FocusRing",
          "数据: Table (列宽、对齐、省略、行选择)",
          "开关: Toggle / Checkbox / RadioGroup",
          "反馈: 进度条 / Spinner / Toast",
          "",
          "按 Tab 在焦点环中移动，Ctrl+←/→ 调整分栏比例，",
          "鼠标拖住中间分隔条可实时调整左右宽度。",
          "",
          "1 概览   2 表格   3 控件",
          "Toast 通知会在底部自动出现并淡出。",
      };
      scroll.setViewport(Rect{inner.x, inner.y, inner.w - 1, std::max(0, inner.h - 4)});
      scroll.setContentHeight((int)lines.size() + 6);
      scroll.renderScrollbar(screen, track, thumb);
      int maxRows = std::max(0, inner.h - 4);
      for (int i = 0; i < maxRows; i++) {
        int idx = scroll.offset() + i;
        if (idx >= (int)lines.size()) break;
        screen.putText(inner.x, inner.y + i, lines[idx].c_str(),
                       idx == 0 ? title : text);
      }
      screen.putText(inner.x, inner.y + inner.h - 2,
                     "↑↓/PgUp/PgDn/滚轮 滚动 · Ctrl+←/→ 调分栏", dim);
      progress = 0.35f + 0.25f * (float)(1 + (phase / 6) % 3) / 3.0f;
    }

    // Footer + toast
    drawRule(screen, rows - 2, cols, panelBorder);
    screen.putText(2, rows - 2, "Tab 焦点  Space 切换  1-3 标签  Ctrl+S 通知  Esc 退出", dim);
    toast.render(screen, screen.bounds(), Style::plain().bg(Color::rgb(36, 60, 96)),
                 toastOk, Style::plain().bg(Color::rgb(110, 80, 30)),
                 Style::plain().bg(Color::rgb(120, 40, 40)), text);

    // Focus ring covers interactive targets
    auto grow = [](Rect r) { return Rect{r.x - 1, r.y - 1, r.w + 2, r.h + 2}; };
    std::vector<std::pair<int, Rect>> targets{
        {2, grow(controls[0])}, {3, grow(controls[1])},
        {4, grow(controls[3])}, {5, grow(right)},
    };
    ring.setTargets(targets);
    ring.renderFocus(screen, accent);

    renderer.present(out, screen);

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(80);
    while (std::chrono::steady_clock::now() < deadline && !g_quit.load()) {
      uint8_t buf[256];
      int n = platform::readInput(buf, sizeof(buf), 40);
      if (n > 0) {
        input.feed(buf, (size_t)n);
        Event ev;
        while (input.next(ev)) {
          if (ev.type == EventType::Key && ev.ch == KeyEscape && !ev.ctrl) {
            g_quit.store(true);
            break;
          }
          if (ev.type == EventType::Resize) {
            cols = ev.cols; rows = ev.rows; screen.resize(cols, rows);
            continue;
          }
          if (ring.handle(ev)) continue;
          if (ev.type == EventType::Key && (ev.ch == KeyCtrlS || (ev.ctrl && ev.ch == 's'))) {
            toast.show("控件状态已更新 (Tab / 鼠标 / 快捷键)", Toast::Level::Success, 4000);
            continue;
          }
          if (tabs.handle(ev)) { toast.show("切换到 " + *tabs.selectedLabel(), Toast::Level::Info, 1800); continue; }
          if (split.handle(ev)) continue;
          if (toggle.handle(ev)) continue;
          if (checkbox.handle(ev)) continue;
          if (radio.handle(ev)) continue;
          scroll.handle(ev);
          table.handle(ev);
        }
      }
      toast.tick(40);
      phase++;
    }
  }

  platform::leaveAlternateScreen();
  platform::leaveRaw();
  return 0;
}
