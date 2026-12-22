#pragma once
#include <cstddef>
#include <functional>
#include <string>

namespace agent {

// One dispatched Server-Sent Event (SSE). Field names follow the WHATWG spec:
// "event:" and "id:" are optional; "data:" lines are joined with newlines.
struct SseEvent {
  std::string event;
  std::string data;
  std::string id;
};

// Incremental parser for text/event-stream bodies.
//
// Feed it arbitrary byte slices; it buffers partial lines and dispatches one
// event per blank line. Accepted line endings: LF, CRLF and lone CR.
// Tolerated variants: a missing space after the colon ("data:{...}"), comment
// lines starting with ':' and unknown fields (ignored).
//
// The parser never throws and never calls onEvent after failed() is true.
class SseParser {
 public:
  // Called once per dispatched event. Events with no data field do not fire.
  std::function<void(SseEvent const&)> onEvent;

  void feed(char const* p, size_t n);
  void feed(std::string const& s) { feed(s.data(), s.size()); }

  // Flush an event whose terminating blank line never arrived. Returns false
  // when the parser is in a failed state (oversized line).
  bool finish();

  bool failed() const { return failed_; }
  std::string const& error() const { return error_; }

 private:
  void handleLine(std::string line);
  void dispatch();

  std::string line_;
  std::string data_;
  std::string event_;
  std::string id_;
  bool hasData_ = false;
  bool skipLf_ = false;  // set after a lone CR so CRLF counts as one break
  bool failed_ = false;
  std::string error_;
};

}  // namespace agent
