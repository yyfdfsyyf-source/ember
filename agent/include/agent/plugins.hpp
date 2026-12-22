#pragma once
#include "agent/rpc.hpp"
#include "agent/tools.hpp"
#include "minijson.hpp"
#include <memory>
#include <string>
#include <vector>

namespace agent {

// One native plugin = one child process speaking line-based JSON-RPC 2.0 over
// stdio (transport in rpc.hpp). The host speaks first:
//
//   -> {"jsonrpc":"2.0","id":1,"method":"initialize","params":{}}
//   <- {"jsonrpc":"2.0","id":1,"result":{"name":"...",
//                                       "skills":[{"name":"...","content":"markdown"}]}}
//   -> {"jsonrpc":"2.0","id":2,"method":"hooks/list","params":{}}
//   <- {"jsonrpc":"2.0","id":2,"result":{"hooks":["tool.before","tool.after"]}}
//   -> {"jsonrpc":"2.0","id":3,"method":"tools/list","params":{}}
//   <- {"jsonrpc":"2.0","id":3,"result":{"tools":[ToolSpec...]}}
//   -> {"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"x","arguments":{...}}}
//   <- {"jsonrpc":"2.0","id":4,"result":{"content":"text result"}}
//   -> {"jsonrpc":"2.0","method":"events/emit","params":{"event":"tool.before",...}}  (no id)
//
// The plugin must print exactly one JSON document per line on stdout and
// must not write anything else there (stderr is free for logging). A line
// without "id" is a notification and expects no reply.
//
// ToolSpec mirrors agent::Tool: {"name","description","parameters","enabled"}
// plus the override extension: {"target": "<builtin tool name>",
// "replace": true|false}. With a target, the spec patches that builtin
// instead of registering a new tool: metadata (description/parameters)
// always applies, the implementation moves to the plugin only when
// replace=true. Unknown targets are skipped.
struct PluginSpec {
  std::string name;
  std::string description;
  mini::Value parameters;
  bool enabled = true;
  std::string target;  // non-empty: override this registered tool
  bool replace = false;
};

// A markdown skill bundle advertised in the initialize result ("skills").
// Injected into the system prompt at turn start (see pluginSkillsText).
struct PluginSkill {
  std::string name;
  std::string content;
};

// One MCP stdio server (Model Context Protocol over newline-delimited JSON-RPC
// 2.0, same transport as a native plugin). The client runs the MCP handshake
// (initialize -> notifications/initialized), lists tools via tools/list and
// forwards calls via tools/call. Advertised tools are registered under a
// "<name>_" prefix so they cannot collide with built-ins or other servers.
struct McpConfig {
  std::string name;     // logical name; also the tool prefix source
  std::string command;  // executable, e.g. "npx" or a path to a server binary
  std::vector<std::string> args;
  std::vector<std::pair<std::string, std::string>> env;  // optional extra env
  bool enabled = true;
};

class PluginProcess : public RpcProcess {
 public:
  // Starts the child and blocks until initialize() and tools/list() return.
  // Extra env entries apply to the child only. On failure returns a non-empty
  // error and the process is stopped.
  std::string start(std::string const& exePath,
                    std::vector<std::string> const& args = {},
                    std::vector<std::pair<std::string, std::string>> const& env = {});
  // Starts the child as an MCP stdio server: spawn, initialize (with protocol
  // params), then the notifications/initialized ping. On failure returns a
  // non-empty error and the process is stopped.
  std::string startMcp(McpConfig const& cfg);
  // Registers every advertised tool into `reg`. When `prefix` is non-empty,
  // every tool name becomes "<prefix><name>" (MCP mode: the override extension
  // is ignored). When non-null, *addedNames receives the plain tool names and
  // *overriddenNames the builtin targets patched by the override extension.
  // Returns "" on success.
  std::string registerTools(ToolRegistry& reg, std::string const& prefix = "",
                            std::vector<std::string>* addedNames = nullptr,
                            std::vector<std::string>* overriddenNames = nullptr);
  size_t toolCount() const { return toolCount_; }

