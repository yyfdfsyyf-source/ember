// Tests for the tool registry + built-in tools (shell/file/web).
#include "agent/mode.hpp"
#include "agent/tools.hpp"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>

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

int main() {
  agent::ToolRegistry reg;
  registerBuiltinTools(reg);

  // registry basics
  CHECK(reg.find("shell_exec") != nullptr);
  CHECK(reg.find("file_read") != nullptr);
  CHECK(reg.find("file_write") != nullptr);
  CHECK(reg.find("file_list") != nullptr);
  CHECK(reg.find("web_fetch") != nullptr);
  CHECK(reg.find("verify") != nullptr);
  CHECK(reg.find("remember") != nullptr);
  CHECK(reg.find("recall") != nullptr);
  CHECK(reg.find("subagent_parallel") != nullptr);
  CHECK(reg.find("web_search") != nullptr);
  CHECK(reg.find("nope") == nullptr);

#ifdef _WIN32
  // desktop accessibility (UI Automation) tools are registered; on other
  // platforms they are deliberately absent (no UIA backend, no CDP client).
  CHECK(reg.find("desktop_windows") != nullptr);
  CHECK(reg.find("desktop_tree") != nullptr);
  CHECK(reg.find("desktop_click") != nullptr);
  CHECK(reg.find("desktop_type") != nullptr);
  CHECK(reg.find("desktop_key") != nullptr);
  CHECK(reg.find("desktop_scroll") != nullptr);
  CHECK(reg.find("desktop_wait") != nullptr);
#else
  CHECK(reg.find("desktop_windows") == nullptr);
  CHECK(reg.find("browser_open") == nullptr);
#endif

  // HTML stripping used by web_fetch: scripts/styles gone, tags gone, text kept
  {
    std::string html =
        "<html><head><style>.x{color:red}</style><script>var a=1;</script></head>"
        "<body><h1>Hello</h1><script>var b=2;</script><p>World &amp; more</p>"
        "<style>p{}</style></body></html>";
    std::string txt = agent::htmlBodyToText(html);
    CHECK(txt.find("Hello") != std::string::npos);
    CHECK(txt.find("World & more") != std::string::npos);
    CHECK(txt.find("script") == std::string::npos);
    CHECK(txt.find("style") == std::string::npos);
    CHECK(txt.find("color") == std::string::npos);
    CHECK(txt.find("var a") == std::string::npos);
  }

  std::string tj = reg.toolsJson();
  CHECK(!tj.empty());
  CHECK(tj.find("shell_exec") != std::string::npos);
  CHECK(tj.find("web_fetch") != std::string::npos);

  // subset restriction
  std::string sub = reg.toolsJson({"file_read"});
  CHECK(sub.find("file_read") != std::string::npos);
  CHECK(sub.find("shell_exec") == std::string::npos);

  // disable
  reg.setEnabled("shell_exec", false);
  CHECK(reg.toolsJson().find("shell_exec") == std::string::npos);
  CHECK(reg.run("shell_exec", "{}").find("disabled") != std::string::npos);
  reg.setEnabled("shell_exec", true);

  // unknown tool -> JSON error
  CHECK(reg.run("does_not_exist", "{}").find("unknown") != std::string::npos);

  // file_write + file_read round-trip
  std::string out = reg.run("file_write", "{\"path\":\"agent_test_tmp.txt\",\"content\":\"hello M4\"}");
  CHECK(out.find("\"ok\":true") != std::string::npos);
  out = reg.run("file_read", "{\"path\":\"agent_test_tmp.txt\"}");
  CHECK(out.find("hello M4") != std::string::npos);
  CHECK(out.find("\"bytes\":8") != std::string::npos);

  // file_list finds the temp file
  out = reg.run("file_list", "{\"path\":\".\"}");
  CHECK(out.find("agent_test_tmp.txt") != std::string::npos);

  // file_list accepts glob patterns (including **/*) and returns sorted names
  out = reg.run("file_write", "{\"path\":\"glob_b.txt\",\"content\":\"b\"}");
  CHECK(out.find("\"ok\":true") != std::string::npos);
  out = reg.run("file_list", "{\"path\":\".\",\"pattern\":\"**/*\"}");
  CHECK(out.find("agent_test_tmp.txt") != std::string::npos);
  CHECK(out.find("glob_b.txt") != std::string::npos);
  out = reg.run("file_list", "{\"path\":\".\",\"pattern\":\"glob_?.txt\"}");
  CHECK(out.find("glob_b.txt") != std::string::npos);
  CHECK(out.find("agent_test_tmp.txt") == std::string::npos);
  out = reg.run("file_list", "{\"path\":\".\",\"pattern\":\"agent_test_tmp.txt\"}");
  CHECK(out.find("agent_test_tmp.txt") != std::string::npos);
  CHECK(out.find("glob_b.txt") == std::string::npos);
  out = reg.run("file_list", "{\"path\":\".\"}");
  CHECK(out.find("agent_test_tmp.txt") < out.find("glob_b.txt"));

  // file errors
  CHECK(reg.run("file_read", "{\"path\":\"no_such_file_xyz\"}").find("error") != std::string::npos);
  CHECK(reg.run("file_write", "{}").find("error") != std::string::npos);

  // shell_exec runs a command
  out = reg.run("shell_exec", "{\"command\":\"echo m4-shell-ok\"}");
  CHECK(out.find("m4-shell-ok") != std::string::npos);
  CHECK(out.find("\"exit_code\":0") != std::string::npos);

  // shell_exec error path
  out = reg.run("shell_exec", "{}");
  CHECK(out.find("error") != std::string::npos);

  // web_fetch bad URL -> error (no server running in tests)
  out = reg.run("web_fetch", "{\"url\":\"http://127.0.0.1:1/nope\"}");
  CHECK(out.find("error") != std::string::npos);

  // truncation
  std::string big;
  for (int i = 0; i < 100; i++) big += "0123456789";
  std::string wj = "{\"path\":\"agent_test_tmp_big.txt\",\"content\":\"" + big + "\"}";
  reg.run("file_write", wj);
  out = reg.run("file_read", "{\"path\":\"agent_test_tmp_big.txt\",\"max_chars\":50}");
  CHECK(out.find("truncated") != std::string::npos);

  // verify: explicit command echo returns ok
  out = reg.run("verify", "{\"command\":\"echo m4-verify-ok\"}");
  CHECK(out.find("\"exit_code\":0") != std::string::npos);
  CHECK(out.find("m4-verify-ok") != std::string::npos);
  // verify: failing command reports ok:false
  out = reg.run("verify", "{\"command\":\"exit 3\"}");
  CHECK(out.find("\"ok\":false") != std::string::npos);
  CHECK(out.find("\"exit_code\":3") != std::string::npos);

  // shell_exec: exit code must be the code, not the raw wait status (POSIX
  // pclose/waitpid return 768 for `exit 3` unless it is shifted).
  out = reg.run("shell_exec", "{\"command\":\"exit 3\"}");
  CHECK(out.find("\"exit_code\":3") != std::string::npos);

  // shell_exec: timeout_ms really stops a long-running command instead of
  // blocking until it finishes.
#if defined(_WIN32)
  out = reg.run("shell_exec",
                "{\"command\":\"ping -n 30 127.0.0.1 >nul 2>&1\",\"timeout_ms\":400}");
#else
  out = reg.run("shell_exec", "{\"command\":\"sleep 30\",\"timeout_ms\":400}");
#endif
  CHECK(out.find("\"timed_out\":true") != std::string::npos);

  // shell_exec: output past max_chars still has to be drained from the pipe.
  // Reading only up to the cap leaves the child blocked on a full pipe buffer,
  // which reads back as a timeout for a command that would have finished.
  {
    std::string huge;
    for (int i = 0; i < 2000; i++) huge += "0123456789";  // 20 kB > pipe buffer
    reg.run("file_write",
            "{\"path\":\"agent_test_tmp_huge.txt\",\"content\":\"" + huge + "\"}");
#if defined(_WIN32)
    out = reg.run("shell_exec",
                  "{\"command\":\"type agent_test_tmp_huge.txt\",\"max_chars\":50,\"timeout_ms\":5000}");
#else
    out = reg.run("shell_exec",
                  "{\"command\":\"cat agent_test_tmp_huge.txt\",\"max_chars\":50,\"timeout_ms\":5000}");
#endif
    CHECK(out.find("\"truncated\":true") != std::string::npos);
    CHECK(out.find("\"timed_out\":false") != std::string::npos);
    std::remove("agent_test_tmp_huge.txt");
  }

  // remember / recall lesson memory (out/lessons.md in cwd)
  std::remove("out/lessons.md");
  out = reg.run("remember", "{\"lesson\":\"Always verify after editing.\"}");
  CHECK(out.find("\"ok\":true") != std::string::npos);
  out = reg.run("recall", "{}");
  CHECK(out.find("Always verify after editing.") != std::string::npos);
  CHECK(out.find("\"found\":true") != std::string::npos);
  // remember errors
  out = reg.run("remember", "{}");
  CHECK(out.find("error") != std::string::npos);

  // mode helpers
  CHECK(agent::modeFromString("standard") == agent::Mode::Standard);
  CHECK(agent::modeFromString("minimal") == agent::Mode::Minimal);
  CHECK(agent::modeFromString("ptc") == agent::Mode::Ptc);
  CHECK(agent::modeFromString("creator") == agent::Mode::Creator);
  CHECK(agent::modeFromString("bogus") == agent::Mode::Standard);
  CHECK(agent::modeToString(agent::Mode::Ptc) == "ptc");
  CHECK(agent::modeAllowsTool(agent::Mode::Minimal, "shell_exec"));
  CHECK(agent::modeAllowsTool(agent::Mode::Minimal, "edit"));
  CHECK(!agent::modeAllowsTool(agent::Mode::Minimal, "web_fetch"));
  CHECK(agent::modeAllowsTool(agent::Mode::Standard, "web_fetch"));
  // scenario modes: parsing (with aliases), roundtrip, allowlists, instructions
  CHECK(agent::modeFromString("coder") == agent::Mode::Coder);
  CHECK(agent::modeFromString("coding") == agent::Mode::Coder);
  CHECK(agent::modeFromString("office") == agent::Mode::Office);
  CHECK(agent::modeFromString("design") == agent::Mode::Design);
  CHECK(agent::modeFromString("plan") == agent::Mode::Plan);
  CHECK(agent::modeFromString("planning") == agent::Mode::Plan);
  CHECK(agent::modeFromString("办公") == agent::Mode::Office);
  CHECK(agent::modeFromString("设计") == agent::Mode::Design);
  CHECK(agent::modeFromString("规划") == agent::Mode::Plan);
  CHECK(agent::modeFromString("编码") == agent::Mode::Coder);
  CHECK(agent::modeToString(agent::Mode::Coder) == "coder");
  CHECK(agent::modeToString(agent::Mode::Office) == "office");
  CHECK(agent::modeToString(agent::Mode::Design) == "design");
  CHECK(agent::modeToString(agent::Mode::Plan) == "plan");
  CHECK(agent::isValidModeName("office") && agent::isValidModeName("规划") &&
        agent::isValidModeName("编码"));
  CHECK(!agent::isValidModeName("bogus") && !agent::isValidModeName("你好"));
  // coder keeps the full standard surface
  CHECK(agent::modeAllowsTool(agent::Mode::Coder, "verify"));
  CHECK(agent::modeAllowsTool(agent::Mode::Coder, "shell_exec"));
  CHECK(agent::modeToolAllowlist(agent::Mode::Coder).empty());
  // office: documents, not dev machinery
  CHECK(agent::modeAllowsTool(agent::Mode::Office, "file_write"));
  CHECK(agent::modeAllowsTool(agent::Mode::Office, "shell_exec"));
  CHECK(!agent::modeAllowsTool(agent::Mode::Office, "verify"));
  CHECK(!agent::modeAllowsTool(agent::Mode::Office, "desktop_click"));
  CHECK(!agent::modeAllowsTool(agent::Mode::Office, "subagent"));
  // design: adds desktop_* for inspecting real screens
  CHECK(agent::modeAllowsTool(agent::Mode::Design, "desktop_click"));
  CHECK(agent::modeAllowsTool(agent::Mode::Design, "shell_exec"));
  CHECK(!agent::modeAllowsTool(agent::Mode::Design, "verify"));
  // plan: research + write only, nothing executes
  CHECK(agent::modeAllowsTool(agent::Mode::Plan, "web_search"));
  CHECK(agent::modeAllowsTool(agent::Mode::Plan, "file_write"));
  CHECK(!agent::modeAllowsTool(agent::Mode::Plan, "shell_exec"));
  CHECK(!agent::modeAllowsTool(agent::Mode::Plan, "desktop_click"));
  // every restrictive-mode allowlist covers finish (turns must be endable)
  for (agent::Mode m : {agent::Mode::Minimal, agent::Mode::Office, agent::Mode::Design,
                        agent::Mode::Plan}) {
    CHECK(agent::modeAllowsTool(m, "finish"));
    CHECK(agent::modeAllowsTool(m, "ask_user"));
    CHECK(!agent::modeInstructions(m).empty());
  }
  CHECK(agent::modeInstructions(agent::Mode::Coder).find("tests") != std::string::npos);
  CHECK(agent::modeNames().size() == 9);
  CHECK(agent::modeFromString("auto") == agent::Mode::Auto);
  CHECK(agent::isValidModeName("auto"));
  {
    auto ex = agent::modeExtraTools(agent::Mode::Ptc);
    CHECK(ex.size() == 1 && ex[0] == "run_code");
    ex = agent::modeExtraTools(agent::Mode::Creator);
    CHECK(ex.size() == 2 && ex[0] == "list_tools" && ex[1] == "get_config");
    CHECK(agent::modeExtraTools(agent::Mode::Standard).empty());
    CHECK(!agent::modeInstructions(agent::Mode::Minimal).empty());
    CHECK(!agent::modeInstructions(agent::Mode::Ptc).empty());
    CHECK(agent::modeInstructions(agent::Mode::Standard).empty());
  }

  // run_code: sequential program with $var interpolation
  {
    agent::ToolRegistry rc;
    mini::Value none = mini::Value::makeObject();
    rc.add({.name = "echo",
            .description = "echo text",
            .parameters = none,
            .run = [](std::string const& a) {
              mini::Value v;
              mini::tryParse(a, v);
              return v.has("text") ? v.get("text")->asString() : "";
            }});
    rc.add({.name = "shout",
            .description = "uppercase text",
            .parameters = none,
            .run = [](std::string const& a) {
              mini::Value v;
              mini::tryParse(a, v);
              std::string s = v.has("text") ? v.get("text")->asString() : "";
              for (auto& c : s) c = (char)std::toupper((unsigned char)c);
              return s;
            }});

    out = agent::toolRunCode(rc,
                             "{\"steps\":[{\"tool\":\"echo\",\"arguments\":{\"text\":\"hi\"},"
                             "\"var\":\"a\"},{\"tool\":\"shout\",\"arguments\":{\"text\":"
                             "\"{$a}!\"}}]}");
    CHECK(out.find("\"ok\":true") != std::string::npos);
    CHECK(out.find("\"output\":\"HI!\"") != std::string::npos);

    // exact "$var" reference
    out = agent::toolRunCode(rc,
                             "{\"steps\":[{\"tool\":\"echo\",\"arguments\":{\"text\":\"xy\"},"
                             "\"var\":\"v\"},{\"tool\":\"shout\",\"arguments\":{\"text\":\"$v\"}}]}");
    CHECK(out.find("\"output\":\"XY\"") != std::string::npos);

    // parallel batch
    out = agent::toolRunCode(rc,
                             "{\"parallel\":true,\"max_parallel\":2,\"steps\":["
                             "{\"tool\":\"echo\",\"arguments\":{\"text\":\"p1\"}},"
                             "{\"tool\":\"shout\",\"arguments\":{\"text\":\"p2\"}}]}");
    CHECK(out.find("\"ok\":true") != std::string::npos);
    CHECK(out.find("\"steps\":2") != std::string::npos);

    // failing step propagates ok:false
    out = agent::toolRunCode(rc,
                             "{\"steps\":[{\"tool\":\"echo\",\"arguments\":{\"text\":\"x\"},"
                             "\"var\":\"a\"},{\"tool\":\"missing_tool\",\"arguments\":{}}]}");
    CHECK(out.find("\"ok\":false") != std::string::npos);
    CHECK(out.find("unknown") != std::string::npos);

    // malformed program
    out = agent::toolRunCode(rc, "{}");
    CHECK(out.find("error") != std::string::npos);
    out = agent::toolRunCode(rc, "not json");
    CHECK(out.find("error") != std::string::npos);
  }

  std::remove("agent_test_tmp.txt");
  std::remove("agent_test_tmp_big.txt");

  // ---- workspace policy helpers ----
  {
    std::string root = agent::normalizeWorkspacePath("out");
    CHECK(!root.empty());
    CHECK(root.back() != '/');                       // trailing slash trimmed
    CHECK(agent::pathWithinNormalizedRoot(root, root));                    // self
    CHECK(agent::pathWithinNormalizedRoot(root, root + "/a/b.txt"));       // child
    CHECK(!agent::pathWithinNormalizedRoot(root, root + "x"));             // sibling
    CHECK(agent::pathWithinNormalizedRoot("/a", "/a/b"));
    CHECK(!agent::pathWithinNormalizedRoot("/a", "/ab/c"));
    // ".." must collapse and can escape the root
    std::string esc = agent::normalizeWorkspacePath("out/../secret");
    CHECK(!agent::pathWithinNormalizedRoot(root, esc));
    std::string inner = agent::normalizeWorkspacePath("out/./sub/../x");
    CHECK(agent::pathWithinNormalizedRoot(root, inner));
  }
  {
    auto t = agent::toolPathTargets("file_read", "{\"path\":\"out/a.txt\"}");
    CHECK(t.size() == 1 && t[0] == "out/a.txt");
    auto none = agent::toolPathTargets("file_read", "{\"path\":\"\"}");
    CHECK(none.empty());
    // shell: absolute + relative-with-sep tokens become candidates; flags don't
    auto sh = agent::toolPathTargets(
        "shell_exec",
        "{\"command\":\"copy /Y src\\\\a.txt C:\\\\Windows\\\\b.txt && echo hi\"}");
    bool hasSrc = false, hasAbs = false, hasEcho = false;
    for (auto const& s : sh) {
      if (s.find("src") != std::string::npos) hasSrc = true;
      if (s[1] == ':') hasAbs = true;
      if (s == "hi") hasEcho = true;
    }
    CHECK(hasSrc);
    CHECK(hasAbs);
    CHECK(!hasEcho);   // bare word not a path
    // quoted absolute path is unquoted before scanning
    auto q = agent::commandPathCandidates("\"C:\\Program Files\\x\" run");
    bool quoted = false;
    for (auto const& s : q)
      if (s == "C:\\Program Files\\x") quoted = true;
    CHECK(quoted);
    CHECK(agent::toolPathTargets("web_fetch", "{\"url\":\"http://x\"}").empty());
  }
  {
    // registry guard blocks a call and the message reaches the model
    agent::ToolRegistry reg;
    agent::registerBuiltinTools(reg);
    int calls = 0;
    reg.setGuard([&](std::string const& tool, std::string const& args) {
      calls++;
      agent::ToolRegistry::GuardResult r;
      if (tool == "file_write" && args.find("outside") != std::string::npos) {
        r.verdict = agent::ToolRegistry::GuardVerdict::Deny;
        r.message = "denied-outside";
      }
      return r;
    });
    std::string out = reg.run("file_write", "{\"path\":\"/tmp/outside\",\"content\":\"x\"}");
    CHECK(out.find("denied-outside") != std::string::npos);
    CHECK(calls == 1);
    // allowed path: guard consulted, tool actually runs (file created under out)
    std::string out2 = reg.run("file_write", "{\"path\":\"agent_ws_ok.txt\",\"content\":\"x\"}");
    CHECK(calls == 2);
    CHECK(out2.find("denied-outside") == std::string::npos);
    std::remove("agent_ws_ok.txt");
  }
  {
    // Reliability: concurrent run()/find()/override()/revert()/add()/remove()
    // from multiple threads must be safe (no iterator/reference invalidation,
    // no deadlock). The registry copies what it needs under its mutex and runs
    // the tool body unlocked.
    agent::ToolRegistry reg;
    std::atomic<int> calls{0};
    {
      agent::Tool t;
      t.name = "conc";
      t.description = "concurrency probe";
      t.enabled = true;
      t.run = [&calls](std::string const&) {
        calls.fetch_add(1, std::memory_order_relaxed);
        return std::string("{\"ok\":true}");
      };
      reg.add(t);
    }
    CHECK(reg.run("conc", "{}").find("true") != std::string::npos);  // warm-up
    std::atomic<bool> stop{false};
    std::atomic<int> badResults{0};
    std::vector<std::thread> threads;
    for (int r = 0; r < 4; r++) {
      threads.emplace_back([&]() {
        while (!stop.load(std::memory_order_relaxed)) {
          std::string out = reg.run("conc", "{}");
          if (out.find("true") == std::string::npos)
            badResults.fetch_add(1, std::memory_order_relaxed);
          (void)reg.find("conc");
          (void)reg.names();
          (void)reg.enabledNames();
          (void)reg.toolsJson({"conc"});
          reg.setEnabled("conc", true);
        }
      });
    }
    threads.emplace_back([&]() {
      for (int i = 0; i < 200; i++) {
        agent::Tool patch;
        patch.description = "patched";
        patch.run = [](std::string const&) { return std::string("{\"patched\":true}"); };
        reg.override("conc", patch);
        std::string out = reg.run("conc", "{}");
        if (out.find("true") == std::string::npos)
          badResults.fetch_add(1, std::memory_order_relaxed);
        reg.revert("conc");
        agent::Tool tmp;
        tmp.name = "conc_tmp";
        tmp.enabled = true;
        tmp.run = [](std::string const&) { return std::string("{}"); };
        reg.add(tmp);
        reg.remove("conc_tmp");
      }
      stop.store(true, std::memory_order_relaxed);
    });
    for (auto& th : threads) th.join();
    CHECK(badResults.load() == 0);
    CHECK(calls.load() > 0);
    CHECK(reg.find("conc_tmp") == nullptr);
    CHECK(reg.find("conc") != nullptr);
  }

  // finish tool: explicit end marker with optional status.
  {
    agent::ToolRegistry reg;
    agent::registerBuiltinTools(reg);
    CHECK(reg.find("finish") != nullptr);
    std::string done = agent::toolFinish("{\"summary\":\"done\"}");
    CHECK(done.find("\"finished\":true") != std::string::npos);
    CHECK(done.find("\"status\":\"done\"") != std::string::npos);
    std::string blocked = agent::toolFinish("{\"status\":\"blocked\",\"summary\":\"x\"}");
    CHECK(blocked.find("\"status\":\"blocked\"") != std::string::npos);
    CHECK(blocked.find("\"ok\":true") != std::string::npos);
  }

#ifndef _WIN32
  // Cancellation kills the foreground shell's process group promptly.
  {
    auto flag = std::make_shared<std::atomic<bool>>(false);
    agent::setToolCancelFlag(flag);
    std::thread killer([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
      flag->store(true);
    });
    auto t0 = std::chrono::steady_clock::now();
    std::string r = agent::toolShellExec("{\"command\":\"sleep 20; echo LATE\"}");
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - t0).count();
    killer.join();
    agent::setToolCancelFlag(nullptr);
    mini::Value v;
    CHECK(mini::tryParse(r, v));
    CHECK(v.get("cancelled") && v.get("cancelled")->asBool());
    CHECK(v.get("output")->asString().find("LATE") == std::string::npos);
    CHECK(ms < 5000);
  }
#endif

  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
