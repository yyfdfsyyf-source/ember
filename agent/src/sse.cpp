#include "agent/sse.hpp"

#include <utility>

namespace agent {

namespace {
// A single line longer than this is treated as a protocol error rather than
// growing without bound on a malformed stream.
constexpr size_t kMaxLineBytes = 1024 * 1024;
}  // namespace

void SseParser::feed(char const* p, size_t n) {
  if (failed_ || p == nullptr) return;
  for (size_t i = 0; i < n; i++) {
    char c = p[i];
    if (c == '\r') {
      handleLine(std::move(line_));
      line_.clear();
      skipLf_ = true;
      if (failed_) return;
      continue;
    }
    if (c == '\n') {
      if (skipLf_) {
        skipLf_ = false;
        continue;
      }
      handleLine(std::move(line_));
      line_.clear();
      if (failed_) return;
      continue;
    }
    skipLf_ = false;
    line_ += c;
    if (line_.size() > kMaxLineBytes) {
      failed_ = true;
      error_ = "SSE line exceeds 1 MiB";
      line_.clear();
      data_.clear();
      return;
    }
  }
}

void SseParser::handleLine(std::string line) {
  if (line.empty()) {
    dispatch();
    return;
  }
  if (line[0] == ':') return;  // comment / keep-alive

  size_t colon = line.find(':');
  std::string name = colon == std::string::npos ? line : line.substr(0, colon);
  std::string value;
  if (colon != std::string::npos) {
    value = line.substr(colon + 1);
    if (!value.empty() && value[0] == ' ') value.erase(0, 1);
  }

  if (name == "data") {
    if (hasData_) data_ += '\n';
    data_ += value;
    hasData_ = true;
  } else if (name == "event") {
    event_ = std::move(value);
  } else if (name == "id") {
    id_ = std::move(value);
  }
  // "retry:" and unknown fields are intentionally ignored.
}

void SseParser::dispatch() {
  if (!hasData_) {
    // A blank line still resets the event name/id per spec.
    event_.clear();
    id_.clear();
    return;
  }
  SseEvent ev;
  ev.event = std::move(event_);
  ev.data = std::move(data_);
  ev.id = std::move(id_);
  event_.clear();
  id_.clear();
  data_.clear();
  hasData_ = false;
  if (onEvent) onEvent(ev);
}

bool SseParser::finish() {
  if (failed_) return false;
  if (!line_.empty()) {
    handleLine(std::move(line_));
    line_.clear();
  }
  if (hasData_) dispatch();
  return !failed_;
}

}  // namespace agent
