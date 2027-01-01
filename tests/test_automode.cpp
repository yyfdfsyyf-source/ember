#include "agent/automode.hpp"
#include <cstdio>
#include <string>

using namespace agent;

static int checks = 0;
static int failures = 0;
#define CHECK(cond)                                                       \
  do {                                                                    \
    checks++;                                                             \
    if (!(cond)) {                                                        \
      failures++;                                                         \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
    }                                                                     \
  } while (0)

static void test_names_and_aliases() {
  CHECK(modeFromString("auto") == Mode::Auto);
  CHECK(modeFromString("\xE8\x87\xAA\xE5\x8A\xA8") == Mode::Auto);  // 自动
  CHECK(modeToString(Mode::Auto) == "auto");
  CHECK(isValidModeName("auto"));
  CHECK(isValidModeName("\xE8\x87\xAA\xE5\x8A\xA8"));
  bool hasAuto = false;
  for (auto const& n : modeNames()) if (n == "auto") hasAuto = true;
  CHECK(hasAuto);
  CHECK(modeToolAllowlist(Mode::Auto).empty());  // resolved per turn, not static

  CHECK(directionFromString("explore") == Direction::Explore);
  CHECK(directionFromString("\xE6\x8E\xA2\xE7\xB4\xA2") == Direction::Explore);  // 探索
  CHECK(directionFromString("\xE5\xAE\xA1\xE6\x9F\xA5") == Direction::Review);  // 审查
  CHECK(directionFromString("bogus") == Direction::Auto);
  CHECK(directionToString(Direction::Deliver) == "deliver");
  CHECK(isValidDirectionName("auto"));
  CHECK(isValidDirectionName("build"));
  CHECK(!isValidDirectionName("bogus"));
  CHECK(directionNames().size() == 6);
}

static void test_scenario_detection() {
  CHECK(detectAuto("修复 src/app.cpp 里的编译报错并跑测试").scenario == Mode::Coder);
  CHECK(detectAuto("Fix the bug in main.cpp and run the unit tests").scenario == Mode::Coder);
  CHECK(detectAuto("帮我写一份季度总结报告，整理成 word 文档").scenario == Mode::Office);
  CHECK(detectAuto("Draft a meeting minutes email for the team").scenario == Mode::Office);
  CHECK(detectAuto("给这个页面重新做一版配色和布局，输出 SVG 原型").scenario == Mode::Design);
  CHECK(detectAuto("Design a new landing page layout with a color palette").scenario == Mode::Design);
  CHECK(detectAuto("给项目排一个里程碑计划，拆解任务并列出风险").scenario == Mode::Plan);
  CHECK(detectAuto("hi").scenario == Mode::Standard);
  CHECK(!detectAuto("hi").strongText);

  // "架构设计" is planning, not visual design.
  CHECK(detectAuto("给出服务的架构设计和实施步骤").scenario == Mode::Plan);
}

static void test_direction_detection() {
  CHECK(detectAuto("为什么这个测试会失败？帮我定位原因").direction == Direction::Explore);
  CHECK(detectAuto("先给我一个方案，不要改代码").direction == Direction::Plan);
  CHECK(detectAuto("审查这段代码有没有 bug").direction == Direction::Review);
  CHECK(detectAuto("把这份报告导出成 PDF 文件交付").direction == Direction::Deliver);
  CHECK(detectAuto("实现这个功能并修复现有报错").direction == Direction::Build);
  CHECK(detectAuto("hello").direction == Direction::Build);  // default: get work done
  // Hold constraint overrides build verbs.
  CHECK(detectAuto("先别做，只分析一下这个模块").direction == Direction::Explore);
  CHECK(detectAuto("不要改代码，先给方案").direction == Direction::Plan);
}

static void test_gating_and_prompts() {
  AutoChoice coder = detectAuto("修复 main.cpp 的编译报错");
  CHECK(coder.strongText);
  CHECK(autoEffectiveTools(coder) == Mode::Standard);  // coder keeps full set
  CHECK(!modeInstructions(coder.scenario).empty());

  AutoChoice plan = detectAuto("帮我排一个项目里程碑计划");
  CHECK(plan.strongText);
  CHECK(autoEffectiveTools(plan) == Mode::Plan);
  CHECK(modeAllowsTool(autoEffectiveTools(plan), "file_read"));
  CHECK(!modeAllowsTool(autoEffectiveTools(plan), "shell_exec"));
  CHECK(!modeAllowsTool(autoEffectiveTools(plan), "edit"));

  // A vague message in a code workspace gets the coder prompt but does NOT
  // lose tools: a weak guess must never lock the user out.
  AutoChoice vague = detectAuto("接着弄一下");
  CHECK(!vague.strongText);
  CHECK(autoEffectiveTools(vague) == Mode::Standard);
  CHECK(modeAllowsTool(autoEffectiveTools(vague), "shell_exec"));

  for (auto d : {Direction::Explore, Direction::Plan, Direction::Build,
                 Direction::Review, Direction::Deliver}) {
    std::string p = directionInstructions(d);
    CHECK(!p.empty());
    CHECK(p.size() < 320);  // direction prompts stay short
    CHECK(p.find("finish") != std::string::npos);
  }
  CHECK(!autoBanner(plan).empty());
  CHECK(autoBanner(coder).find("coder") != std::string::npos);
}

int main() {
  test_names_and_aliases();
  test_scenario_detection();
  test_direction_detection();
  test_gating_and_prompts();
  if (failures == 0) {
    std::printf("test_automode: all %d checks passed\n", checks);
    return 0;
  }
  std::printf("test_automode: %d/%d FAILED\n", failures, checks);
  return 1;
}
