#include "agent/rpc.hpp"
#include "minijson.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <cerrno>
#endif

namespace agent {

namespace {

std::string lowerAscii(std::string s) {
  for (auto& c : s) c = (char)std::tolower((unsigned char)c);
  return s;
}

}  // namespace

struct RpcProcess::Impl {
#ifdef _WIN32
  HANDLE hChild = INVALID_HANDLE_VALUE;
  HANDLE hInWrite = INVALID_HANDLE_VALUE;   // we write -> child stdin
  HANDLE hOutRead = INVALID_HANDLE_VALUE;   // we read  <- child stdout
#else
  pid_t pid = -1;
  int inFd = -1;
  int outFd = -1;
#endif
  std::mutex mu;
  std::atomic<bool> alive{false};
  uint64_t nextId = 1;

  bool writeLine(std::string const& line) {
#ifdef _WIN32
    std::string data = line + "\n";
    DWORD written = 0;
    return WriteFile(hInWrite, data.data(), (DWORD)data.size(), &written, nullptr) &&
           written == data.size();
#else
    std::string data = line + "\n";
    ssize_t n = ::write(inFd, data.data(), data.size());
    return n == (ssize_t)data.size();
#endif
  }

  // Reads one line from the child, up to timeoutMs. Returns false on EOF.
  bool readLine(std::string& out, int timeoutMs) {
#ifdef _WIN32
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    std::string acc;
    char b;
    DWORD n = 0;
    while (true) {
      if (!PeekNamedPipe(hOutRead, nullptr, 0, nullptr, &n, nullptr)) return false;
      if (n > 0) {
        if (!ReadFile(hOutRead, &b, 1, &n, nullptr) || n != 1) return false;
        if (b == '\n') { out = acc; return true; }
        acc += b;
        continue;
      }
      if (std::chrono::steady_clock::now() >= deadline) { out.clear(); return false; }
      if (!alive) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
#else
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    std::string acc;
    char b;
    while (true) {
      ssize_t n = ::read(outFd, &b, 1);
      if (n == 1) {
        if (b == '\n') { out = acc; return true; }
        acc += b;
        continue;
      }
      if (n == 0) { alive = false; return false; }
      if (n < 0 && errno == EINTR) continue;
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        if (std::chrono::steady_clock::now() >= deadline) { out.clear(); return false; }
        if (!alive) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
        continue;
      }
      return false;  // 其它错误别再空转到 deadline
    }
#endif
  }

