// Loop-level recovery tests for runTurn (0.11.2):
// output-limit continuation, empty-response continuation, repeated-call guard,
// last-step budget, and first-user preservation during compaction.
#include "agent/client.hpp"
#include "agent/context.hpp"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <poll.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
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

static std::mutex g_mu;
static std::vector<std::string> g_responses;
static std::vector<std::string> g_bodies;
static int g_served = 0;

static std::string esc(std::string const& s) {
  std::string out;
  for (char c : s) {
    if (c == '"') out += "\\\"";
    else if (c == '\\') out += "\\\\";
    else if (c == '\n') out += "\\n";
    else out += c;
  }
  return out;
}

static std::string sseText(std::string const& content, std::string const& reason) {
  return "data: {\"id\":\"c1\",\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"" +
         esc(content) + "\"}}]}\n\n"
         "data: {\"id\":\"c1\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"" +
         esc(reason) + "\"}]}\n\n"
         "data: [DONE]\n\n";
}

static std::string sseTool(std::string const& name, std::string const& args) {
  return "data: {\"id\":\"c1\",\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"tool_calls\":[" +
         std::string("{\"index\":0,\"id\":\"call_1\",\"type\":\"function\",\"function\":{\"name\":\"") +
         esc(name) + "\",\"arguments\":\"" + esc(args) + "\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
         "data: [DONE]\n\n";
}

static void serveOnce(int cs) {
  std::string req;
  char buf[8192];
  while (req.find("\r\n\r\n") == std::string::npos) {
    int n = (int)recv(cs, buf, sizeof(buf), 0);
    if (n <= 0) break;
    req.append(buf, n);
  }
  size_t hb = req.find("\r\n\r\n");
  int clen = 0;
  if (hb != std::string::npos) {
    size_t h = req.find("Content-Length:");
    if (h != std::string::npos && h < hb) {
      size_t e = req.find("\r\n", h);
      clen = atoi(req.substr(h + 15, e - (h + 15)).c_str());
    }
  }
  while (hb != std::string::npos && (int)req.size() < (int)hb + 4 + clen) {
    int n = (int)recv(cs, buf, sizeof(buf), 0);
    if (n <= 0) break;
    req.append(buf, n);
  }
  std::string body;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (hb != std::string::npos) g_bodies.push_back(req.substr(hb + 4));
    int idx = g_served < (int)g_responses.size() ? g_served : (int)g_responses.size() - 1;
    body = g_responses.empty() ? "" : g_responses[idx];
    g_served++;
  }
  if (body.rfind("RAW:", 0) == 0) {
    std::string raw = body.substr(4);
    send(cs, raw.data(), (int)raw.size(), 0);
    close(cs);
    return;
  }
  bool isSse = body.rfind("data:", 0) == 0;
  std::string ctype = isSse ? "text/event-stream" : "application/json";
  std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: " + ctype + "\r\n"
                     "Connection: close\r\n\r\n" + body;
  send(cs, resp.data(), (int)resp.size(), 0);
  close(cs);
}

struct Fixture {
  int ls = -1;
  int port = 0;
  std::atomic<bool> stop{false};
  std::thread srv;
  agent::Client client;

  Fixture(std::vector<std::string> responses) {
    g_responses = std::move(responses);
    g_bodies.clear();
    g_served = 0;
    ls = socket(AF_INET, SOCK_STREAM, 0);
    int yes = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    bind(ls, (sockaddr*)&addr, sizeof(addr));
    socklen_t alen = sizeof(addr);
    getsockname(ls, (sockaddr*)&addr, &alen);
    port = ntohs(addr.sin_port);
    listen(ls, 16);
    srv = std::thread([this]() {
      while (!stop.load()) {
        struct pollfd pf{ls, POLLIN, 0};
        if (poll(&pf, 1, 100) <= 0) continue;
        sockaddr_in ca{};
        socklen_t cl = sizeof(ca);
        int cs = accept(ls, (sockaddr*)&ca, &cl);
        if (cs >= 0) serveOnce(cs);
      }
      close(ls);
    });
    client.configure("http://127.0.0.1:" + std::to_string(port) + "/v1", "");
  }
  ~Fixture() { stop.store(true); srv.join(); }
};

static int notes(std::vector<agent::StreamEvent> const& events) {
  int n = 0;
  for (auto const& e : events)
    if (e.kind == agent::StreamKind::ToolResult && e.toolName == "context") n++;
  return n;
}

static std::string notesText(std::vector<agent::StreamEvent> const& events) {
  std::string out;
  for (auto const& e : events)
    if (e.kind == agent::StreamKind::ToolResult && e.toolName == "context")
      out += e.toolResult + "\n";
  return out;
}

