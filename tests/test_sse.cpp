// Unit tests for the incremental Server-Sent Events parser.
// No sockets: every case feeds the parser directly, including pathological
// chunk boundaries that a real transport can produce.
#include "agent/sse.hpp"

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

using agent::SseEvent;
using agent::SseParser;

static std::vector<SseEvent> parseAll(std::string const& body, bool finish = true) {
  SseParser p;
  std::vector<SseEvent> out;
  p.onEvent = [&](SseEvent const& ev) { out.push_back(ev); };
  p.feed(body);
  if (finish) p.finish();
  return out;
}

static void testBasic() {
  auto evs = parseAll("data: hello\n\n");
  CHECK(evs.size() == 1);
  CHECK(evs.size() == 1 && evs[0].data == "hello");
  CHECK(evs.size() == 1 && evs[0].event.empty());
}

static void testLineEndings() {
  CHECK(parseAll("data: a\r\n\r\n").size() == 1);
  CHECK(parseAll("data: a\r\n\r\n")[0].data == "a");
  CHECK(parseAll("data: a\r\r").size() == 1);
  CHECK(parseAll("data: a\r\r")[0].data == "a");
  // CRLF split across two feeds: the LF must not dispatch a second event.
  SseParser p;
  std::vector<SseEvent> out;
  p.onEvent = [&](SseEvent const& ev) { out.push_back(ev); };
  p.feed("data: a\r");
  p.feed("\n\r\n");
  CHECK(out.size() == 1);
  CHECK(out.size() == 1 && out[0].data == "a");
}

static void testNoSpaceAndJson() {
  auto evs = parseAll("data:{\"a\":1}\n\n");
  CHECK(evs.size() == 1);
  CHECK(evs.size() == 1 && evs[0].data == "{\"a\":1}");
}

static void testMultilineData() {
  auto evs = parseAll("data: one\ndata: two\ndata: three\n\n");
  CHECK(evs.size() == 1);
  CHECK(evs.size() == 1 && evs[0].data == "one\ntwo\nthree");
}

static void testFieldsAndComments() {
  auto evs = parseAll(": keep-alive\nevent: delta\nid: 42\nretry: 500\ndata: v\n\n");
  CHECK(evs.size() == 1);
  CHECK(evs.size() == 1 && evs[0].event == "delta");
  CHECK(evs.size() == 1 && evs[0].id == "42");
  CHECK(evs.size() == 1 && evs[0].data == "v");
}

static void testTwoEvents() {
  auto evs = parseAll("data: a\n\ndata: b\n\n");
  CHECK(evs.size() == 2);
  CHECK(evs.size() == 2 && evs[0].data == "a" && evs[1].data == "b");
  // Event name does not leak into the next event.
  auto evs2 = parseAll("event: x\ndata: a\n\ndata: b\n\n");
  CHECK(evs2.size() == 2);
  CHECK(evs2.size() == 2 && evs2[1].event.empty());
}

static void testByteByByte() {
  std::string body = "event: msg\r\ndata: {\"k\":\"v\"}\r\n\r\ndata: second\n\n";
  SseParser p;
  std::vector<SseEvent> out;
  p.onEvent = [&](SseEvent const& ev) { out.push_back(ev); };
  for (char c : body) p.feed(&c, 1);
  p.finish();
  CHECK(out.size() == 2);
  CHECK(out.size() == 2 && out[0].event == "msg" && out[0].data == "{\"k\":\"v\"}");
  CHECK(out.size() == 2 && out[1].data == "second");
}

static void testFinishFlushes() {
  auto evs = parseAll("data: tail", true);
  CHECK(evs.size() == 1);
  CHECK(evs.size() == 1 && evs[0].data == "tail");
  // No trailing data: nothing is invented.
  CHECK(parseAll("", true).empty());
  CHECK(parseAll(": comment only\n", true).empty());
}

static void testEmptyData() {
  auto evs = parseAll("data:\n\n");
  CHECK(evs.size() == 1);
  CHECK(evs.size() == 1 && evs[0].data.empty());
}

static void testOversizedLineFails() {
  SseParser p;
  std::vector<SseEvent> out;
  p.onEvent = [&](SseEvent const& ev) { out.push_back(ev); };
  std::string big(1024 * 1024 + 8, 'x');
  p.feed(big);
  CHECK(p.failed());
  CHECK(!p.error().empty());
  // Once failed, further input is ignored and no events are dispatched.
  p.feed("\n\n");
  CHECK(out.empty());
  CHECK(!p.finish());
}

int main() {
  testBasic();
  testLineEndings();
  testNoSpaceAndJson();
  testMultilineData();
  testFieldsAndComments();
  testTwoEvents();
  testByteByByte();
  testFinishFlushes();
  testEmptyData();
  testOversizedLineFails();
  std::printf("test_sse: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
