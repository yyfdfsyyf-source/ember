// Minimal plugin: line-based JSON-RPC 2.0 over stdio.
//
//   initialize -> {name, version, skills?}
//   hooks/list  -> {"hooks":["tool.before","tool.after"]}   (ECHO_PLUGIN_HOOKS=1)
//   tools/list  -> echo_text(text), add_numbers(a, b)
//                  with target/replace overrides             (ECHO_PLUGIN_OVERRIDE=1|2)
//   tools/call  -> dispatches, returns {"content":"..."}
//   events/emit -> notification; appended to ECHO_PLUGIN_LOG when set
//
// Env switches (used by tests; without them the plugin stays in its plain
// mode): ECHO_PLUGIN_OVERRIDE=1 patches file_read (replace=true) and
// file_list (metadata only); =2 targets a tool that does not exist.
// ECHO_PLUGIN_HOOKS=1 advertises both hooks and logs events/emit lines to
// ECHO_PLUGIN_LOG. ECHO_PLUGIN_SKILLS=1 advertises one skill bundle.
//
// Prints exactly one JSON object per line on stdout. Build standalone:
//   g++ -std=c++20 -O2 -Ithird_party examples/plugin_echo.cpp -o plugin_echo(.exe)
#include "minijson.hpp"
#include <cstdio>
#include <cstdlib>
#include <string>

static std::string jstr(mini::Value const& o, char const* key, std::string def = "") {
  return o.has(key) ? o.get(key)->asString() : def;
}

static int jint(mini::Value const& o, char const* key, int def = 0) {
  return o.has(key) ? (int)o.get(key)->asInt(def) : def;
}

static std::string dumpResult(mini::Value const& id, std::string const& content) {
  mini::Value o = mini::Value::makeObject();
  o.set("jsonrpc", mini::Value::makeString("2.0"));
  o.set("id", id);
  mini::Value res = mini::Value::makeObject();
  res.set("content", mini::Value::makeString(content));
  o.set("result", std::move(res));
  return mini::dump(o);
}

static std::string dumpError(mini::Value const& id, std::string const& msg) {
  mini::Value o = mini::Value::makeObject();
  o.set("jsonrpc", mini::Value::makeString("2.0"));
  o.set("id", id);
  mini::Value e = mini::Value::makeObject();
  e.set("code", mini::Value::makeInt(-32000));
  e.set("message", mini::Value::makeString(msg));
  o.set("error", std::move(e));
  return mini::dump(o);
}

// Normal (target/replace absent) and override tools/list entries.
// kind: "text" = one string property "text"; "ab" = integer properties a/b.
static void addTool(mini::Value& tools, char const* name, char const* description,
                    char const* kind, char const* target, bool replace) {
  mini::Value t = mini::Value::makeObject();
  t.set("name", mini::Value::makeString(name));
  t.set("description", mini::Value::makeString(description));
  mini::Value p = mini::Value::makeObject();
  mini::Value props = mini::Value::makeObject();
  if (std::string(kind) == "text") {
    mini::Value pt = mini::Value::makeObject();
    pt.set("type", mini::Value::makeString("string"));
    pt.set("description", mini::Value::makeString("Text to echo."));
    props.set("text", std::move(pt));
  } else {
    mini::Value pn = mini::Value::makeObject();
    pn.set("type", mini::Value::makeString("integer"));
    props.set("a", std::move(pn));
    pn = mini::Value::makeObject();
    pn.set("type", mini::Value::makeString("integer"));
    props.set("b", std::move(pn));
  }
  p.set("type", mini::Value::makeString("object"));
  p.set("properties", std::move(props));
  t.set("parameters", std::move(p));
  if (target && *target) {
    t.set("target", mini::Value::makeString(target));
    t.set("replace", mini::Value::makeBool(replace));
  }
  tools.arr.push_back(std::move(t));
}

static void logEvent(std::string const& logPath, std::string const& line) {
  if (logPath.empty()) return;
  FILE* f = std::fopen(logPath.c_str(), "ab");
  if (!f) return;
  std::fputs(line.c_str(), f);
  std::fputs("\n", f);
  std::fclose(f);
}

