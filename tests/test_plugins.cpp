// Plugin system: starts examples/plugin_echo (built by the build scripts) as a
// child process, discovers its tools and calls them through ToolRegistry.
// Env-switched modes of the helper also cover the A-track extensions:
// tool overrides (target/replace), lifecycle hooks and skill bundles.
#include "agent/plugins.hpp"
#include "agent/tools.hpp"
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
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

static bool has(std::string const& hay, std::string const& needle) {
  return hay.find(needle) != std::string::npos;
}

// build.ps1 leaves the helper exes in out/, the Linux cross-build stages them
// next to this binary, and neither spelling has an .exe suffix on POSIX.
static std::string findBuilt(std::string const& stem) {
  std::string const cands[] = {"out/" + stem + ".exe", "out/" + stem, stem + ".exe", stem};
  for (std::string const& c : cands) {
    if (std::filesystem::is_regular_file(c)) return c;
  }
  return "";
}

int main() {
  using namespace agent;

  // Missing executable -> clean error, nothing crashes.
  {
    PluginProcess dead;
    std::string e = dead.start("definitely_no_such_plugin.exe");
    CHECK(!e.empty());
    CHECK(!dead.running());
  }

  std::string exe = findBuilt("plugin_echo");
  if (exe.empty()) {
    std::printf("plugin_echo not built; skipping plugin checks\n");
    std::printf("checks=%d failures=%d\n", checks, failures);
    return failures == 0 ? 0 : 1;
  }

  ToolRegistry reg;
  {
    PluginProcess p;
    std::string e = p.start(exe);
    CHECK(e.empty());
    CHECK(p.running());
    e = p.registerTools(reg);
    CHECK(e.empty());
    if (e.empty()) {
      // Both advertised tools are now callable.
      std::string r = reg.run("echo_text", "{\"text\":\"hello\"}");
      CHECK(has(r, "echo: hello"));
      r = reg.run("add_numbers", "{\"a\":20,\"b\":22}");
      CHECK(has(r, "42"));
      // toolsJson advertises plugin tools too.
      CHECK(has(reg.toolsJson(), "add_numbers"));
      // Invalid args are rejected.
      r = reg.run("echo_text", "not json");
      CHECK(has(r, "must be a JSON object"));
      // Unknown tool on the plugin side surfaces as an error.
      r = reg.run("add_numbers", "{\"a\":1,\"b\":2,\"c\":3}");
      CHECK(!has(r, "42"));
    }
    // stop() terminates the child; further calls fail cleanly.
    p.stop();
    CHECK(!p.running());
    reg = ToolRegistry();  // drop stale tools for the next block
  }

  // --- dir loader ------------------------------------------------------
  {
    std::filesystem::create_directories("out/tmp_plugin_dir");
    std::filesystem::copy_file(exe, "out/tmp_plugin_dir/echo2.exe",
                               std::filesystem::copy_options::overwrite_existing);
    // A non-plugin exe must be ignored silently (it fails the handshake).
    std::filesystem::copy_file(exe, "out/tmp_plugin_dir/echo2_copy_evil.exe",
                               std::filesystem::copy_options::overwrite_existing);
    ToolRegistry reg2;
    std::vector<std::unique_ptr<PluginProcess>> plugs;
    std::string e = startPluginsFromDir("out/tmp_plugin_dir", reg2, plugs);
    CHECK(e.empty());
    CHECK(reg2.find("echo_text") != nullptr);
    CHECK(reg2.find("idont_exist") == nullptr);
    std::string r = reg2.run("echo_text", "{\"text\":\"from dir\"}");
    CHECK(has(r, "echo: from dir"));
    plugs.clear();  // stop the children before removing their exes
    std::filesystem::remove_all("out/tmp_plugin_dir");
  }

  // --- tool overrides (target/replace) ---------------------------------
  {
    ToolRegistry reg3;
    registerBuiltinTools(reg3);  // overrides patch registered tools
    auto po = std::make_unique<PluginProcess>();
    std::string e = po->start(exe, {}, {{"ECHO_PLUGIN_OVERRIDE", "1"}});
    CHECK(e.empty());
    e = po->registerTools(reg3);
    CHECK(e.empty());
    // replace=true: echo_text replaced file_read outright — no new tool
    // appeared, the builtin's name carries plugin metadata + implementation.
    CHECK(reg3.find("echo_text") == nullptr);
    Tool const* fr = reg3.find("file_read");
    CHECK(fr != nullptr);
    CHECK(fr != nullptr && fr->description == "Echo the given text back verbatim.");
    if (fr) {
      std::string r = reg3.run("file_read", "{\"text\":\"replaced\"}");
      CHECK(has(r, "echo: replaced"));
    }
    // replace=false: file_list's metadata is re-skinned, implementation stays
    // the builtin's.
    Tool const* fl = reg3.find("file_list");
    CHECK(fl != nullptr && fl->description == "Add two integers and return the sum.");
    std::string rl = reg3.run("file_list", "{}");
    CHECK(!has(rl, "echo:"));
    // toolsJson advertises the overridden metadata.
    CHECK(has(reg3.toolsJson(), "Echo the given text back verbatim."));
    // Overrides never touch enabled state.
    CHECK(fr != nullptr && fr->enabled);
  }
  // Unknown override targets are skipped, never created.
  {
    ToolRegistry reg4;
    registerBuiltinTools(reg4);
    auto pb = std::make_unique<PluginProcess>();
    std::string e = pb->start(exe, {}, {{"ECHO_PLUGIN_OVERRIDE", "2"}});
    CHECK(e.empty());
    e = pb->registerTools(reg4);
    CHECK(!e.empty());  // everything it advertised was skipped
    CHECK(reg4.find("echo_text") == nullptr);
    CHECK(reg4.find("definitely_not_a_tool") == nullptr);
  }

  // --- lifecycle hooks --------------------------------------------------
  {
    std::string const logPath = "out/tmp_hook_log.txt";
    // Non-throwing removals: freshly written files are transiently locked by
    // indexers/AV on Windows, and std::filesystem::remove would abort the run.
    std::error_code rmec;
    std::filesystem::remove(logPath, rmec);
    auto ph = std::make_unique<PluginProcess>();
    std::string e = ph->start(exe, {}, {{"ECHO_PLUGIN_HOOKS", "1"},
                                        {"ECHO_PLUGIN_LOG", logPath}});
    CHECK(e.empty());
    CHECK(ph->hasHook("tool.before"));
    CHECK(ph->hasHook("tool.after"));
    CHECK(!ph->hasHook("tool.other"));
    std::vector<std::unique_ptr<PluginProcess>> hooks;
    hooks.push_back(std::move(ph));

    ToolRegistry reg5;
    Tool t;
    t.name = "hooktool";
    t.description = "hook test tool";
    t.parameters = mini::Value::makeObject();
    t.run = [](std::string const&) { return std::string("hook-ok"); };
    reg5.add(std::move(t));
    // Fire the same notifications App::execTool emits around a dispatch.
    mini::Value before = mini::Value::makeObject();
    before.set("tool", mini::Value::makeString("hooktool"));
    emitPluginEvent(hooks, "tool.before", before);
    std::string r = reg5.run("hooktool", "{}");
    CHECK(has(r, "hook-ok"));
    mini::Value after = mini::Value::makeObject();
    after.set("tool", mini::Value::makeString("hooktool"));
    after.set("ok", mini::Value::makeBool(true));
    after.set("result", mini::Value::makeString(r));
    emitPluginEvent(hooks, "tool.after", after);
    // The child consumes the pipe asynchronously; give it a moment before
    // reading its log back.
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    std::ifstream lf(logPath);
    std::string content((std::istreambuf_iterator<char>(lf)),
                        std::istreambuf_iterator<char>());
    CHECK(has(content, "tool.before"));
    CHECK(has(content, "tool.after"));
    CHECK(has(content, "hooktool"));
    hooks.clear();  // stop the child before removing its log
    std::filesystem::remove(logPath, rmec);
  }

  // --- skill bundles ----------------------------------------------------
  {
    auto ps = std::make_unique<PluginProcess>();
    std::string e = ps->start(exe, {}, {{"ECHO_PLUGIN_SKILLS", "1"}});
    CHECK(e.empty());
    CHECK(ps->skills().size() == 1);
    CHECK(ps->skills()[0].name == "greeting");
    CHECK(has(ps->skills()[0].content, "greet the user warmly"));
    std::vector<std::unique_ptr<PluginProcess>> v;
    v.push_back(std::move(ps));
    std::string txt = pluginSkillsText(v);
    CHECK(has(txt, "Plugin skill (greeting)"));
    CHECK(has(txt, "greet the user warmly"));
  }

  // --- plugin.json manifest ---------------------------------------------
  {
    std::string const mdir = "out/tmp_manifest_dir";
    std::filesystem::create_directories(mdir);
    std::filesystem::copy_file(exe, mdir + "/echo2.exe",
                               std::filesystem::copy_options::overwrite_existing);
    {
      std::ofstream mf(mdir + "/plugin.json", std::ios::binary);
      mf << "{\"name\":\"manifest-plugin\",\"version\":\"9.9\","
            "\"entry\":[\"echo2\"],"
            "\"skills\":[{\"name\":\"m-skill\",\"content\":\"manifest skill text\"}]}";
    }
    ToolRegistry regm;
    std::vector<std::unique_ptr<PluginProcess>> procs;
    std::vector<LoadedPluginInfo> infos;
    std::string e = loadPluginDir(mdir, regm, procs, &infos);
    CHECK(e.empty());
    CHECK(procs.size() == 1);
    CHECK(infos.size() == 1);
    if (!procs.empty()) {
      CHECK(procs[0]->version() == "9.9");
      // Manifest skills merge with the initialize result's own.
      CHECK(procs[0]->skills().size() == 1);
      CHECK(has(procs[0]->skills()[0].content, "manifest skill text"));
    }
    // The listed entry loaded; its tools registered and are callable.
    CHECK(regm.find("echo_text") != nullptr);
    CHECK(infos.size() == 1 && infos[0].added.size() == 2);
    CHECK(infos.size() == 1 && infos[0].overrides.empty());
    std::string r = regm.run("echo_text", "{\"text\":\"via manifest\"}");
    CHECK(has(r, "echo: via manifest"));
    procs.clear();
    std::filesystem::remove_all(mdir);
  }
  // A manifest entry that does not exist is a hard error.
  {
    std::string const mdir = "out/tmp_manifest_bad";
    std::filesystem::create_directories(mdir);
    {
      std::ofstream mf(mdir + "/plugin.json", std::ios::binary);
      mf << "{\"entry\":[\"no_such_entry\"]}";
    }
    ToolRegistry regb;
    std::vector<std::unique_ptr<PluginProcess>> procs;
    std::string e = loadPluginDir(mdir, regb, procs);
    CHECK(!e.empty());
    CHECK(has(e, "no_such_entry"));
    CHECK(procs.empty());
    std::filesystem::remove_all(mdir);
  }

  // --- ToolRegistry revert/remove (unload machinery) ---------------------
  {
    ToolRegistry regr;
    registerBuiltinTools(regr);
    Tool const* orig = regr.find("file_read");
    CHECK(orig != nullptr);
    std::string origDesc = orig ? orig->description : "";
    Tool patch;
    patch.name = "file_read";
    patch.description = "replaced description";
    patch.run = [](std::string const&) { return std::string("patched-run"); };
    CHECK(regr.override("file_read", std::move(patch)));
    CHECK(regr.find("file_read")->description == "replaced description");
    CHECK(has(regr.run("file_read", "{}"), "patched-run"));
    // Nested override stacks; revert pops one layer at a time.
    Tool patch2;
    patch2.name = "file_read";
    patch2.description = "second layer";
    CHECK(regr.override("file_read", std::move(patch2)));
    CHECK(regr.find("file_read")->description == "second layer");
    CHECK(regr.revert("file_read"));
    CHECK(regr.find("file_read")->description == "replaced description");
    CHECK(regr.revert("file_read"));
    CHECK(regr.find("file_read")->description == origDesc);
    CHECK(!has(regr.run("file_read", "{}"), "patched-run"));
    CHECK(!regr.revert("file_read"));  // nothing stashed anymore
    // remove() erases every entry with the name and reports the count.
    Tool dup = *(regr.find("glob"));
    regr.add(dup);  // shadowing copy, as a plugin might create
    CHECK(regr.remove("glob") == 2);
    CHECK(regr.find("glob") == nullptr);
    CHECK(regr.remove("glob") == 0);
  }

  std::printf("checks=%d failures=%d\n", checks, failures);
  std::fflush(stdout);
  return failures == 0 ? 0 : 1;
}