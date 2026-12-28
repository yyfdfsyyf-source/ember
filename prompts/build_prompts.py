#!/usr/bin/env python3
"""从 prompts/ember_*.md 生成 Ember 内置系统提示词源码。

结构按 FrontierHarness v1.1 前列 harness 的共识组织：
  静态前缀 (static) + 条件片段 (coding) + 模式片段 (interactive | unattended)
  极简档 (minimal) 独立成文，不共享静态规则。
工具 schema 不进正文；循环恢复由引擎负责，提示词不重复。

用法: python3 prompts/build_prompts.py
可用 EMBER_AGENT_SRC 指定目标 agent 目录；默认探测仓库内 agent/。
"""
import os

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
_CANDIDATES = [
    os.environ.get("EMBER_AGENT_SRC", ""),
    os.path.join(ROOT, "agent"),
    "/workspace/ember-src-upgrade/agent",
]
SRC = next((p for p in _CANDIDATES if p and os.path.isdir(p)), _CANDIDATES[1])
FRAGMENTS = ["static", "coding", "interactive", "unattended", "minimal"]


def read(name):
    p = os.path.join(HERE, f"ember_{name}.md")
    with open(p, encoding="utf-8") as f:
        return f.read().rstrip() + "\n"


def cpp_raw(text):
    assert ")EMBER" not in text, "raw string delimiter clash"
    return 'R"EMBER(' + text + ')EMBER"'


def main():
    texts = {k: read(k) for k in FRAGMENTS}
    hpp = '''#pragma once

#include <string>

namespace agent {

// Built-in system prompt profiles:
//   interactive (default) : human-in-the-loop collaboration
//   unattended            : explicit autonomous mode with verification checklist
//   minimal               : single short block for strong models and clear tasks
// An empty/unknown profile falls back to interactive.
// A non-empty caller-supplied systemPrompt replaces the composed built-in.
std::string composeEmberSystemPrompt(std::string const& profile);
bool isPromptProfile(std::string const& profile);
std::string const& defaultEmberSystemPrompt();

}  // namespace agent
'''
    with open(os.path.join(SRC, "include/agent/prompts.hpp"), "w", encoding="utf-8") as f:
        f.write(hpp)

    names = {k: "kEmber" + k.capitalize() for k in FRAGMENTS}
    parts = ['#include "agent/prompts.hpp"\n\nnamespace agent {\nnamespace {\n']
    for k in FRAGMENTS:
        parts.append(f"std::string const {names[k]} =\n    {cpp_raw(texts[k])};\n\n")
    parts.append(
        "std::string const kEmberInteractiveFull =\n"
        "    kEmberStatic + \"\\n\\n\" + kEmberCoding + \"\\n\\n\" + kEmberInteractive;\n"
        "std::string const kEmberUnattendedFull =\n"
        "    kEmberStatic + \"\\n\\n\" + kEmberCoding + \"\\n\\n\" + kEmberUnattended;\n\n"
        "}  // namespace\n\n"
        "bool isPromptProfile(std::string const& profile) {\n"
        '  return profile == "interactive" || profile == "unattended" || profile == "minimal";\n'
        "}\n\n"
        "std::string const& defaultEmberSystemPrompt() {\n"
        "  return kEmberInteractiveFull;\n"
        "}\n\n"
        "std::string composeEmberSystemPrompt(std::string const& profile) {\n"
        '  if (profile == "minimal") return kEmberMinimal;\n'
        '  if (profile == "unattended") return kEmberUnattendedFull;\n'
        "  return kEmberInteractiveFull;\n"
        "}\n\n"
        "}  // namespace agent\n"
    )
    with open(os.path.join(SRC, "src/prompts.cpp"), "w", encoding="utf-8") as f:
        f.write("".join(parts))
    print("generated agent/include/agent/prompts.hpp + agent/src/prompts.cpp")
    for k in FRAGMENTS:
        print(f"  {k:12s} {len(texts[k]):5d} B")
    print(f"  interactive  {len(texts['static'])+len(texts['coding'])+len(texts['interactive'])+4:5d} B")
    print(f"  unattended   {len(texts['static'])+len(texts['coding'])+len(texts['unattended'])+4:5d} B")


if __name__ == "__main__":
    main()