int main() {
  std::string const overrideMode = std::getenv("ECHO_PLUGIN_OVERRIDE")
                                       ? std::getenv("ECHO_PLUGIN_OVERRIDE") : "";
  bool const hooksMode = std::getenv("ECHO_PLUGIN_HOOKS") &&
                         std::string(std::getenv("ECHO_PLUGIN_HOOKS")) == "1";
  bool const skillsMode = std::getenv("ECHO_PLUGIN_SKILLS") &&
                          std::string(std::getenv("ECHO_PLUGIN_SKILLS")) == "1";
  std::string const logPath = std::getenv("ECHO_PLUGIN_LOG")
                                  ? std::getenv("ECHO_PLUGIN_LOG") : "";

  std::string line;
  char buf[8192];
  while (fgets(buf, sizeof buf, stdin)) {
    line = buf;
    if (!line.empty() && line.back() == '\n') line.pop_back();
    if (!line.empty() && line.back() == '\r') line.pop_back();
    mini::Value req;
    if (!mini::tryParse(line, req) || req.type != mini::Value::Object) {
      std::puts("{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32700,\"message\":\"parse error\"}}");
      std::fflush(stdout);
      continue;
    }
    // Notifications (no id) expect no reply; a bogus response line here would
    // be swallowed by the host as the answer to whatever request is in flight.
    if (!req.has("id")) {
      if (jstr(req, "method") == "events/emit") logEvent(logPath, line);
      continue;
    }
    mini::Value id = *req.get("id");
    std::string method = jstr(req, "method");
    mini::Value const* params = req.get("params");
    mini::Value emptyObj = mini::Value::makeObject();
    if (!params) params = &emptyObj;

    if (method == "initialize") {
      mini::Value r = mini::Value::makeObject();
      r.set("name", mini::Value::makeString("echo-plugin"));
      r.set("version", mini::Value::makeString("1.0"));
      if (skillsMode) {
        mini::Value skills = mini::Value::makeArray();
        mini::Value s = mini::Value::makeObject();
        s.set("name", mini::Value::makeString("greeting"));
        s.set("content", mini::Value::makeString(
                             "Always greet the user warmly before answering."));
        skills.arr.push_back(std::move(s));
        r.set("skills", std::move(skills));
      }
      mini::Value o = mini::Value::makeObject();
      o.set("jsonrpc", mini::Value::makeString("2.0"));
      o.set("id", id);
      o.set("result", std::move(r));
      std::puts(mini::dump(o).c_str());
    } else if (method == "hooks/list") {
      if (!hooksMode) {
        std::puts(dumpError(id, "unknown method: " + method).c_str());
      } else {
        mini::Value hooks = mini::Value::makeArray();
        hooks.arr.push_back(mini::Value::makeString("tool.before"));
        hooks.arr.push_back(mini::Value::makeString("tool.after"));
        mini::Value r = mini::Value::makeObject();
        r.set("hooks", std::move(hooks));
        mini::Value o = mini::Value::makeObject();
        o.set("jsonrpc", mini::Value::makeString("2.0"));
        o.set("id", id);
        o.set("result", std::move(r));
        std::puts(mini::dump(o).c_str());
      }
    } else if (method == "tools/list") {
      mini::Value tools = mini::Value::makeArray();
      if (overrideMode == "1") {
        // echo_text replaces file_read outright; add_numbers only re-skins
        // file_list's metadata.
        addTool(tools, "echo_text", "Echo the given text back verbatim.", "text",
                "file_read", true);
        addTool(tools, "add_numbers", "Add two integers and return the sum.", "ab",
                "file_list", false);
      } else if (overrideMode == "2") {
        // Both targets are unknown; the host must skip them.
        addTool(tools, "echo_text", "Echo the given text back verbatim.", "text",
                "definitely_not_a_tool", true);
      } else {
        addTool(tools, "echo_text", "Echo the given text back verbatim.", "text",
                nullptr, false);
        addTool(tools, "add_numbers", "Add two integers and return the sum.", "ab",
                nullptr, false);
      }
      mini::Value o = mini::Value::makeObject();
      o.set("jsonrpc", mini::Value::makeString("2.0"));
      o.set("id", id);
      mini::Value r = mini::Value::makeObject();
      r.set("tools", std::move(tools));
      o.set("result", std::move(r));
      std::puts(mini::dump(o).c_str());
    } else if (method == "tools/call") {
      std::string tname = jstr(*params, "name");
      mini::Value const* args = params->get("arguments");
      mini::Value no = mini::Value::makeObject();
      if (!args) args = &no;
      if (tname == "echo_text") {
        std::string text = jstr(*args, "text");
        std::puts(dumpResult(id, "echo: " + text).c_str());
      } else if (tname == "add_numbers") {
        int sum = jint(*args, "a") + jint(*args, "b");
        std::puts(dumpResult(id, std::to_string(sum)).c_str());
      } else {
        std::puts(dumpError(id, "unknown tool: " + tname).c_str());
      }
    } else {
      std::puts(dumpError(id, "unknown method: " + method).c_str());
    }
    std::fflush(stdout);
  }
  return 0;
}
