// Unit tests for the explicit turn-loop state machine, progress ledger,
// tiered context pruning, and error classification (0.15.0).
#include "agent/context.hpp"
#include "agent/loop.hpp"
#include <cstdio>
#include <string>
#include <vector>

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

static void test_outcomes() {
  CHECK(agent::outcomeFromRc(0) == agent::TurnOutcome::Completed);
  CHECK(agent::outcomeFromRc(-3) == agent::TurnOutcome::Cancelled);
  CHECK(agent::outcomeFromRc(-4) == agent::TurnOutcome::Incomplete);
  CHECK(agent::outcomeFromRc(-2) == agent::TurnOutcome::LoopStopped);
  CHECK(agent::outcomeFromRc(429) == agent::TurnOutcome::ApiError);
  CHECK(std::string(agent::outcomeName(agent::TurnOutcome::Incomplete)) == "incomplete");
  CHECK(std::string(agent::continueReasonName(agent::ContinueReason::ToolPrune)) == "tool_prune");
}

static void test_state_transitions() {
  agent::TurnState st;
  st.advance(agent::ContinueReason::Length);
  CHECK(st.transition == agent::ContinueReason::None);
  CHECK(st.lastReason == agent::ContinueReason::Length);
  CHECK(st.lengthStreak == 1);
  st.advance(agent::ContinueReason::Length);
  CHECK(st.lengthStreak == 2);
  st.advance(agent::ContinueReason::Empty);
  CHECK(st.emptyStreak == 1);
  CHECK(st.lengthStreak == 0);
  st.advance(agent::ContinueReason::TransientRetry);
  CHECK(st.transientRetries == 1);
  st.noteToolRoundDone();
  CHECK(st.toolRoundsSinceCompact == 1);
  CHECK(st.emptyStreak == 0);
  st.advance(agent::ContinueReason::Compaction);
  CHECK(st.consecutiveCompacts == 1);
  CHECK(st.toolRoundsSinceCompact == 0);
  st.advance(agent::ContinueReason::ProgressNudge);
  CHECK(st.textOnlyStreak == 0);  // progress nudge must not consume text-only cap
  CHECK(st.nudgesThisTurn == 0);  // managed by runTurn (only one nudge per turn)
}

static void test_progress_ledger() {
  CHECK(agent::normalizeForProgress("line  12\tat 8196") ==
        agent::normalizeForProgress("line 12 at 8196"));
  CHECK(agent::normalizeForProgress("seq 1 500") !=
        agent::normalizeForProgress("seq 501 1000"));  // distinct real outputs
  agent::ProgressLedger p;
  CHECK(p.observeRound({"{\"ok\":true,\"line\":12}"}));
  CHECK(!p.observeRound({"{\"ok\":true,\n   \"line\":12}"}));  // whitespace-only difference
  CHECK(p.observeRound({"{\"ok\":true,\"line\":99}"}));
  CHECK(p.observeRound({"{\"ok\":true,\"line\":12,\"new\":\"x\"}"}));
  p.observeAssistant("I will fix parser.py");
  CHECK(p.lastAssistantText == "I will fix parser.py");
  p.reset();
  CHECK(p.observeRound({"{\"ok\":true,\"line\":12}"}));
}

static void test_quota_classification() {
  CHECK(agent::isDeterministicQuotaError("HTTP 429: {\"error\":\"insufficient_quota\"}"));
  CHECK(agent::isDeterministicQuotaError("HTTP 429: credit_balance_exhausted"));
  CHECK(agent::isDeterministicQuotaError("HTTP 429: you have exceeded your spend_limit"));
  CHECK(!agent::isDeterministicQuotaError("HTTP 429: rate_limit_exceeded, slow down"));
  CHECK(!agent::isDeterministicQuotaError("HTTP 500: internal server error"));
}

static void test_prune_old_tool_results() {
  std::vector<agent::Message> msgs;
  msgs.push_back({"system", "you are ember"});
  msgs.push_back({"user", "ORIGINAL REQUEST KEEP VERBATIM"});
  for (int i = 0; i < 8; i++) {
    msgs.push_back({"assistant", "call"});
    agent::Message t;
    t.role = "tool";
    t.toolCallId = "c" + std::to_string(i);
    t.content = "HEAD-" + std::to_string(i) + "-" + std::string(900, 'x');
    msgs.push_back(std::move(t));
  }
  size_t before = agent::estimateMessagesTokens(msgs);
  int notes = 0;
  size_t freed = agent::pruneOldToolResults(msgs, 200, [&](std::string const&) { notes++; });
  size_t after = agent::estimateMessagesTokens(msgs);
  CHECK(freed > 0);
  CHECK(after < before);
  CHECK(notes == 1);
  CHECK(msgs[0].content == "you are ember");
  CHECK(msgs[1].content == "ORIGINAL REQUEST KEEP VERBATIM");
  int cleared = 0, recent = 0;
  for (size_t i = 2; i < msgs.size(); i++) {
    if (msgs[i].role != "tool") continue;
    if (msgs[i].content.rfind("[old tool output cleared:", 0) == 0) {
      cleared++;
      CHECK(msgs[i].content.find("HEAD-") != std::string::npos);  // head kept
    } else {
      recent++;
    }
  }
  CHECK(cleared >= 4);
  CHECK(recent >= 1);  // recent window untouched
  // Idempotent: a second pass sees no new bulky results.
  size_t freed2 = agent::pruneOldToolResults(msgs, 200);
  CHECK(freed2 == 0);
}

int main() {
  test_outcomes();
  test_state_transitions();
  test_progress_ledger();
  test_quota_classification();
  test_prune_old_tool_results();
  if (failures == 0) {
    std::printf("test_loopstate: all %d checks passed\n", checks);
    return 0;
  }
  std::printf("test_loopstate: %d/%d FAILED\n", failures, checks);
  return 1;
}
