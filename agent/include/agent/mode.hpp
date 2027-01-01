#pragma once
#include <algorithm>
#include <string>
#include <vector>

namespace agent {

// Run-mode presets ported from DeepSeek Harness (dsh):
//   standard: full tool set (default, current behavior)
//   minimal : only shell_exec + edit + ask_user (no web/browser/subagent/...)
//   ptc     : standard + run_code (one invocation batches many tool calls)
//   creator : standard + list_tools/get_config runtime introspection
// Scenario modes (real-work presets: tool allowlist + short mode instruction):
//   coder   : full standard set + software-engineering discipline
//   office  : documents & communication; no code-verification/desktop machinery
//   design  : visual & interaction; adds desktop_* for inspecting real screens
//   plan    : planning & research; read-only local + web, no execution tools
//   auto    : detect scenario per turn (see agent/automode.hpp) + direction prompt
enum class Mode : int { Standard = 0, Minimal, Ptc, Creator, Coder, Office, Design, Plan, Auto };

inline Mode modeFromString(std::string const& s) {
  if (s == "auto" || s == "\xE8\x87\xAA\xE5\x8A\xA8") return Mode::Auto;
  if (s == "minimal") return Mode::Minimal;
  if (s == "ptc") return Mode::Ptc;
  if (s == "creator") return Mode::Creator;
  if (s == "coder" || s == "coding" || s == "\xE7\xBC\x96\xE7\xA0\x81") return Mode::Coder;
  if (s == "office" || s == "\xE5\x8A\x9E\xE5\x85\xAC") return Mode::Office;
  if (s == "design" || s == "\xE8\xAE\xBE\xE8\xAE\xA1") return Mode::Design;
  if (s == "plan" || s == "planning" || s == "\xE8\xA7\x84\xE5\x88\x92") return Mode::Plan;
  return Mode::Standard;
}

inline std::string modeToString(Mode m) {
  switch (m) {
    case Mode::Minimal: return "minimal";
    case Mode::Ptc: return "ptc";
    case Mode::Creator: return "creator";
    case Mode::Coder: return "coder";
    case Mode::Office: return "office";
    case Mode::Design: return "design";
    case Mode::Plan: return "plan";
    case Mode::Auto: return "auto";
    default: return "standard";
  }
}

inline std::vector<std::string> modeNames() {
  return {"auto", "standard", "minimal", "ptc", "creator", "coder", "office", "design", "plan"};
}

// Chinese aliases accepted by /mode, settings and --mode for input convenience.
inline bool isValidModeName(std::string const& s) {
  static const char* kNames[] = {
      "auto", "standard", "minimal", "ptc", "creator",
      "coder", "coding", "office", "design", "plan", "planning"};
  for (auto* n : kNames)
    if (s == n) return true;
  // Non-ASCII aliases (中文) go through modeFromString and are valid when they
  // resolve to a specific mode rather than the standard fallback.
  if (!s.empty() && static_cast<unsigned char>(s[0]) >= 0x80) {
    Mode m = modeFromString(s);
    return m != Mode::Standard;
  }
  return false;
}

// Tools a mode adds beyond the standard set (advertised + runnable).
inline std::vector<std::string> modeExtraTools(Mode m) {
  if (m == Mode::Ptc) return {"run_code"};
  if (m == Mode::Creator) return {"list_tools", "get_config"};
  return {};
}

// Closed tool allowlists for the restrictive modes. Empty = everything goes.
// Coder deliberately keeps the full standard set: it is standard plus a
// discipline reminder, not a smaller toolbox.
inline std::vector<std::string> modeToolAllowlist(Mode m) {
  switch (m) {
    case Mode::Minimal:
      return {"shell_exec", "edit", "ask_user", "finish"};
    case Mode::Office:
      // Documents and communication: read/write files, light shell for format
      // conversions (python/pandoc), web for facts. No patch/verify/desktop/
      // subagent/background machinery.
      return {"file_read",  "file_write", "edit",      "file_list",  "grep",
              "glob",       "shell_exec", "web_fetch", "web_search", "remember",
              "recall",     "todowrite",  "ask_user",  "finish"};
    case Mode::Design:
      // Visual work: files + shell for scripts/exports, web for references,
      // desktop_* to inspect real screens when validating a UI.
      return {"file_read",    "file_write",     "file_list",      "grep",
              "glob",         "shell_exec",     "web_fetch",      "web_search",
              "desktop_windows", "desktop_tree", "desktop_click",  "desktop_type",
              "desktop_key",  "desktop_scroll", "desktop_wait",   "edit",
              "remember",     "recall",         "todowrite",      "ask_user",
              "finish"};
    case Mode::Plan:
      // Planning: research and write; nothing executes.
      return {"file_read",  "file_write", "file_list", "grep",     "glob",
              "web_fetch",  "web_search", "remember",  "recall",   "todowrite",
              "ask_user",   "finish"};
    default:
      return {};
  }
}

// Hard gate: a tool must be allowed by the mode before it may run. Only the
// restrictive modes limit; everything else accepts the full registry.
inline bool modeAllowsTool(Mode m, std::string const& tool) {
  std::vector<std::string> list = modeToolAllowlist(m);
  if (list.empty()) return true;
  return std::find(list.begin(), list.end(), tool) != list.end();
}

// Extra system-prompt instructions injected at turn start for the mode.
inline std::string modeInstructions(Mode m) {
  switch (m) {
    case Mode::Minimal:
      return "MODE: minimal. You have shell_exec, edit, ask_user and finish - no web, no "
             "browser, no subagents, no background or RAG tools. Keep work direct and "
             "small-step; prefer edit for file changes and shell for builds/tests/git. "
             "Ask the user (ask_user) before anything destructive; call finish to end the turn.";
    case Mode::Ptc:
      return "MODE: ptc (programmatic tool calling). Whenever a task needs several tool "
             "calls, write ONE run_code program (a JSON object with a \"steps\" array) that "
             "runs them all in a single invocation instead of issuing many separate tool "
             "calls. Use a string argument \"$var\" (or \"{$var}\" inside a longer string) "
             "to feed an earlier step's stored result (its \"var\") into the next step. "
             "This collapses round-trips and keeps intermediate data out of context.";
    case Mode::Creator:
      return "MODE: creator. You may inspect the runtime before acting: use list_tools to "
             "see the full registered tool surface and get_config to see the current "
             "configuration, then plan how the agent is composed.";
    case Mode::Coder:
      return "MODE: coder (software engineering). Read the relevant code before changing it; "
             "make the smallest change that solves the task and keep existing style and "
             "public interfaces stable. After changing code, build and run the relevant "
             "tests (verify or shell) and report the actual results; never leave the tree "
             "failing or claim tests passed without running them.";
    case Mode::Office:
      return "MODE: office (documents & communication). Deliver finished written artifacts: "
             "save documents, minutes, spreadsheets and letters as files instead of dumping "
             "long drafts into chat; use clear structure (headings, tables, lists) and exact "
             "numbers/dates. If audience, format or template is unclear, ask once with "
             "ask_user before writing. Use shell only for file conversions (python/pandoc), "
             "not for code changes.";
    case Mode::Design:
      return "MODE: design (visual & interaction). First pin down audience, brand and "
             "constraints (ask_user when unclear). Produce concrete artifacts, saved as "
             "files: SVG/HTML mockups, palettes with hex values, type scale, spacing tokens. "
             "Judge your own output for alignment, contrast, hierarchy and consistency, then "
             "iterate. desktop_* tools can inspect real screens when validating a UI.";
    case Mode::Plan:
      return "MODE: plan (planning & research). Do not modify code or systems. Clarify goal, "
             "scope, constraints and deadline (ask_user when unclear), research what is "
             "needed, then write the plan to a file: milestones, task breakdown with owners "
             "and estimates, dependencies, risks with mitigations, and what is explicitly "
             "out of scope. Track execution items with todowrite.";
    default:
      return "";
  }
}

}  // namespace agent