  // Spawns the child with optional extra environment variables. On Windows,
  // .cmd/.bat wrappers (e.g. npx) are run through cmd.exe; the extra env is
  // applied to the child only and restored afterwards.
  bool spawn(std::string const& exePath, std::vector<std::string> const& args,
             std::vector<std::pair<std::string, std::string>> const& env) {
#ifdef _WIN32
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof sa;
    sa.bInheritHandle = TRUE;
    sa.lpSecurityDescriptor = nullptr;
    HANDLE inRead, inWrite, outRead, outWrite;
    if (!CreatePipe(&inRead, &inWrite, &sa, 0) || !CreatePipe(&outRead, &outWrite, &sa, 0))
      return false;
    SetHandleInformation(inWrite, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);

    std::vector<std::pair<std::string, std::string>> backup;
    for (auto const& kv : env) {
      char const* old = getenv(kv.first.c_str());
      backup.emplace_back(kv.first, old ? std::string(old) : std::string());
      _putenv_s(kv.first.c_str(), kv.second.c_str());
    }

    std::string base = lowerAscii(std::filesystem::path(exePath).filename().string());
    bool needsCmd =
        (base.size() > 4 &&
         (base.substr(base.size() - 4) == ".cmd" || base.substr(base.size() - 4) == ".bat")) ||
        base == "npx" || base == "npx.exe" || base == "npx.cmd" || base == "npx.bat";
    std::string cmd;
    if (needsCmd) {
      cmd = "/C \"" + exePath + "\"";
      for (auto const& a : args) cmd += " \"" + a + "\"";
    } else {
      cmd = "\"" + exePath + "\"";
      for (auto const& a : args) cmd += " \"" + a + "\"";
    }
    std::vector<char> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(0);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    std::memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.hStdInput = inRead;
    si.hStdOutput = outWrite;
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    si.dwFlags |= STARTF_USESTDHANDLES;
    std::memset(&pi, 0, sizeof pi);
    BOOL ok = CreateProcessA(needsCmd ? "cmd.exe" : nullptr, cmdBuf.data(), nullptr, nullptr,
                             TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    for (auto const& kv : backup) _putenv_s(kv.first.c_str(), kv.second.c_str());
    CloseHandle(inRead);
    CloseHandle(outWrite);
    if (!ok) {
      CloseHandle(inWrite);
      CloseHandle(outRead);
      return false;
    }
    CloseHandle(pi.hThread);
    hChild = pi.hProcess;
    hInWrite = inWrite;
    hOutRead = outRead;
    alive = true;
    return true;
#else
    int inP[2], outP[2];
    if (pipe(inP) != 0 || pipe(outP) != 0) return false;
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
      dup2(inP[0], 0);
      dup2(outP[1], 1);
      close(inP[0]); close(inP[1]); close(outP[0]); close(outP[1]);
      for (auto const& kv : env) setenv(kv.first.c_str(), kv.second.c_str(), 1);
      std::vector<std::string> argv = {exePath};
      argv.insert(argv.end(), args.begin(), args.end());
      std::vector<char*> cargv;
      for (auto const& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
      cargv.push_back(nullptr);
      execvp(exePath.c_str(), cargv.data());
      _exit(127);
    }
    close(inP[0]); close(outP[1]);
    this->pid = pid;
    inFd = inP[1];
    outFd = outP[0];
    // 读端设为非阻塞：readLine 的 timeoutMs 是靠"读到 EAGAIN 就查截止时间"
    // 实现的，阻塞 fd 会让 read() 直接睡死，超时形同不存在（子进程沉默时
    // 整个 agent 跟着挂）。
    fcntl(outFd, F_SETFL, O_NONBLOCK);
    alive = true;
    return true;
#endif
  }
};

RpcProcess::RpcProcess() = default;
RpcProcess::~RpcProcess() { stop(); }

bool RpcProcess::spawnChild(std::string const& exePath, std::vector<std::string> const& args,
                            std::vector<std::pair<std::string, std::string>> const& env) {
  impl_ = std::make_unique<Impl>();
  if (!impl_->spawn(exePath, args, env)) {
    impl_.reset();
    return false;
  }
  return true;
}

std::string RpcProcess::request(std::string const& method, std::string const& paramsJson,
                                int timeoutMs) {
  lastError_.clear();
  if (!impl_ || !impl_->alive) {
    lastError_ = "plugin process is not running";
    return "";
  }
  mini::Value req = mini::Value::makeObject();
  req.set("jsonrpc", mini::Value::makeString("2.0"));
  req.set("method", mini::Value::makeString(method));
  mini::Value id;
  id.type = mini::Value::Int;
  id.i = (int64_t)(impl_->nextId++);
  req.set("id", std::move(id));
  mini::Value pv;
  if (!mini::tryParse(paramsJson, pv) || pv.type != mini::Value::Object) {
    pv = mini::Value::makeObject();
  }
  req.set("params", std::move(pv));
  std::string line = mini::dump(req);

  std::string resp;
  {
    std::lock_guard lk(impl_->mu);
    if (!impl_->writeLine(line)) {
      impl_->alive = false;
      lastError_ = "plugin write failed";
      return "";
    }
    // Responses carry an "id"; a line with a method but no id is a server
    // notification (e.g. MCP logging) and is skipped.
    while (true) {
      std::string one;
      if (!impl_->readLine(one, timeoutMs)) {
        if (impl_->alive) lastError_ = "plugin request timed out";
        else lastError_ = "plugin process exited";
        return "";
      }
      mini::Value v;
      if (!mini::tryParse(one, v) || v.type != mini::Value::Object) {
        lastError_ = "plugin returned non-JSON";
        return "";
      }
      if (v.has("method") && !v.has("id")) continue;  // notification
      resp = one;
      break;
    }
  }
  return resp;
}

bool RpcProcess::notify(std::string const& method, std::string const& paramsJson) {
  if (!impl_ || !impl_->alive) {
    lastError_ = "plugin process is not running";
    return false;
  }
  mini::Value req = mini::Value::makeObject();
  req.set("jsonrpc", mini::Value::makeString("2.0"));
  req.set("method", mini::Value::makeString(method));
  mini::Value pv;
  if (!mini::tryParse(paramsJson, pv) || pv.type != mini::Value::Object) {
    pv = mini::Value::makeObject();
  }
  req.set("params", std::move(pv));
  std::lock_guard lk(impl_->mu);
  if (!impl_->writeLine(mini::dump(req))) {
    impl_->alive = false;
    lastError_ = "plugin write failed";
    return false;
  }
  return true;
}

void RpcProcess::stop() {
  if (!impl_) return;
  std::lock_guard lk(impl_->mu);
  impl_->alive = false;
#ifdef _WIN32
  if (impl_->hChild != INVALID_HANDLE_VALUE) {
    TerminateProcess(impl_->hChild, 1);
    WaitForSingleObject(impl_->hChild, 2000);
    CloseHandle(impl_->hChild);
    impl_->hChild = INVALID_HANDLE_VALUE;
  }
  if (impl_->hInWrite != INVALID_HANDLE_VALUE) {
    CloseHandle(impl_->hInWrite);
    impl_->hInWrite = INVALID_HANDLE_VALUE;
  }
  if (impl_->hOutRead != INVALID_HANDLE_VALUE) {
    CloseHandle(impl_->hOutRead);
    impl_->hOutRead = INVALID_HANDLE_VALUE;
  }
#else
  if (impl_->pid > 0) {
    kill(impl_->pid, SIGTERM);
    int st = 0;
    waitpid(impl_->pid, &st, 0);
    impl_->pid = -1;
  }
  if (impl_->inFd >= 0) { close(impl_->inFd); impl_->inFd = -1; }
  if (impl_->outFd >= 0) { close(impl_->outFd); impl_->outFd = -1; }
#endif
}

bool RpcProcess::running() const { return impl_ && impl_->alive; }

}  // namespace agent