  // Lifecycle hooks advertised via hooks/list (native plugins only).
  std::vector<std::string> const& hooks() const { return hooks_; }
  bool hasHook(std::string const& event) const;
  // Markdown skill bundles advertised at initialize (plus manifest skills).
  std::vector<PluginSkill> const& skills() const { return skills_; }
  // Manifest metadata (set by the directory loader; "" when absent).
  void setVersion(std::string const& v) { version_ = v; }
  std::string const& version() const { return version_; }
  // Merge a manifest skill bundle into this process's skill list.
  void addSkill(PluginSkill const& s) { if (!s.content.empty()) skills_.push_back(s); }

 private:
  void loadHooks();
  void loadSkills(mini::Value const* initializeResult);
  // Forwards a tools/call for one advertised tool name; returns the plugin's
  // text content (or a JSON error object).
  std::string callPluginTool(std::string const& toolName, std::string const& argsJson);

  std::string prefix_;
  std::string version_;
  size_t toolCount_ = 0;
  std::vector<std::string> hooks_;
  std::vector<PluginSkill> skills_;
};

// Fans one event out to every plugin that advertised the matching hook via
// hooks/list. Fire-and-forget notifications (no id, no reply is read); MCP
// servers are not included — pass only native plugins. `params` must not
// contain the "event" key; it is set here.
void emitPluginEvent(std::vector<std::unique_ptr<PluginProcess>> const& plugins,
                     std::string const& event, mini::Value params);

// Renders every advertised skill bundle as a system-prompt section ("" when
// no plugin has skills). Capped, see implementation.
std::string pluginSkillsText(std::vector<std::unique_ptr<PluginProcess>> const& plugins);

// A dir/plugin.json manifest (all fields optional):
//   {"name":"...", "version":"...", "entry":["plugin.exe" | "plugin"],
//    "skills":[{"name":"...","content":"markdown"}]}
// Without a manifest, every plugin-capable executable in the dir is started;
// with one, only the listed entries are. Entries resolve relative to the dir
// (a bare stem gains ".exe" on Windows when needed).
struct PluginManifest {
  std::string name;
  std::string version;
  std::vector<std::string> entries;  // relative executable paths
  std::vector<PluginSkill> skills;
};
// Reads dir/plugin.json; an absent or unparsable manifest returns an empty
// one (the exe-scan fallback applies).
PluginManifest readPluginManifest(std::string const& dir);

// Per-process bookkeeping produced by loadPluginDir (aligned with the tail of
// `out`): which names the process added and which builtins it overrode, so
// the host can unload it again.
struct LoadedPluginInfo {
  std::vector<std::string> added;
  std::vector<std::string> overrides;
};

// Loads one plugin source directory: with a plugin.json manifest, its listed
// entries; otherwise every plugin-capable executable. Successfully loaded
// processes are appended to `out` (their per-process bookkeeping to *info,
// when given). Returns "" on success, a non-empty error when nothing loaded.
std::string loadPluginDir(std::string const& dir, ToolRegistry& reg,
                          std::vector<std::unique_ptr<PluginProcess>>& out,
                          std::vector<LoadedPluginInfo>* info = nullptr);

// Convenience: start every plugin-capable executable in `dir` (Windows:
// *.exe; POSIX: any executable file) and register their tools into `reg`.
// Non-plugin executables are skipped silently. Returns "" on success.
std::string startPluginsFromDir(std::string const& dir, ToolRegistry& reg,
                                std::vector<std::unique_ptr<PluginProcess>>& out);

// Default home for /plugin add's git clones:
// %LOCALAPPDATA%\Ember\plugins | $XDG_DATA_HOME/ember/plugins.
std::string defaultManagedPluginsDir();

}  // namespace agent
