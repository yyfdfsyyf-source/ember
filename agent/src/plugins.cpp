#include "agent/plugins.hpp"
#include "minijson.hpp"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <utility>

namespace agent {

namespace fs = std::filesystem;

namespace {

std::string errStr(std::string const& m) {
  mini::Value e = mini::Value::makeObject();
  e.set("error", mini::Value::makeString(m));
  return mini::dump(e);
}

std::string miniStr(mini::Value const* v) { return v ? v->asString() : ""; }

// Shared shape for the initialize result's "skills" and the manifest's
// "skills": an array of markdown strings or {name, content} objects.
std::vector<PluginSkill> parseSkillsArray(mini::Value const* arr) {
  std::vector<PluginSkill> out;
  if (!arr || arr->type != mini::Value::Array) return out;
  for (auto const& s : arr->arr) {
    if (s.type == mini::Value::String) {
      if (!s.s.empty()) out.push_back({"", s.s});
    } else if (s.type == mini::Value::Object) {
      PluginSkill sk;
      sk.name = miniStr(s.get("name"));
      mini::Value const* c = s.get("content");
      if (!c) c = s.get("text");
      if (c && c->type == mini::Value::String) sk.content = c->s;
      if (!sk.content.empty()) out.push_back(std::move(sk));
    }
  }
  return out;
}

}  // namespace

std::string PluginProcess::start(std::string const& exePath,
                                 std::vector<std::string> const& args,
                                 std::vector<std::pair<std::string, std::string>> const& env) {
  stop();
  setName(fs::path(exePath).filename().string());
  if (!spawnChild(exePath, args, env)) {
    return "plugin: cannot start '" + exePath + "'";
  }

  // Plugin handshake (empty params; the plugin names itself in the result).
  std::string resp = request("initialize", "{}", 10000);
  if (resp.empty()) {
    stop();
    return "plugin: no response from '" + name() + "' (" + lastError() + ")";
  }
  mini::Value v;
  if (!mini::tryParse(resp, v) || v.type != mini::Value::Object || v.has("error")) {
    stop();
    return "plugin: bad initialize response from '" + name() + "'";
  }
  mini::Value const* r = v.get("result");
  if (r) {
    if (mini::Value const* nm = r->get("name")) setName(nm->asString());
    loadSkills(r);
  }
  loadHooks();
  return "";
}

std::string PluginProcess::startMcp(McpConfig const& cfg) {
  stop();
  setName(cfg.name);
  prefix_ = cfg.name + "_";
  if (!spawnChild(cfg.command, cfg.args, cfg.env)) {
    return "mcp: cannot start '" + cfg.command + "'";
  }

  // MCP initialize: unlike plugins, the server requires protocol params and
  // answers with protocolVersion/capabilities/serverInfo.
  mini::Value params = mini::Value::makeObject();
  params.set("protocolVersion", mini::Value::makeString("2025-06-18"));
  params.set("capabilities", mini::Value::makeObject());
  mini::Value ci = mini::Value::makeObject();
  ci.set("name", mini::Value::makeString("ember"));
  ci.set("version", mini::Value::makeString("1.0"));
  params.set("clientInfo", std::move(ci));
  std::string resp = request("initialize", mini::dump(params), 10000);
  if (resp.empty()) {
    stop();
    return "mcp: initialize failed: " + lastError();
  }
  mini::Value v;
  if (!mini::tryParse(resp, v) || v.type != mini::Value::Object || v.has("error")) {
    stop();
    return "mcp: bad initialize response from '" + name() + "'";
  }
  // notifications/initialized -> the server may then accept tools/list.
  if (!notify("notifications/initialized", "{}")) {
    stop();
    return "mcp: write failed";
  }
  return "";
}

void PluginProcess::loadHooks() {
  hooks_.clear();
  // A short timeout: plugins that do not speak the extension typically answer
  // unknown methods with an error (fine) — but a silent one must not stall
  // every startup for the full 10 s request budget.
  std::string raw = request("hooks/list", "{}", 3000);
  if (raw.empty()) return;
  mini::Value v;
  if (!mini::tryParse(raw, v) || v.type != mini::Value::Object) return;
  mini::Value const* r = v.get("result");
  mini::Value const* hs = r ? r->get("hooks") : nullptr;
  if (hs && hs->type == mini::Value::Array) {
    for (auto const& h : hs->arr) {
      if (h.type == mini::Value::String && !h.s.empty()) hooks_.push_back(h.s);
    }
  }
}

void PluginProcess::loadSkills(mini::Value const* result) {
  skills_.clear();
  if (!result) return;
  skills_ = parseSkillsArray(result->get("skills"));
}

bool PluginProcess::hasHook(std::string const& event) const {
  return std::find(hooks_.begin(), hooks_.end(), event) != hooks_.end();
}

std::string PluginProcess::callPluginTool(std::string const& toolName,
                                          std::string const& argsJson) {
  mini::Value params = mini::Value::makeObject();
  params.set("name", mini::Value::makeString(toolName));
  mini::Value am = mini::Value::makeObject();
  if (!mini::tryParse(argsJson, am) || am.type != mini::Value::Object) {
    return errStr("plugin tool arguments must be a JSON object");
  }
  params.set("arguments", std::move(am));
  std::string out = request("tools/call", mini::dump(params));
  mini::Value rv;
  if (!mini::tryParse(out, rv) || rv.type != mini::Value::Object) {
    return errStr("plugin call failed: " + lastError());
  }
  if (rv.has("error")) {
    mini::Value const* e = rv.get("error");
    return errStr("plugin error: " + miniStr(e ? e->get("message") : nullptr));
  }
  // Result content is either a plain string (plugin protocol) or an MCP
  // content array; MCP marks failures with isError.
  if (mini::Value const* res = rv.get("result")) {
    mini::Value const* c = res->get("content");
    bool isErr = false;
    if (mini::Value const* ie = res->get("isError")) isErr = ie->asBool(false);
    std::string text;
    if (c && c->type == mini::Value::String) {
      text = c->s;
    } else if (c && c->type == mini::Value::Array) {
      for (auto const& item : c->arr) {
        if (item.type == mini::Value::String) {
          if (!text.empty()) text += "\n";
          text += item.s;
        } else if (item.type == mini::Value::Object) {
          std::string ct = miniStr(item.get("type"));
          if (ct == "text") {
            if (!text.empty()) text += "\n";
            text += miniStr(item.get("text"));
          } else if (ct == "image") {
            std::string mt = miniStr(item.get("mimeType"));
            if (!text.empty()) text += "\n";
            text += "[image" + (mt.empty() ? "]" : " " + mt + "]");
          } else {
            if (!text.empty()) text += "\n";
            text += mini::dump(item);
          }
        }
      }
    }
    if (isErr) return errStr(text.empty() ? "mcp tool failed" : text);
    return text;
  }
  return errStr("plugin call returned no result");
}

std::string PluginProcess::registerTools(ToolRegistry& reg, std::string const& prefix,
                                         std::vector<std::string>* addedNames,
                                         std::vector<std::string>* overriddenNames) {
  mini::Value resp;
  std::string raw = request("tools/list", "{}", 10000);
  if (!mini::tryParse(raw, resp) || resp.type != mini::Value::Object || !resp.has("result")) {
    return "plugin: bad tools/list from '" + name() + "'";
  }
  mini::Value const* r = resp.get("result");
  mini::Value const* tools = r ? r->get("tools") : nullptr;
  if (!tools || tools->type != mini::Value::Array) {
    return "plugin: tools/list without tools array from '" + name() + "'";
  }
  int added = 0;
  int skippedOverrides = 0;
  for (auto const& t : tools->arr) {
    if (t.type != mini::Value::Object) continue;
    PluginSpec spec;
    spec.name = miniStr(t.get("name"));
    if (spec.name.empty()) continue;
    spec.description = miniStr(t.get("description"));
    // Plugins use "parameters"; MCP servers use "inputSchema" (JSON Schema).
    mini::Value const* params = t.get("parameters");
    if (!params || params->type != mini::Value::Object) params = t.get("inputSchema");
    if (params && params->type == mini::Value::Object) spec.parameters = *params;
    if (mini::Value const* e = t.get("enabled")) spec.enabled = e->asBool(true);
    if (mini::Value const* tg = t.get("target")) spec.target = tg->asString();
    if (mini::Value const* rp = t.get("replace")) spec.replace = rp->asBool(false);

    // Override extension (native plugins only): patch an existing tool in
    // place instead of adding a new one. Metadata always applies; the
    // implementation moves to the plugin only with replace=true. Unknown
    // targets are skipped (counted, but they do not fail the batch).
    if (prefix.empty() && !spec.target.empty()) {
      Tool patch;
      patch.name = spec.target;
      patch.description = spec.description;
      patch.parameters = spec.parameters;
      if (spec.replace) {
        patch.run = [this, spec](std::string const& argsJson) {
          return callPluginTool(spec.name, argsJson);
        };
      }
      if (reg.override(spec.target, std::move(patch))) {
        added++;
        if (overriddenNames) overriddenNames->push_back(spec.target);
        continue;
      }
      skippedOverrides++;
      continue;
    }

    Tool tool;
    tool.name = prefix + spec.name;
    tool.description = spec.description;
    tool.parameters = std::move(spec.parameters);
    tool.enabled = spec.enabled;
    tool.run = [this, spec](std::string const& argsJson) {
      return callPluginTool(spec.name, argsJson);
    };
    if (addedNames) addedNames->push_back(tool.name);
    reg.add(std::move(tool));
    added++;
  }
  toolCount_ = (size_t)added;
  if (added == 0 && skippedOverrides > 0) {
    return "plugin '" + name() + "': all " + std::to_string(skippedOverrides) +
           " override targets are unknown";
  }
  return added == 0 ? "plugin '" + name() + "' advertised no tools" : "";
}

void emitPluginEvent(std::vector<std::unique_ptr<PluginProcess>> const& plugins,
                     std::string const& event, mini::Value params) {
  params.set("event", mini::Value::makeString(event));
  std::string body = mini::dump(params);
  for (auto const& p : plugins) {
    if (!p || !p->running() || !p->hasHook(event)) continue;
    p->notify("events/emit", body);
  }
}

std::string pluginSkillsText(std::vector<std::unique_ptr<PluginProcess>> const& plugins) {
  std::string out;
  for (auto const& p : plugins) {
    if (!p) continue;
    for (auto const& s : p->skills()) {
      if (s.content.empty()) continue;
      out += "Plugin skill";
      if (!s.name.empty()) out += " (" + s.name + ")";
      out += ":\n";
      out += s.content;
      out += "\n\n";
    }
  }
  while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
  if (out.size() > 8000) {
    out.resize(8000);
    out += "\n...[truncated]";
  }
  return out;
}

PluginManifest readPluginManifest(std::string const& dir) {
  PluginManifest mf;
  std::error_code ec;
  fs::path p = fs::path(dir) / "plugin.json";
  if (!fs::is_regular_file(p, ec)) return mf;
  std::ifstream in(p, std::ios::binary);
  if (!in) return mf;
  std::stringstream ss;
  ss << in.rdbuf();
  mini::Value v;
  if (!mini::tryParse(ss.str(), v) || v.type != mini::Value::Object) return mf;
  if (mini::Value const* n = v.get("name"); n && n->type == mini::Value::String)
    mf.name = n->s;
  if (mini::Value const* ver = v.get("version"); ver && ver->type == mini::Value::String)
    mf.version = ver->s;
  if (mini::Value const* en = v.get("entry")) {
    if (en->type == mini::Value::String && !en->s.empty()) {
      mf.entries.push_back(en->s);
    } else if (en->type == mini::Value::Array) {
      for (auto const& x : en->arr)
        if (x.type == mini::Value::String && !x.s.empty()) mf.entries.push_back(x.s);
    }
  }
  mf.skills = parseSkillsArray(v.get("skills"));
  return mf;
}

std::string loadPluginDir(std::string const& dir, ToolRegistry& reg,
                          std::vector<std::unique_ptr<PluginProcess>>& out,
                          std::vector<LoadedPluginInfo>* info) {
  std::error_code ec;
  if (!fs::is_directory(dir, ec)) return "plugin dir not found: " + dir;
  PluginManifest mf = readPluginManifest(dir);
  bool const manifestMode = !mf.entries.empty();

  std::vector<fs::path> exes;
  if (manifestMode) {
    for (auto const& e : mf.entries) {
      fs::path p = fs::path(dir) / e;
      if (!fs::is_regular_file(p, ec)) {
#ifdef _WIN32
        // A bare stem is accepted on Windows ("entry": "plugin_echo").
        fs::path withExe = p.string() + ".exe";
        if (fs::is_regular_file(withExe, ec)) {
          p = withExe;
        } else
#endif
        return "plugin manifest entry not found: " + e + " (in " + dir + ")";
      }
      exes.push_back(p);
    }
  } else {
    for (auto const& e : fs::directory_iterator(dir, ec)) {
#ifdef _WIN32
      if (e.is_regular_file(ec) && e.path().extension().string() == ".exe")
        exes.push_back(e.path());
#else
      if (e.is_regular_file(ec) && (e.path().filename().string()[0] != '.')) {
        std::error_code xec;
        if ((fs::status(e.path(), xec).permissions() & fs::perms::owner_exec) !=
            fs::perms::none)
          exes.push_back(e.path());
      }
#endif
    }
    std::sort(exes.begin(), exes.end());
  }

  size_t loaded = 0;
  for (auto const& exe : exes) {
    auto p = std::make_unique<PluginProcess>();
    std::string e = p->start(exe.string());
    if (!e.empty()) {
      // Scan mode silently skips non-plugins; a manifest entry the dir vouches
      // for is a hard error.
      if (manifestMode) return e;
      continue;
    }
    LoadedPluginInfo li;
    e = p->registerTools(reg, "", &li.added, &li.overrides);
    if (!e.empty() && !manifestMode) continue;  // legacy: tools-less = skip
    // A manifest plugin may legitimately carry only hooks/skills.
    if (!mf.version.empty()) p->setVersion(mf.version);
    for (auto const& s : mf.skills) p->addSkill(s);
    out.push_back(std::move(p));
    if (info) info->push_back(std::move(li));
    loaded++;
  }
  if (loaded == 0 && manifestMode) return "plugin manifest loaded nothing: " + dir;
  return "";
}

std::string startPluginsFromDir(std::string const& dir, ToolRegistry& reg,
                                std::vector<std::unique_ptr<PluginProcess>>& out) {
  return loadPluginDir(dir, reg, out, nullptr);
}

std::string defaultManagedPluginsDir() {
#ifdef _WIN32
  if (char const* l = std::getenv("LOCALAPPDATA"); l && *l)
    return std::string(l) + "\\Ember\\plugins";
#else
  if (char const* x = std::getenv("XDG_DATA_HOME"); x && *x)
    return std::string(x) + "/ember/plugins";
  if (char const* h = std::getenv("HOME"); h && *h)
    return std::string(h) + "/.local/share/ember/plugins";
#endif
  return ".ember-plugins";
}

}  // namespace agent
