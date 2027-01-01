#pragma once
// Automatic scenario + direction selection for Ember.
//
// Two orthogonal layers, both manually overridable:
//   scenario ("mode"): what kind of work this is and which tools it may use.
//     Selected by /mode auto from the user's message + weak workspace signals,
//     then fed into the existing modeInstructions() and modeToolAllowlist().
//   direction: how to push the turn forward and what to deliver.
//     A short 1-2 sentence instruction appended after the scenario prompt.
//
// Detection is local, deterministic and costs zero extra model calls. Tool
// gating only tightens on an *explicit* textual match for a restrictive
// scenario; an ambiguous message always keeps the full tool set so a
// misclassification can never block real work.
#include "agent/mode.hpp"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <string>
#include <vector>

namespace agent {

enum class Direction : int { Auto = 0, Explore, Plan, Build, Review, Deliver };

inline Direction directionFromString(std::string const& s) {
  if (s == "explore" || s == "investigate" || s == "探索" || s == "调研") return Direction::Explore;
  if (s == "plan" || s == "planning" || s == "规划" || s == "计划") return Direction::Plan;
  if (s == "build" || s == "implement" || s == "构建" || s == "实现") return Direction::Build;
  if (s == "review" || s == "audit" || s == "审查" || s == "检查") return Direction::Review;
  if (s == "deliver" || s == "export" || s == "交付" || s == "产出") return Direction::Deliver;
  return Direction::Auto;
}

inline std::string directionToString(Direction d) {
  switch (d) {
    case Direction::Explore: return "explore";
    case Direction::Plan: return "plan";
    case Direction::Build: return "build";
    case Direction::Review: return "review";
    case Direction::Deliver: return "deliver";
    default: return "auto";
  }
}

inline std::vector<std::string> directionNames() {
  return {"auto", "explore", "plan", "build", "review", "deliver"};
}

inline bool isValidDirectionName(std::string const& s) {
  return directionFromString(s) != Direction::Auto || s == "auto";
}

inline std::string directionInstructions(Direction d) {
  switch (d) {
    case Direction::Explore:
      return "DIRECTION: explore. Gather evidence first (read/inspect/search), "
             "present findings with concrete file/line or command evidence, and do not "
             "change files unless the user explicitly asks. Call finish with the conclusion.";
    case Direction::Plan:
      return "DIRECTION: plan first. Lay out scope, concrete steps, dependencies and "
             "risks before editing files or running mutating commands. If the user has not "
             "yet approved execution, stop after the plan and call finish with it.";
    case Direction::Review:
      return "DIRECTION: review. Inspect the actual code/document/output, list concrete "
             "problems ordered by severity with exact locations and evidence, and do not "
             "apply fixes unless asked. Call finish with the findings.";
    case Direction::Deliver:
      return "DIRECTION: deliver a finished artifact. Put the complete result in a file "
             "where the user expects it, verify it opens/parses/runs as appropriate, and "
             "call finish with a short delivery note plus its path.";
    case Direction::Build:
    default:
      return "DIRECTION: build. Make the smallest change that satisfies the request, "
             "verify it with a real check (build/test/run) when applicable, and call finish "
             "with what changed and the actual evidence.";
  }
}

struct AutoChoice {
  Mode scenario = Mode::Standard;  // scenario prompt + (sometimes) tool allowlist
  Direction direction = Direction::Build;
  bool strongText = false;         // explicit textual match => safe to gate tools
  std::string reason;              // short explanation for status/help
};

namespace automode_detail {

inline std::string lowerAscii(std::string s) {
  for (char& c : s)
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
  return s;
}

inline int scoreWords(std::string const& low, std::vector<std::pair<char const*, int>> const& words) {
  int score = 0;
  for (auto const& w : words)
    if (low.find(w.first) != std::string::npos) score += w.second;
  return score;
}

// One top-level directory scan; bounded and cheap. Only affects the scenario
// prompt, never the tool gate.
inline Mode guessFromWorkspace(std::string const& cwd) {
  if (cwd.empty()) return Mode::Standard;
  int code = 0, doc = 0, visual = 0;
  int seen = 0;
  std::vector<std::string> dirs{cwd};
  while (!dirs.empty() && seen < 120) {
    std::string dir = dirs.back();
    dirs.pop_back();
    std::error_code ec;
    for (auto it = std::filesystem::directory_iterator(dir, ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
      if (++seen >= 120) break;
      std::filesystem::directory_entry const& entry = *it;
      std::string name = entry.path().filename().string();
      if (name.empty() || name[0] == '.') continue;
      if (entry.is_directory(ec)) {
        if (name != "node_modules" && name != "vendor" && name != "build" &&
            name != ".git" && name != "__pycache__")
          dirs.push_back(entry.path().string());
        continue;
      }
      std::string ext = entry.path().extension().string();
      std::transform(ext.begin(), ext.end(), ext.begin(),
                     [](unsigned char c) { return (char)std::tolower(c); });
      if (ext == ".cpp" || ext == ".cc" || ext == ".c" || ext == ".h" || ext == ".hpp" ||
          ext == ".py" || ext == ".js" || ext == ".ts" || ext == ".tsx" || ext == ".go" ||
          ext == ".rs" || ext == ".java" || ext == ".rb" || ext == ".sh" || ext == ".sql" ||
          ext == ".cmake" || ext == ".json" || ext == ".toml" || ext == ".yaml" || ext == ".yml") {
        code++;
      } else if (ext == ".md" || ext == ".docx" || ext == ".xlsx" || ext == ".pptx" ||
                 ext == ".pdf" || ext == ".txt" || ext == ".csv") {
        doc++;
      } else if (ext == ".html" || ext == ".css" || ext == ".svg" || ext == ".fig" ||
                 ext == ".sketch" || ext == ".xd") {
        visual++;
      }
    }
  }
  if (code >= 3 && code >= doc && code >= visual) return Mode::Coder;
  if (visual >= 2 && visual > code) return Mode::Design;
  if (doc >= 3 && doc > code) return Mode::Office;
  return Mode::Standard;
}

}  // namespace automode_detail

// Pick a scenario + direction for one user message.
inline AutoChoice detectAuto(std::string const& text, std::string const& cwd = {}) {
  using namespace automode_detail;
  std::string low = lowerAscii(text);
  AutoChoice out;

  // ---- scenario -----------------------------------------------------------
  int sCoder = scoreWords(low, {
      {"代码", 3}, {"函数", 3}, {"编译", 3}, {"重构", 3}, {"报错", 3},
      {"bug", 3}, {"debug", 3}, {"git", 3}, {"commit", 3}, {"测试", 2},
      {"实现", 2}, {"修复", 3}, {"修改", 2}, {"数据库", 3}, {"sql", 3},
      {"接口", 2}, {"脚本", 2}, {"依赖", 2}, {"安装", 2}, {"构建", 2},
      {"python", 3}, {"c++", 3}, {"javascript", 3}, {"typescript", 3},
      {"docker", 3}, {"shell", 2}, {"运行", 2}, {"执行", 2}, {"终端", 2},
      {"命令", 2}, {"源码", 3},
      {"file", 1}, {"test", 2}, {"code", 2}, {"build", 2}, {"api", 2},
      {"error", 2}, {"fix", 2}, {"compile", 3}, {"refactor", 3}});
  int sDesign = scoreWords(low, {
      {"界面", 3}, {"页面", 3}, {"视觉", 3}, {"配色", 3}, {"图标", 3},
      {"布局", 3}, {"原型", 3}, {"海报", 3}, {"样式", 2}, {"排版", 3},
      {"交互", 2}, {"动画", 2}, {"设计稿", 3}, {"设计", 2}, {"主题色", 3},
      {"ui", 3}, {"css", 3}, {"svg", 3}, {"mockup", 3}, {"figma", 3},
      {"palette", 3}, {"layout", 3}, {"landing page", 3}});
  int sOffice = scoreWords(low, {
      {"会议纪要", 4}, {"周报", 4}, {"月报", 4}, {"邮件", 4}, {"合同", 4},
      {"公文", 4}, {"通知", 3}, {"汇报材料", 4}, {"报告", 3}, {"文档", 3},
      {"表格", 3}, {"总结", 2}, {"起草", 3}, {"撰写", 3}, {"润色", 3},
      {"翻译", 3}, {"整理成", 3}, {"word", 3}, {"excel", 3}, {"ppt", 3},
      {"csv", 2}, {"minutes", 3}, {"memo", 3}, {"spreadsheet", 3}});
  int sPlan = scoreWords(low, {
      {"里程碑", 4}, {"路线图", 4}, {"排期", 4}, {"拆解", 3}, {"怎么拆",
      3}, {"先给方案", 4}, {"实施方案", 4}, {"规划", 3}, {"计划", 3},
      {"方案", 2}, {"步骤", 2}, {"架构设计", 3}, {"调研", 2}, {"roadmap", 4},
      {"milestone", 4}, {"plan", 2}, {"scope", 2}});

  // "design" in "架构设计"/"设计方案" is planning, not visual design.
  if (sPlan >= 3 && low.find("架构设计") != std::string::npos) sDesign = std::max(0, sDesign - 3);
  // "设计" alone in a visual request is handled by the stronger visual words.
  if (sDesign == 2 && (low.find("设计") == std::string::npos)) sDesign = 0;

  int best = std::max({sCoder, sDesign, sOffice, sPlan});
  if (best >= 3) {
    out.strongText = true;
    if (best == sCoder) { out.scenario = Mode::Coder; out.reason = "代码任务"; }
    else if (best == sDesign) { out.scenario = Mode::Design; out.reason = "视觉设计"; }
    else if (best == sOffice) { out.scenario = Mode::Office; out.reason = "文档办公"; }
    else { out.scenario = Mode::Plan; out.reason = "规划调研"; }
  } else {
    out.scenario = guessFromWorkspace(cwd);
    out.reason = out.scenario == Mode::Standard ? "通用任务" : "工作区线索";
  }

  // ---- direction ----------------------------------------------------------
  // Explicit "don't act yet" constraints win over build verbs.
  bool hold = low.find("先别做") != std::string::npos ||
              low.find("不要改") != std::string::npos ||
              low.find("先给方案") != std::string::npos ||
              low.find("不要动") != std::string::npos ||
              low.find("只分析") != std::string::npos ||
              low.find("只看看") != std::string::npos ||
              low.find("do not edit") != std::string::npos ||
              low.find("don't edit") != std::string::npos ||
              low.find("before implementing") != std::string::npos;

  int dExplore = scoreWords(low, {
      {"为什么", 3}, {"在哪", 3}, {"定位", 3}, {"查找", 3}, {"原因", 3},
      {"解释", 3}, {"分析一下", 3}, {"调研", 3}, {"看看", 2}, {"排查", 2},
      {"why", 3}, {"where", 3}, {"find", 2}, {"explain", 3}, {"investigate", 3}});
  int dPlan = scoreWords(low, {
      {"方案", 3}, {"计划", 3}, {"规划", 3}, {"步骤", 3}, {"拆解", 3},
      {"排期", 3}, {"怎么组织", 3}, {"先给", 3}, {"路线图", 3},
      {"plan", 3}, {"roadmap", 3}, {"outline", 3}});
  int dReview = scoreWords(low, {
      {"审查", 4}, {"review", 4}, {"有没有问题", 4}, {"找问题", 4},
      {"检查", 3}, {"诊断", 4}, {"评估", 3}, {"复查", 4}, {"audit", 4},
      {"有没有bug", 4}, {"核对", 3}});
  int dDeliver = scoreWords(low, {
      {"交付", 4}, {"导出", 4}, {"生成文件", 4}, {"保存为", 4}, {"整理成文件", 4},
      {"做成", 3}, {"输出成", 3}, {"打包", 3}, {"成品", 4},
      {"deliver", 4}, {"export", 4}, {"save as", 3}});
  int dBuild = scoreWords(low, {
      {"实现", 3}, {"修复", 3}, {"改成", 3}, {"加上", 3}, {"新增", 3},
      {"优化", 2}, {"升级", 2}, {"写代码", 3}, {"写一个", 3}, {"帮我做", 2},
      {"implement", 3}, {"fix", 3}, {"add", 2}, {"create", 2}, {"refactor", 3}});

  if (hold) {
    out.direction = (dPlan > 0 || low.find("方案") != std::string::npos ||
                     low.find("计划") != std::string::npos)
                        ? Direction::Plan : Direction::Explore;
  } else {
    int bestD = std::max({dExplore, dPlan, dReview, dDeliver, dBuild});
    if (bestD < 3) {
      out.direction = Direction::Build;
    } else if (bestD == dReview) {
      out.direction = Direction::Review;
    } else if (bestD == dDeliver) {
      out.direction = Direction::Deliver;
    } else if (bestD == dExplore) {
      out.direction = Direction::Explore;
    } else if (bestD == dPlan) {
      out.direction = Direction::Plan;
    } else {
      out.direction = Direction::Build;
    }
  }
  // A plan-only scenario without explicit build verbs should not be told to edit.
  if (out.scenario == Mode::Plan && out.strongText && out.direction == Direction::Build &&
      dBuild == 0) {
    out.direction = Direction::Plan;
  }
  // Reviewing/analysing doesn't mean editing; keep the direction consistent.
  if (out.direction == Direction::Review && out.scenario == Mode::Coder && hold) {
    out.scenario = Mode::Standard;  // don't gate tools unnecessarily on a review
  }
  return out;
}

// Effective scenario used for tool gating: only an explicit textual match may
// tighten tools. Auto + workspace guess always keeps the full tool surface.
inline Mode autoEffectiveTools(AutoChoice const& c) {
  return (c.strongText &&
          (c.scenario == Mode::Office || c.scenario == Mode::Design || c.scenario == Mode::Plan))
             ? c.scenario : Mode::Standard;
}

inline std::string autoBanner(AutoChoice const& c) {
  return std::string(modeToString(c.scenario)) + " + " + directionToString(c.direction);
}

}  // namespace agent
