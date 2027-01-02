#include "agent/app.hpp"
#include "agent/background.hpp"
#include "agent/http.hpp"
#include "agent/loop.hpp"
#include "agent/metrics.hpp"
#include "agent/mode.hpp"
#include "agent/prompts.hpp"
#include "agent/session.hpp"
#include "agent/usage.hpp"
#include "agent/version.hpp"
#include "tui/utf8.hpp"
#include "wcwidth.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

#include "../app_internal.hpp"

namespace agent {
using namespace app_detail;

std::string App::runSubagent(std::string const& description, std::string const& prompt,
                             int maxToolLoops, int subagentId) {
  if (maxToolLoops < 1) maxToolLoops = 1;
  // Own Client per sub-agent: parallel sub-agents must not share request state.
  agent::Client c;
  c.configure(cfg_.baseUrl, cfg_.apiKey);
  std::vector<Message> child;
  child.emplace_back("user", prompt);
  ChatOptions opts;
  opts.model = cfg_.model;
  opts.stream = false;
  opts.jsonMode = false;
  opts.toolResultCap = cfg_.toolResultCap;
  opts.prune = cfg_.pruneBeforeSend;
  opts.cancel = cancelFlag_;  // propagate cancellation from the parent turn
  applyThinking(opts);
  // Same ending contract as the main turn: the finish tool ends the work. A
  // plain-text reply is nudged back by the loop policy, so asking for plain
  // text here (the old wording) only wasted a round trip per sub-agent.
  opts.systemPrompt =
      "You are a subagent completing a delegated task" +
      (description.empty() ? std::string(".")
                           : " (\"" + description + "\").") +
      " Work toward the goal independently: you have your own conversation and "
      "context budget, do not rely on the main session's history. Use the "
      "available tools to do the work; your tool calls and their results are "
      "mirrored to the user, so prefer clear commands over silent guessing. When "
      "the task is complete (or truly blocked), call the finish tool with a "
      "short summary of the outcome.";
  opts.systemPrompt += workspaceNote();
  std::vector<std::string> subset = tools_.enabledNames();
  // No nesting: sub-agents cannot spawn further sub-agents, and asking the user
  // from a parallel worker would deadlock the shared input line.
  subset.erase(std::remove(subset.begin(), subset.end(), "subagent"), subset.end());
  subset.erase(std::remove(subset.begin(), subset.end(), "subagent_parallel"), subset.end());
  subset.erase(std::remove(subset.begin(), subset.end(), "ask_user"), subset.end());
  opts.toolsJson = tools_.toolsJson(subset);
  // Same in-turn compaction as the main turn (including the 2x emergency
  // channel): a long-running sub-agent must not lose its context window
  // halfway just because its final compaction only runs at the end.
  TurnLoopPolicy pol;
  pol.compactBudgetTokens = cfg_.budgetTokens;
  // Runs on the worker thread (the main agent is parked waiting for this tool).
  int rc = 0;
  try {
    rc = runTurn(
        c, child, opts,
        [this](std::string const& name, std::string const& argsJson) {
          return execTool(name, argsJson);
        },
        [subagentId](StreamEvent const& ev) {
          // Mirror tool activity to the main conversation so the user can see
          // what a delegated worker is doing (deltas stay private to it).
          if (ev.kind == StreamKind::ToolCall || ev.kind == StreamKind::ToolResult)
            mirrorSubagentEvent(ev, subagentId);
        },
        maxToolLoops, pol);
  } catch (std::exception const& e) {
    mini::Value o = mini::Value::makeObject();
    o.set("ok", mini::Value::makeBool(false));
    o.set("error", mini::Value::makeString(std::string("subagent exception: ") + e.what()));
    return mini::dump(o);
  } catch (...) {
    return "{\"ok\":false,\"error\":\"subagent exception (unknown)\"}";
  }
  if (rc != 0) {
    mini::Value o = mini::Value::makeObject();
    o.set("ok", mini::Value::makeBool(false));
    o.set("error",
          mini::Value::makeString("subagent turn failed (rc " + std::to_string(rc) + ")"));
    return mini::dump(o);
  }
  // Compact even on failure so a long sub-agent cannot blow its own context.
  if (cfg_.budgetTokens > 0) {
    ChatOptions copts;
    copts.model = cfg_.model;
    copts.stream = false;
    copts.thinking = cfg_.thinking;
    copts.thinkingStyle = cfg_.thinkingStyle;
    copts.systemPrompt = opts.systemPrompt;
    copts.toolResultCap = cfg_.toolResultCap;
    copts.prune = cfg_.pruneBeforeSend;
    try {
      compactConversation(c, child, copts, cfg_.budgetTokens,
                          [](std::string const&) {});
    } catch (...) {
    }
  }
  // The final assistant message without tool calls is the answer. When the
  // sub-agent ended via the finish tool, api.cpp already appended the finish
  // summary as a plain assistant message, so this picks it up.
  for (auto it = child.rbegin(); it != child.rend(); ++it) {
    if (it->role == "assistant" && it->toolCalls.empty() && !it->content.empty())
      return it->content;
  }
  return "(no answer)";
}

std::string App::runSubagentsParallel(std::string const& tasksJson) {
  mini::Value v;
  if (!mini::tryParse(tasksJson, v)) return "{\"error\":\"invalid tasks JSON\"}";
  mini::Value const* tasks = v.get("tasks");
  if (!tasks || tasks->type != mini::Value::Array) return "{\"error\":\"tasks must be an array\"}";
  int64_t maxPar = v.has("max_parallel") ? v.get("max_parallel")->asInt(4) : 4;
  if (maxPar < 1) maxPar = 1;
  if (maxPar > 12) maxPar = 12;

  struct Item {
    std::string description;
    std::string prompt;
    int maxLoops = 15;
    int id = 1;
  };
  std::vector<Item> items;
  for (auto const& t : tasks->arr) {
    if (t.type != mini::Value::Object) continue;
    Item it;
    it.description = t.has("description") ? t.get("description")->asString() : "";
    it.prompt = t.has("prompt") ? t.get("prompt")->asString() : "";
    if (it.prompt.empty()) continue;
    if (t.has("max_tool_loops")) {
      it.maxLoops = (int)t.get("max_tool_loops")->asInt(15);
      if (it.maxLoops < 1) it.maxLoops = 1;
      if (it.maxLoops > 60) it.maxLoops = 60;
    }
    items.push_back(std::move(it));
  }
  if (items.empty()) return "{\"error\":\"no tasks to run\"}";

  std::vector<std::string> results(items.size());
  std::atomic<size_t> next{0};
  size_t threads = std::min<size_t>((size_t)maxPar, items.size());
  if (threads < 1) threads = 1;
  // 1-based ids so mirrored tool events can be attributed per worker; a single
  // delegation uses id 1 as well.
  for (size_t i = 0; i < items.size(); i++) items[i].id = (int)(i + 1);
  std::vector<std::thread> pool;
  pool.reserve(threads);
  for (size_t t = 0; t < threads; t++) {
    pool.emplace_back([this, &items, &results, &next]() {
      for (;;) {
        // Do not start new work once the parent turn has been cancelled.
        if (cancelFlag_ && cancelFlag_->load(std::memory_order_relaxed)) break;
        size_t i = next.fetch_add(1);
        if (i >= items.size()) break;
        results[i] = runSubagent(items[i].description, items[i].prompt,
                                 items[i].maxLoops, items[i].id);
      }
    });
  }
  for (auto& th : pool) th.join();

  mini::Value out = mini::Value::makeArray();
  for (size_t i = 0; i < items.size(); i++) {
    mini::Value one = mini::Value::makeObject();
    if (!items[i].description.empty())
      one.set("description", mini::Value::makeString(items[i].description));
    one.set("result", mini::Value::makeString(results[i]));
    // Per-item ok flag: a failed worker must not read as a success.
    mini::Value ir;
    if (mini::tryParse(results[i], ir) && ir.type == mini::Value::Object) {
      bool bad = false;
      if (mini::Value const* o = ir.get("ok")) bad = !o->asBool(true);
      if (!bad && ir.has("error")) bad = true;
      one.set("ok", mini::Value::makeBool(!bad));
    } else {
      one.set("ok", mini::Value::makeBool(true));
    }
    out.arr.push_back(std::move(one));
  }
  mini::Value res = mini::Value::makeObject();
  res.set("ok", mini::Value::makeBool(true));
  res.set("count", mini::Value::makeInt((int64_t)items.size()));
  res.set("results", std::move(out));
  return mini::dump(res);
}


}  // namespace agent
