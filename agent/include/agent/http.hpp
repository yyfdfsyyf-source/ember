#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace agent {

// Transport-level failure classes. Http means the transfer itself succeeded
// but the server answered with a 4xx/5xx status (see HttpResponse::status).
enum class NetError {
  None = 0,
  InvalidUrl,
  Dns,
  Connect,
  Timeout,
  Tls,
  Proxy,
  Protocol,
  Truncated,
  Cancelled,
  Http,
  Unknown,
};

char const* netErrorName(NetError e);

struct HttpRequest {
  std::string url;
  std::string method = "POST";
  std::string body;
  std::vector<std::pair<std::string, std::string>> headers;

  // New timeout model. connectTimeoutSec covers DNS+TCP+TLS; idleTimeoutSec
  // is the maximum gap between two body chunks; totalTimeoutSec caps the whole
  // request (0 = unlimited).
  int connectTimeoutSec = 10;
  int idleTimeoutSec = 60;
  int totalTimeoutSec = 600;

  // Legacy knob: when > 0 it overrides all three timeouts above with one
  // wall-clock limit, matching the old HttpRequest::timeoutSec behaviour.
  int timeoutSec = 0;

  int maxRedirects = 5;
  bool followRedirects = true;
  bool decompress = true;
  bool captureHeaders = false;

  // Set to true from another thread to abort the transfer. nullptr means the
  // request cannot be cancelled.
  std::shared_ptr<std::atomic<bool>> cancel;
};

struct HttpResponse {
  int status = -1;
  NetError error = NetError::None;
  std::string errorDetail;
  std::vector<std::pair<std::string, std::string>> headers;
  size_t bytes = 0;
  bool truncated = false;
};

// Perform a request, delivering body chunks to onChunk as they arrive.
// Returning false from onChunk stops the transfer early; the result then has
// error == NetError::Cancelled. Redirects, decompression, proxies and
// cancellation are handled inside the transport, identically on WinHTTP and
// libcurl.
HttpResponse httpPerform(HttpRequest const& req,
                         std::function<bool(char const*, size_t)> onChunk);

// Legacy API: returns the HTTP status, or -1 on transport error. Body chunks
// go to onChunk; the transfer cannot be aborted from the callback.
int httpRequest(HttpRequest const& req, std::function<void(char const*, size_t)> onChunk);

// Detail about the last transport failure (empty if none). Thread-local.
std::string httpLastErrorDetail();

// Full result of the last request performed on this thread.
HttpResponse httpLastResponse();

}  // namespace agent
