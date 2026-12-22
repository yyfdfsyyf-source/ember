#pragma once

namespace agent {

// Retry schedule shared by the chat loop, listModels and the tool executor.
// Header-only and clock-free so tests can assert exact delays. Attempts are
// 1-based: delay grows linearly from baseDelayMs and is capped at maxDelayMs.
struct RetryPolicy {
  int maxAttempts = 5;   // total attempts after the first failure
  int baseDelayMs = 600; // delay before retry #1; #n waits base*n
  int maxDelayMs = 8000; // cap for long schedules

  bool shouldRetry(int attempt) const { return attempt < maxAttempts; }

  int delayMs(int attempt) const {
    if (attempt < 1) attempt = 1;
    long long d = (long long)baseDelayMs * attempt;
    if (d > maxDelayMs) d = maxDelayMs;
    return (int)d;
  }
};

}  // namespace agent
