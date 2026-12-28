// Built-in prompt profile composition tests.
#include "agent/prompts.hpp"
#include <cstdio>
#include <string>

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
  using namespace agent;
  std::string const inter = composeEmberSystemPrompt("interactive");
  std::string const unatt = composeEmberSystemPrompt("unattended");
  std::string const mini = composeEmberSystemPrompt("minimal");

  CHECK(isPromptProfile("interactive"));
  CHECK(isPromptProfile("unattended"));
  CHECK(isPromptProfile("minimal"));
  CHECK(!isPromptProfile("expert"));
  CHECK(!isPromptProfile(""));

  CHECK(inter == defaultEmberSystemPrompt());
  CHECK(inter.find("You are Ember") != std::string::npos);
  CHECK(inter.find("# Working together") != std::string::npos);
  CHECK(inter.find("# Unattended work") == std::string::npos);
  CHECK(unatt.find("# Unattended work") != std::string::npos);
  CHECK(unatt.find("# Working together") == std::string::npos);
  CHECK(unatt.find("command that can fail") != std::string::npos);
  CHECK(unatt.find("do not repeat checks that already passed") != std::string::npos);
  CHECK(mini.size() < 500);
  CHECK(mini.find("# Harness") == std::string::npos);
  CHECK(inter.find("<system-reminder>") != std::string::npos);
  CHECK(inter.find("git reset --hard") != std::string::npos);
  // Harness rules must not contradict themselves or promise engine features
  // that are not implemented (0.11.x executes tool batches sequentially).
  CHECK(inter.find("treat hook output as user feedback") == std::string::npos);
  CHECK(inter.find("in parallel") == std::string::npos);
  CHECK(unatt.find("your next response must make a tool call") != std::string::npos);
  CHECK(inter.find("finish tool") != std::string::npos);
  CHECK(unatt.find("Call finish") != std::string::npos);
  CHECK(mini.find("calling finish") != std::string::npos);

  // No evaluation/budget/process-nagging vocabulary, and no tool schemas.
  for (auto const& p : {inter, unatt, mini}) {
    for (char const* bad : {"budget", "deadline", "grader", "score", "CONVERGE",
                            "STUCK", "VERIFICATION REQUIRED", "prompt_level",
                            "minimal/balanced/expert", "standard way",
                            "threshold directions", "\"type\":\"function\""}) {
      CHECK(p.find(bad) == std::string::npos);
    }
  }
  CHECK(inter.size() < 5000);
  CHECK(unatt.size() < 6000);

  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