int main() {
  agent::ChatOptions opts;
  opts.model = "test-model";
  opts.stream = true;

  // A. finish_reason=length: two continuations, then the partial answer is accepted.
  {
    Fixture f({sseText("part one", "length"), sseText("part two", "length"),
               sseText("part three", "length")});
    std::vector<agent::Message> msgs{{"user", "write a long doc"}};
    std::vector<agent::StreamEvent> evs;
    int rc = agent::runTurn(f.client, msgs, opts, nullptr,
                            [&](agent::StreamEvent const& e) { evs.push_back(e); });
    CHECK(rc == 0);
    CHECK(g_served == 3);  // initial + 2 continuations (3rd length is accepted)
    CHECK(notes(evs) == 2);
    CHECK(msgs.back().content == "part three");
  }

  // B. empty response: four continuations, then an explicit early-end notice.
  {
    Fixture f({sseText("", "stop"), sseText("", "stop"), sseText("", "stop"),
               sseText("", "stop"), sseText("", "stop")});
    std::vector<agent::Message> msgs{{"user", "say something"}};
    std::vector<agent::StreamEvent> evs;
    int rc = agent::runTurn(f.client, msgs, opts, nullptr,
                            [&](agent::StreamEvent const& e) { evs.push_back(e); });
    CHECK(rc == -4);  // empty-exhausted early end must not look like success
    CHECK(g_served == 5);
    CHECK(notes(evs) == 5);
    bool sawEarlyEnd = false;
    for (auto const& e : evs)
      if (e.kind == agent::StreamKind::ToolResult && e.toolName == "context" &&
          e.toolResult.find("turn ended early") != std::string::npos)
        sawEarlyEnd = true;
    CHECK(sawEarlyEnd);
  }

  // B2. three empty replies followed by a real finish call recover cleanly.
  {
    Fixture f({sseText("", "stop"), sseText("", "stop"), sseText("", "stop"),
               sseTool("finish", "{\"summary\":\"RECOVERED\",\"status\":\"done\"}")});
    std::vector<agent::Message> msgs{{"user", "say something"}};
    std::vector<agent::StreamEvent> evs;
    int execs = 0;
    int rc = agent::runTurn(
        f.client, msgs, opts,
        [&](std::string const&, std::string const&) {
          execs++;
          return "{\"ok\":true,\"finished\":true}";
        },
        [&](agent::StreamEvent const& e) { evs.push_back(e); });
    CHECK(rc == 0);
    CHECK(g_served == 4);
    CHECK(notes(evs) == 3);
    CHECK(execs == 1);
  }

  // C. repeated tool call across rounds: suppressed on round 3, hard stop on round 4.
  {
    Fixture f({sseTool("shell_exec", "{\"command\":\"false\"}"),
               sseTool("shell_exec", "{\"command\":\"false\"}"),
               sseTool("shell_exec", "{\"command\":\"false\"}"),
               sseTool("shell_exec", "{\"command\":\"false\"}")});
    std::vector<agent::Message> msgs{{"user", "do it"}};
    std::vector<agent::StreamEvent> evs;
    int execs = 0;
    int rc = agent::runTurn(
        f.client, msgs, opts,
        [&](std::string const&, std::string const&) {
          execs++;
          return "{\"ok\":false}";
        },
        [&](agent::StreamEvent const& e) { evs.push_back(e); });
    CHECK(rc == -2);
    CHECK(execs == 2);  // round 1 and 2 executed, round 3/4 suppressed
    CHECK(g_served == 4);
    bool sawSuppressed = false;
    for (auto const& m : msgs)
      if (m.role == "tool" && m.content.find("not re-executed") != std::string::npos)
        sawSuppressed = true;
    CHECK(sawSuppressed);
  }

  // D. last-step budget: tools disabled on the final step, answer still accepted.
  {
    Fixture f({sseTool("shell_exec", "{\"command\":\"ls\"}"),
               sseText("here is what I did and what is left", "stop")});
    std::vector<agent::Message> msgs{{"user", "inspect"}};
    std::vector<agent::StreamEvent> evs;
    int execs = 0;
    int rc = agent::runTurn(
        f.client, msgs, opts,
        [&](std::string const&, std::string const&) {
          execs++;
          return "{\"ok\":true}";
        },
        [&](agent::StreamEvent const& e) { evs.push_back(e); }, 1);
    CHECK(rc == 0);
    CHECK(execs == 1);
    CHECK(g_served == 2);
    CHECK(msgs.back().content.find("what is left") != std::string::npos);
  }

  // E. compaction never summarizes the first user message.
  {
    // Summary response is non-streaming JSON.
    std::string summary =
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"SUMMARY OF OLD WORK\"},"
        "\"finish_reason\":\"stop\"}]}";
    Fixture f({summary});
    std::vector<agent::Message> msgs;
    msgs.push_back({"system", "you are ember"});
    msgs.push_back({"user", "EXACT ORIGINAL REQUEST WITH STRICT PATH /tmp/out.txt"});
    for (int i = 0; i < 40; i++) {
      msgs.push_back({"user", std::string(400, 'x') + std::to_string(i)});
      msgs.push_back({"assistant", std::string(400, 'y') + std::to_string(i)});
    }
    bool did = agent::compactConversation(f.client, msgs, opts, 2000);
    CHECK(did);
    CHECK(g_served == 1);
    CHECK(msgs[1].role == "user");
    CHECK(msgs[1].content.find("EXACT ORIGINAL REQUEST") != std::string::npos);
    CHECK(msgs[2].content.find("SUMMARY OF OLD WORK") != std::string::npos);
  }

  // E2. an existing summary is merged as EXISTING SUMMARY, never nested.
  {
    std::string merged =
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":"
        "\"KEY FACTS\\n- release code LARK-4821-QUARTZ\"},\"finish_reason\":\"stop\"}]}";
    Fixture f({merged});
    std::vector<agent::Message> msgs;
    msgs.push_back({"user", "EXACT ORIGINAL REQUEST"});
    msgs.push_back({"system", "[Summarized earlier conversation]\n"
                               "system: [Summarized earlier conversation]\n"
                               "- release code LARK-4821-QUARTZ\n"});
    for (int i = 0; i < 40; i++) {
      msgs.push_back({"user", std::string(400, 'x') + std::to_string(i)});
      msgs.push_back({"assistant", std::string(400, 'y') + std::to_string(i)});
    }
    bool did = agent::compactConversation(f.client, msgs, opts, 2000);
    CHECK(did);
    CHECK(g_served == 1);
    CHECK(g_bodies.size() == 1);
    CHECK(g_bodies[0].find("Existing summary to carry forward") != std::string::npos);
    CHECK(g_bodies[0].find("LARK-4821-QUARTZ") != std::string::npos);
    // The nested legacy header must be cleaned before reaching the model.
    CHECK(g_bodies[0].find("[Summarized earlier conversation]") == std::string::npos);
    // Result has exactly one summary message with exactly one header.
    int summaries = 0;
    for (auto const& m : msgs) {
      if (m.role == "system" && m.content.rfind("[Summarized earlier conversation]", 0) == 0) {
        summaries++;
        CHECK(m.content.find("[Summarized earlier conversation]", 26) == std::string::npos);
      }
    }
    CHECK(summaries == 1);
  }

  // E3. repeated compaction keeps facts and stays a single flat summary.
  {
    std::vector<std::string> responses;
    for (int t = 0; t < 3; t++)
      responses.push_back(
          "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":"
          "\"SUMMARY: release code LARK-4821-QUARTZ still valid\"},\"finish_reason\":\"stop\"}]}");
    Fixture f(responses);
    std::vector<agent::Message> msgs;
    msgs.push_back({"user", "EXACT ORIGINAL REQUEST"});
    for (int round = 0; round < 3; round++) {
      for (int i = 0; i < 20; i++) {
        msgs.push_back({"user", std::string(400, 'x') + std::to_string(round) + "_" + std::to_string(i)});
        msgs.push_back({"assistant", std::string(400, 'y') + std::to_string(round) + "_" + std::to_string(i)});
      }
      bool did = agent::compactConversation(f.client, msgs, opts, 2000);
      CHECK(did);
    }
    CHECK(g_served == 3);
    int summaries = 0;
    for (auto const& m : msgs) {
      if (m.role == "system" && m.content.rfind("[Summarized earlier conversation]", 0) == 0) {
        summaries++;
        CHECK(m.content.find("[Summarized earlier conversation]", 26) == std::string::npos);
        CHECK(m.content.find("LARK-4821-QUARTZ") != std::string::npos);
      }
    }
    CHECK(summaries == 1);
  }

  // F. text-only reply never ends the turn; the finish tool does.
  {
    Fixture f({sseText("I think I am done", "stop"),
               sseTool("finish", "{\"summary\":\"ALL DONE\",\"status\":\"done\"}")});
    std::vector<agent::Message> msgs{{"user", "do the work"}};
    std::vector<agent::StreamEvent> evs;
    int execs = 0;
    int rc = agent::runTurn(
        f.client, msgs, opts,
        [&](std::string const& name, std::string const&) {
          execs++;
          CHECK(name == "finish");
          return "{\"ok\":true,\"finished\":true,\"status\":\"done\"}";
        },
        [&](agent::StreamEvent const& e) { evs.push_back(e); });
    CHECK(rc == 0);
    CHECK(g_served == 2);
    CHECK(execs == 1);
    CHECK(notes(evs) == 1);
    CHECK(msgs.back().role == "assistant");
    CHECK(msgs.back().content == "ALL DONE");
  }

  // G. hard cap on text-only continuations: terminate AND report abnormal end
  // (rc=-4), never disguise unfinished work as rc=0 success.
  {
    Fixture f({sseText("text 1", "stop"), sseText("text 2", "stop"),
               sseText("text 3", "stop")});
    std::vector<agent::Message> msgs{{"user", "do the work"}};
    std::vector<agent::StreamEvent> evs;
    int rc = agent::runTurn(f.client, msgs, opts, nullptr,
                            [&](agent::StreamEvent const& e) { evs.push_back(e); });
    CHECK(rc == -4);
    CHECK(g_served == 3);
    CHECK(notes(evs) == 3);  // 2 nudges + 1 abnormal-ending note
    CHECK(msgs.back().content == "text 3");
    CHECK(notesText(evs).find("no final answer") != std::string::npos);
  }

  // H. deterministic quota 429 must not be retried.
  {
    Fixture f({"RAW:HTTP/1.1 429 Too Many Requests\r\nContent-Type: application/json\r\n"
               "Connection: close\r\n\r\n"
               "{\"error\":{\"message\":\"You have insufficient_quota on this key\"}}"});
    std::vector<agent::Message> msgs{{"user", "do it"}};
    int rc = agent::runTurn(f.client, msgs, opts, nullptr, nullptr);
    CHECK(rc == 429);
    CHECK(g_served == 1);  // no backoff retry on a deterministic quota failure
  }

  // I. transient rate-limit 429 is retried and recovers.
  {
    Fixture f({"RAW:HTTP/1.1 429 Too Many Requests\r\nContent-Type: application/json\r\n"
               "Connection: close\r\n\r\n"
               "{\"error\":{\"message\":\"rate_limit_exceeded, slow down\"}}",
               sseTool("finish", "{\"summary\":\"RECOVERED\",\"status\":\"done\"}")});
    std::vector<agent::Message> msgs{{"user", "do it"}};
    int rc = agent::runTurn(f.client, msgs, opts, nullptr, nullptr);
    CHECK(rc == 0);
    CHECK(g_served == 2);
    CHECK(msgs.back().content == "RECOVERED");
  }

  // J. a stream that already emitted visible text must never be retried after
  //    truncation (retrying would duplicate text / re-run a tool call).
  {
    Fixture f({"RAW:HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
               "Content-Length: 1000\r\nConnection: close\r\n\r\n"
               "data: {\"choices\":[{\"delta\":{\"content\":\"partial answer\"}}]}\n\n"});
    std::vector<agent::Message> msgs{{"user", "do it"}};
    std::vector<agent::StreamEvent> evs;
    int rc = agent::runTurn(
        f.client, msgs, opts, nullptr,
        [&](agent::StreamEvent const& e) { evs.push_back(e); });
    CHECK(rc != 0);
    CHECK(g_served == 1);  // no retry after partial output
    CHECK(notesText(evs).find("not retrying") != std::string::npos);
  }

  // K. tiered context governance: old tool output is pruned before any LLM
  //    compaction is requested; recent window and first user request stay whole.
  {
    std::string summary =
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"SUMMARY\"},"
        "\"finish_reason\":\"stop\"}]}";
    Fixture f({summary});
    agent::TurnLoopPolicy pol;
    pol.compactBudgetTokens = 900;
    std::vector<agent::Message> msgs;
    msgs.push_back({"user", "original request kept verbatim"});
    for (int i = 0; i < 6; i++) {
      msgs.push_back({"assistant", "calling tool"});
      agent::Message t;
      t.role = "tool";
      t.toolCallId = "c" + std::to_string(i);
      t.content = std::string(1200, 'a' + (char)i);
      msgs.push_back(std::move(t));
    }
    std::vector<std::string> decisions;
    pol.onDecision = [&](std::string const& d) { decisions.push_back(d); };
    std::vector<agent::StreamEvent> evs;
    agent::runTurn(f.client, msgs, opts, nullptr,
                   [&](agent::StreamEvent const& e) { evs.push_back(e); }, 0, pol);
    CHECK(!decisions.empty());
    CHECK(decisions[0].find("tool_prune") != std::string::npos);
    CHECK(msgs[0].content == "original request kept verbatim");
    bool sawPruned = false;
    for (auto const& m : msgs)
      if (m.role == "tool" && m.content.find("[old tool output cleared:") == 0)
        sawPruned = true;
    CHECK(sawPruned);
  }

  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
