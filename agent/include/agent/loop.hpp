#pragma once

// Explicit state and outcome vocabulary for the agent turn loop.
// All recovery decisions live in TurnState/ContinueReason so the loop is
// inspectable (tests, traces, TUI) instead of a pile of loose local counters.

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace agent {

// Machine-readable outcome of a turn. Return codes stay backwards compatible:
//   0      Completed   (finish tool called, or final answer accepted)
//   -1/-3/-5.. ApiError / Cancelled / HTTP status
//   -2     LoopStopped (tool-loop / repeated-call guard tripped)
//   -4     Incomplete  (no final answer, work still pending)
enum class TurnOutcome { Completed, Incomplete, Cancelled, ApiError, LoopStopped };

inline char const* outcomeName(TurnOutcome o) {
  switch (o) {
    case TurnOutcome::Completed: return "completed";
    case TurnOutcome::Incomplete: return "incomplete";
    case TurnOutcome::Cancelled: return "cancelled";
    case TurnOutcome::ApiError: return "api_error";
    case TurnOutcome::LoopStopped: return "loop_stopped";
  }
  return "api_error";
}

inline TurnOutcome outcomeFromRc(int rc) {
  if (rc == 0) return TurnOutcome::Completed;
  if (rc == -3) return TurnOutcome::Cancelled;
  if (rc == -4) return TurnOutcome::Incomplete;
  if (rc == -2) return TurnOutcome::LoopStopped;
  return TurnOutcome::ApiError;
}

// Why the loop issued another model request. Recorded as `transition` on the
// next iteration so recovery paths can detect consecutive retries of the same
// kind (e.g. an output-length escalation must not escalate forever).
enum class ContinueReason {
  None,
  ToolRound,
  Length,
  Empty,
  TextOnly,
  Compaction,
  ToolPrune,
  ProgressNudge,
  OutputEscalation,
  TransientRetry,
};

inline char const* continueReasonName(ContinueReason r) {
  switch (r) {
    case ContinueReason::None: return "none";
    case ContinueReason::ToolRound: return "tool_round";
    case ContinueReason::Length: return "length";
    case ContinueReason::Empty: return "empty";
    case ContinueReason::TextOnly: return "text_only";
    case ContinueReason::Compaction: return "compaction";
    case ContinueReason::ToolPrune: return "tool_prune";
    case ContinueReason::ProgressNudge: return "progress_nudge";
    case ContinueReason::OutputEscalation: return "output_escalation";
    case ContinueReason::TransientRetry: return "transient_retry";
  }
  return "none";
}

inline uint64_t fnv1a(std::string const& s) {
  uint64_t h = 1469598103934665603ULL;
  for (unsigned char c : s) {
    h ^= c;
    h *= 1099511628211ULL;
  }
  return h;
}

// Normalize whitespace only before fingerprinting a tool result. Digits are
// deliberately preserved: folding them made distinct real outputs (e.g.
// `seq 1 500` vs `seq 501 1000`) look identical and aborted legitimate work.
// A conservative ledger may miss some subtle stalls, but must never kill real
// progress; exact-call repetition is still caught by the cross-round guard.
inline std::string normalizeForProgress(std::string const& s) {
  std::string out;
  out.reserve(std::min<size_t>(s.size(), 4096));
  for (size_t i = 0; i < s.size() && out.size() < 4096; i++) {
    unsigned char c = (unsigned char)s[i];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
    out.push_back((char)c);
  }
  return out;
}

// Tracks whether a tool round actually produced new information. This catches
// "doom loops" wider than identical-call repetition: even if the model varies
// arguments or rotates through tools, results that normalize to facts we have
// already seen do not move the task forward.
struct ProgressLedger {
  std::unordered_set<uint64_t> seen;
  std::string lastAssistantText;

  bool observeRound(std::vector<std::string> const& results) {
    bool fresh = false;
    for (auto const& r : results) {
      uint64_t h = fnv1a(normalizeForProgress(r));
      if (seen.insert(h).second) fresh = true;
    }
    return fresh;
  }
  void observeAssistant(std::string const& text) {
    if (!text.empty()) lastAssistantText = text;
  }
  void reset() { seen.clear(); lastAssistantText.clear(); }
};

struct TurnState {
  int loop = 0;
  int lengthStreak = 0;
  int emptyStreak = 0;
  int textOnlyStreak = 0;
  int consecutiveCompacts = 0;
  int toolRoundsSinceCompact = 0;
  int allRepeatedRounds = 0;
  int noProgressRounds = 0;
  int prunesThisTurn = 0;
  int compactionsThisTurn = 0;
  int nudgesThisTurn = 0;
  int outputEscalations = 0;
  int transientRetries = 0;
  ContinueReason transition = ContinueReason::None;  // reason for the previous iteration
  ContinueReason lastReason = ContinueReason::None;  // reason for this iteration
  std::string lastFinishReason;
  ProgressLedger progress;

  void advance(ContinueReason why) {
    transition = lastReason;
    lastReason = why;
    loop++;
    switch (why) {
      case ContinueReason::Length:
        lengthStreak++;
        emptyStreak = 0;
        break;
      case ContinueReason::Empty:
        emptyStreak++;
        lengthStreak = 0;
        break;
      case ContinueReason::TextOnly:
        textOnlyStreak++;
        emptyStreak = 0;
        break;
      case ContinueReason::TransientRetry:
        transientRetries++;
        break;
      case ContinueReason::OutputEscalation:
        outputEscalations++;
        break;
      case ContinueReason::Compaction:
        consecutiveCompacts++;
        compactionsThisTurn++;
        toolRoundsSinceCompact = 0;
        break;
      case ContinueReason::ToolPrune:
        prunesThisTurn++;
        break;
      default:
        break;
    }
  }

  void noteToolRoundDone() {
    toolRoundsSinceCompact++;
    lengthStreak = 0;
    emptyStreak = 0;
    textOnlyStreak = 0;
  }
};

// A 429 is not always transient: quota / billing / credit exhaustion will
// never succeed on retry, and retrying only hides the real cause from the user.
// Rate limits (no quota signal, or explicit retry-after) are retryable.
inline bool isDeterministicQuotaError(std::string const& body) {
  std::string low;
  low.reserve(body.size());
  for (unsigned char c : body) low.push_back((char)std::tolower(c));
  for (char const* kw : {"insufficient_quota", "quota_exceeded", "quota exceeded",
                         "billing", "credit_balance", "credits exhausted",
                         "spend_limit", "spend limit", "payment_required",
                         "billing_hard_limit", "usage_limit", "exhausted your"}) {
    if (low.find(kw) != std::string::npos) return true;
  }
  return false;
}

}  // namespace agent
