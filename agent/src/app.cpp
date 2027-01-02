#include "agent/app.hpp"
#include "agent/background.hpp"
#include "agent/http.hpp"
#include "agent/loop.hpp"
#include "agent/metrics.hpp"
#include "agent/mode.hpp"
#include "agent/prompts.hpp"
#include "agent/session.hpp"
#include "agent/usage.hpp"
#include "agent/version.hpp"
#include "tui/utf8.hpp"
#include "wcwidth.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

#include "app_internal.hpp"

namespace agent {
using namespace app_detail;

int App::run() {
  if (!tui::platform::enterRaw()) return 1;
  applyTheme(cfg_.theme, cfg_.themeOverride);
  caps_ = tui::detectCapabilities();
  renderer_ = tui::Renderer(caps_);
  tui::platform::enterAlternateScreen();
  enableModes(caps_, cfg_.mouse);
  parser_.setMouseEnabled(cfg_.mouse);

  tui::platform::getSize(cols_, rows_);
  resize(cols_, rows_);
  input_.clear();

  setStatus("");

  // An empty screen gets the logo card; a resumed session keeps its transcript
  // instead of being greeted by chrome it has already seen.
  if (convo_.lineCount() == 0) printWelcome();

  // First run: drop the marker and open the provider picker.
  {
    const char* flag = ".agent_first_run";
    std::ifstream f(flag);
    if (!f.good()) {
      std::ofstream out(flag);
      out << "1\n";
      openProvider();
    }
  }

  auto const frameInterval = std::chrono::milliseconds(16);  // 60fps for animations/spinner
  auto lastFrame = std::chrono::steady_clock::now();
  // Render throttle: the frame loop only repaints when there is something new
  // (events drained) or an animation must advance (spinner while busy). Idle
  // frames are skipped entirely so a quiet session costs almost no CPU.
  auto renderDue = [&]() {
    auto now = std::chrono::steady_clock::now();
    if (now - lastFrame < frameInterval) return;
    bool busyWas = busy_;
    bool hadEvents = drainEvents();
    bool animating = busy_ || busyWas || pageAnimating_;
    uint32_t const bgSig = backgroundFingerprint();
    bool bgChanged = bgSig != bgStateSig_;
    bgStateSig_ = bgSig;
    // forceFull_ is set by a resize: the terminal changed shape and the old
    // cells no longer describe the window, so repaint even when no event woke
    // the loop (POSIX delivers SIGWINCH, which is not an input event).
    // bgChanged keeps the /tasks view and footer badge live as background
    // commands run and finish without delivering a UI event.
    if (hadEvents || animating || forceFull_ || bgChanged) {
      render();
      lastFrame = now;
    }
  };
  std::string crashMsg;
  // 首帧得自己画。renderDue() 只在"有事件"或"有动画"时重绘，而静默启动（新会话、
  // 没有 notice、也不忙）两者都没有 —— POSIX 上就停在 alt-screen 空屏，直到用户
  // 按下第一个键才亮。Windows 的输入路径开机先递来记录，把这个问题掩盖了。
  render();
  lastFrame = std::chrono::steady_clock::now();
  try {
    while (running_) {
      uint8_t buf[2048];
      // Long idle timeout when there is nothing to animate, short when busy so
      // the spinner and streaming tail repaint at ~60fps.
      int idleMs = (busy_ || pageAnimating_) ? 16 : 100;
      int n = tui::platform::readInput(buf, sizeof buf, idleMs);
      if (n > 0) {
        parser_.feed(buf, (size_t)n);
        tui::Event ev;
        while (parser_.next(ev)) {
          if (ev.type == tui::EventType::Resize) {
            int nc, nr;
            tui::platform::getSize(nc, nr);
            if (nc != cols_ || nr != rows_) resize(nc, nr);
            continue;
          }
          handleEvent(ev);
        }
        // Interactive input is drawn immediately; streaming frames coalesce.
        drainEvents();
        render();
        lastFrame = std::chrono::steady_clock::now();
        continue;
      }

      parser_.expireTimeout();
      {
        // A lone ESC only becomes a key after the input idle timeout, and
        // expireTimeout() queues the event. Without dispatching it here, an
        // Esc pressed while a turn is busy would only take effect when the
        // user's NEXT keypress arrives.
        tui::Event ev;
        bool dispatched = false;
        while (parser_.next(ev)) {
          if (ev.type == tui::EventType::Resize) {
            int nc, nr;
            tui::platform::getSize(nc, nr);
            if (nc != cols_ || nr != rows_) resize(nc, nr);
            continue;
          }
          handleEvent(ev);
          dispatched = true;
        }
        if (dispatched) {
          drainEvents();
          render();
          lastFrame = std::chrono::steady_clock::now();
        }
      }

      if (tui::platform::resizePending()) {
        int nc, nr;
        tui::platform::getSize(nc, nr);
        if (nc != cols_ || nr != rows_) resize(nc, nr);
      }

      int nc, nr;
      tui::platform::getSize(nc, nr);
      if (nc != cols_ || nr != rows_) resize(nc, nr);

      renderDue();
      // Background task finished while the session is idle: wake the model
      // with its result instead of waiting for the user to speak again.
      if (maybeAutoContinue()) renderDue();
    }
  } catch (std::exception const& e) {
    crashMsg = e.what();
  } catch (...) {
    crashMsg = "(unknown exception)";
  }

  if (!crashMsg.empty()) {
    std::string log = "agent_crash.log";
    {
      std::ofstream f(log, std::ios::app);
      if (f) {
        std::time_t t = std::time(nullptr);
        char tb[32];
        std::strftime(tb, sizeof tb, "%Y-%m-%d %H:%M:%S", std::localtime(&t));
        f << tb << "  unhandled in UI loop: " << crashMsg << "\n";
      }
    }
    tui::platform::leaveAlternateScreen();
    tui::platform::leaveRaw();
    std::fprintf(stderr,
                 "\nunhandled exception in UI loop: %s\n(see %s; the terminal "
                 "was restored)\n",
                 crashMsg.c_str(), log.c_str());
    std::fflush(stderr);
    return 2;
  }

    persistSession();
  // restore terminal modes (drop mouse tracking so the shell's wheel works)
  {
    using tui::platform::writeAll;
    if (caps_.ansi) {
#ifndef _WIN32
      if (caps_.mouse && cfg_.mouse) writeAll("\x1b[?1000l\x1b[?1002l\x1b[?1006l", 24);
      if (caps_.bracketedPaste) writeAll("\x1b[?2004l", 8);
      if (caps_.focusEvents) writeAll("\x1b[?1004l", 8);
#else
      char const* wt = std::getenv("WT_SESSION");
      if (wt && *wt && caps_.mouse) {
        if (cfg_.mouse) writeAll("\x1b[?1000l\x1b[?1006l", 18);
        writeAll("\x1b[?2004l", 8);
      }
#endif
    }
  }
  tui::platform::leaveAlternateScreen();
  tui::platform::leaveRaw();
  if (cfg_.tokenSummary) {
    agent::SessionUsage u = agent::snapshotUsage();
    int cachePct = agent::cacheHitPct(u);
    std::printf("TOKLEDGER\tmodel=%s\tturns=%lld\tcalls=%lld\tprompt=%lld\tcompletion=%lld\tcached=%lld\tcache_hit_pct=%s\n",
                cfg_.model.c_str(), (long long)u.turns, (long long)u.calls,
                (long long)u.promptTokens, (long long)u.completionTokens,
                (long long)u.cachedTokens,
                cachePct < 0 ? "-" : std::to_string(cachePct).c_str());
    std::fflush(stdout);
  }
  return 0;
}

}  // namespace agent

