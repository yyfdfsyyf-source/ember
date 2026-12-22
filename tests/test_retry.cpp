// RetryPolicy tests: the schedule is pure arithmetic, so pin it down exactly.
#include "agent/retry.hpp"
// retry policy tests
#include <cstdio>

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
  agent::RetryPolicy def;
  CHECK(def.maxAttempts == 5);
  CHECK(def.baseDelayMs == 600);
  CHECK(def.delayMs(1) == 600);
  CHECK(def.delayMs(3) == 1800);
  CHECK(def.delayMs(5) == 3000);
  CHECK(def.delayMs(100) == 8000);  // capped
  CHECK(def.delayMs(0) == 600);     // clamped to the first step
  CHECK(def.shouldRetry(0));
  CHECK(def.shouldRetry(4));
  CHECK(!def.shouldRetry(5));

  agent::RetryPolicy tool{2, 700, 2000};
  CHECK(tool.delayMs(1) == 700);
  CHECK(tool.delayMs(2) == 1400);
  CHECK(!tool.shouldRetry(2));

  std::printf("test_retry: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
