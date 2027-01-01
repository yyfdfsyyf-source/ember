#pragma once
#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace agent {

// Last completed API call's reported usage (provider-reported, authoritative
// for token counts). Updated by recordChat() under its own mutex.
struct LastChatStats {
  int64_t llmMs = 0;
  int64_t firstTokenMs = 0;
  int64_t promptTokens = 0;
  int64_t completionTokens = 0;
  int64_t cachedTokens = 0;
};
LastChatStats snapshotLastChat();
void noteLastChat(LastChatStats const& s);

// Per-turn live metrics shown in the TUI HUD.
// Rate semantics follow opencode-token-metrics:
//  - live tok/s uses a 1-second sliding window over streamed deltas and resets
//    during tool pauses (no deltas -> live fades to zero)
//  - average tok/s counts generation time only, calibrated with the provider's
//    reported completion tokens on each Done event
//  - peak >= average; the whole panel freezes when the turn ends until the
//    next turn begins
class TurnMetrics {
 public:
  struct Bucket {
    int64_t sec = 0;  // seconds since turn start
    int tokens = 0;   // estimated tokens generated in that second
  };

  void beginTurn();
  void onDelta(std::string const& text);
  void onDone(LastChatStats const& s);
  void onToolCall(std::string const& name, std::string const& args, int subagent = 0);
  void freeze();

  bool active() const { return active_; }
  int64_t elapsedMs() const;
  double liveTps() const;    // last 1s window
  double avgTps() const;     // generation-time average
  double peakTps() const;    // busiest 1s bucket
  int64_t promptTokens() const { return promptTokens_; }
  int64_t completionTokens() const { return completionTokens_; }
  int64_t toolCalls() const { return toolCalls_; }
  int64_t firstTokenMs() const { return firstTokenMs_; }
  int64_t generationMs() const { return generationMs_; }
  int64_t cachedTokens() const { return cachedTokens_; }
  std::string nextPlan() const;
  std::vector<int> sparkline(int count = 10) const;
  std::string hudLine(int maxWidth = 100) const;
  std::string detailText() const;

 private:
  using Clock = std::chrono::steady_clock;
  static int estimateTokens(std::string const& text);
  static std::string describeTool(std::string const& name, std::string const& args,
                                   int subagent);
  void rollBuckets(int64_t nowSec);

  Clock::time_point start_{};
  bool active_ = false;
  bool frozen_ = false;
  // (ms since turn start, estimated tokens) for the 1s live window.
  std::deque<std::pair<int64_t, int>> samples_;
  std::vector<Bucket> buckets_;
  int64_t streamedTokens_ = 0;   // heuristic streaming estimate
  int64_t promptTokens_ = 0;     // provider-reported
  int64_t completionTokens_ = 0; // provider-reported
  int64_t generationMs_ = 0;     // sum of request llmMs (tool pauses excluded)
  int64_t firstTokenMs_ = -1;
  int64_t cachedTokens_ = 0;
  int64_t toolCalls_ = 0;
  int64_t lastToolMs_ = 0;
  std::string plan_ = "等待首个动作";
  std::vector<std::string> recentTools_;
};

}  // namespace agent
