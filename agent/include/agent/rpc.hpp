#pragma once
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace agent {

// One child process speaking line-delimited JSON-RPC 2.0 over stdio — the
// shared transport behind native plugins (plugins.hpp), MCP stdio servers and
// future delegate agents (dsh). The transport owns spawn/teardown, framing
// (exactly one JSON document per line) and request/response correlation;
// subclasses layer their handshake and methods on top.
//
// The child must print exactly one JSON document per line on stdout and must
// not write anything else there (stderr is free for logging). Lines that carry
// a "method" but no "id" are notifications and are skipped while waiting for a
// response.
class RpcProcess {
 public:
  RpcProcess();
  virtual ~RpcProcess();
  RpcProcess(RpcProcess const&) = delete;
  RpcProcess& operator=(RpcProcess const&) = delete;

  bool running() const;
  void stop();
  std::string const& name() const { return name_; }
  std::string const& lastError() const { return lastError_; }

  // Low-level request: sends {"jsonrpc","id","method","params"} and returns
  // the first non-notification response line. Empty on transport error or
  // timeout (see lastError()). Serialised against the pipe with a mutex.
  std::string request(std::string const& method, std::string const& paramsJson,
                      int timeoutMs = 10000);
  // Fire-and-forget notification (no "id", nothing is read back). Returns
  // false when the child is not running or the write failed.
  bool notify(std::string const& method, std::string const& paramsJson);

 protected:
  // Spawns the child; extra env entries apply to the child only and are
  // restored afterwards. On Windows, .cmd/.bat wrappers (e.g. npx) run through
  // cmd.exe. Returns false on failure (the process is left stopped).
  bool spawnChild(std::string const& exePath, std::vector<std::string> const& args,
                  std::vector<std::pair<std::string, std::string>> const& env);
  void setName(std::string const& n) { name_ = n; }

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  std::string name_;
  std::string lastError_;
};

}  // namespace agent
