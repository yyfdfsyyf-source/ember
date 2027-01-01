#include "agent/metrics.hpp"
#include "minijson.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace agent {

namespace {
std::mutex gLastChatMu;
LastChatStats gLastChat;

std::string compactNum(int64_t n) {
  if (n >= 1000000) {
    char b[32];
    std::snprintf(b, sizeof b, "%.1fM", n / 1000000.0);
    return b;
  }
  if (n >= 1000) {
    char b[32];
    std::snprintf(b, sizeof b, "%.1fk", n / 1000.0);
    return b;
  }
  return std::to_string(n);
}

std::string shortPath(std::string const& p, size_t maxLen = 34) {
  std::string s = p;
  auto pos = s.rfind('/');
  if (pos != std::string::npos && pos + 1 < s.size()) {
    // Keep the last two path components when possible.
    auto prev = s.rfind('/', pos - 1);
    if (prev != std::string::npos) s = s.substr(prev + 1);
    else s = s.substr(pos + 1);
  }
  if (s.size() > maxLen) s = s.substr(s.size() - maxLen);
  return s;
}

std::string clip(std::string const& s, size_t maxLen) {
  return s.size() <= maxLen ? s : s.substr(0, maxLen);
}

std::string jstr(mini::Value const& o, char const* key) {
  mini::Value const* v = o.get(key);
  return v && v->type == mini::Value::String ? v->asString() : std::string();
}
}  // namespace

LastChatStats snapshotLastChat() {
  std::lock_guard lk(gLastChatMu);
  return gLastChat;
}

void noteLastChat(LastChatStats const& s) {
  std::lock_guard lk(gLastChatMu);
  gLastChat = s;
}

int TurnMetrics::estimateTokens(std::string const& text) {
  // 1 token ~ 4 ASCII bytes or ~3 UTF-8 bytes (CJK). Cheap and monotone; the
  // average is calibrated against provider-reported completionTokens on Done.
  int ascii = 0, utf8 = 0, toks = 0;
  for (unsigned char c : text) {
    if (c < 0x80) {
      if (++ascii >= 4) { toks++; ascii = 0; }
    } else {
      if (++utf8 >= 3) { toks++; utf8 = 0; }
    }
  }
  return toks;
}

void TurnMetrics::beginTurn() {
  start_ = Clock::now();
  active_ = true;
  frozen_ = false;
  samples_.clear();
  buckets_.clear();
  streamedTokens_ = 0;
  promptTokens_ = 0;
  completionTokens_ = 0;
  generationMs_ = 0;
  firstTokenMs_ = -1;
  cachedTokens_ = 0;
  toolCalls_ = 0;
  lastToolMs_ = 0;
  plan_ = "等待首个动作";
  recentTools_.clear();
}

int64_t TurnMetrics::elapsedMs() const {
  if (!active_ && !frozen_) return 0;
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start_).count();
}

void TurnMetrics::rollBuckets(int64_t nowSec) {
  while (!buckets_.empty() && buckets_.front().sec < nowSec - 60)
    buckets_.erase(buckets_.begin());
  while (!samples_.empty() && samples_.front().first < nowSec * 1000 - 1500)
    samples_.pop_front();
}

void TurnMetrics::onDelta(std::string const& text) {
  if (!active_ || text.empty()) return;
  int64_t ms = elapsedMs();
  if (firstTokenMs_ < 0) firstTokenMs_ = ms;
  int t = estimateTokens(text);
  streamedTokens_ += t;
  int64_t sec = ms / 1000;
  rollBuckets(sec);
  samples_.emplace_back(ms, t);
  if (!buckets_.empty() && buckets_.back().sec == sec) {
    buckets_.back().tokens += t;
  } else {
    buckets_.push_back({sec, t});
  }
  if (toolCalls_ == 0) plan_ = "正在生成回复";
}

void TurnMetrics::onDone(LastChatStats const& s) {
  if (!active_) return;
  generationMs_ += std::max<int64_t>(0, s.llmMs);
  promptTokens_ += std::max<int64_t>(0, s.promptTokens);
  completionTokens_ += std::max<int64_t>(0, s.completionTokens);
  cachedTokens_ += std::max<int64_t>(0, s.cachedTokens);
  if (firstTokenMs_ < 0 && s.firstTokenMs >= 0) firstTokenMs_ = s.firstTokenMs;
}

std::string TurnMetrics::describeTool(std::string const& name,
                                       std::string const& args, int subagent) {
  std::string who = subagent > 0 ? "[子agent " + std::to_string(subagent) + "] " : "";
  mini::Value o;
  bool ok = mini::tryParse(args, o) && o.type == mini::Value::Object;
  auto arg = [&](char const* k) { return ok ? jstr(o, k) : std::string(); };
  if (name == "finish") return "完成并汇报";
  if (name == "shell_exec") {
    std::string c = arg("command");
    return who + "执行命令 " + clip(c, 42);
  }
  if (name == "file_read") return who + "读取 " + shortPath(arg("path"));
  if (name == "file_write") return who + "写入 " + shortPath(arg("path"));
  if (name == "edit" || name == "patch") return who + "修改 " + shortPath(arg("path"));
  if (name == "glob" || name == "grep" || name == "file_list")
    return who + "检索 " + clip(arg("pattern").empty() ? arg("path") : arg("pattern"), 36);
  if (name == "web_fetch") return who + "抓取 " + clip(arg("url"), 40);
  if (name == "subagent") return "委派子任务 " + clip(arg("description").empty() ? arg("prompt") : arg("description"), 36);
  if (name == "subagent_parallel") return "并行委派多个子任务";
  if (name == "background_start") return who + "后台执行 " + clip(arg("command"), 36);
  if (name == "todowrite" && ok) {
    mini::Value const* arr = o.get("todos");
    if (arr && arr->type == mini::Value::Array) {
      for (auto const& t : arr->arr) {
        std::string st = jstr(t, "status");
        if (st == "in_progress" || st == "pending") {
          std::string c = jstr(t, "content");
          if (!c.empty()) return "计划: " + clip(c, 40);
        }
      }
    }
    return "更新任务清单";
  }
  if (name == "context") return "压缩上下文";
  return who + "调用 " + name;
}

void TurnMetrics::onToolCall(std::string const& name, std::string const& args, int subagent) {
  if (!active_) return;
  toolCalls_++;
  lastToolMs_ = elapsedMs();
  plan_ = describeTool(name, args, subagent);
  if (recentTools_.size() >= 5) recentTools_.erase(recentTools_.begin());
  recentTools_.push_back(describeTool(name, args, subagent));
}

void TurnMetrics::freeze() {
  active_ = false;
  frozen_ = true;
}

double TurnMetrics::liveTps() const {
  if (!active_) return 0.0;
  int64_t now = elapsedMs();
  int64_t cutoff = now - 1000;
  int toks = 0;
  for (auto const& s : samples_)
    if (s.first >= cutoff) toks += s.second;
  // opencode semantics: live rate resets after a tool/pause gap.
  if (!samples_.empty() && samples_.back().first < now - 1000) return 0.0;
  return std::max(0.0, toks / std::max(0.25, std::min<double>(1.0, (now - std::max<int64_t>(0, cutoff)) / 1000.0)));
}

double TurnMetrics::avgTps() const {
  if (generationMs_ <= 0) return 0.0;
  int64_t toks = completionTokens_ > 0 ? completionTokens_ : streamedTokens_;
  return toks * 1000.0 / generationMs_;
}

double TurnMetrics::peakTps() const {
  int best = 0;
  for (auto const& b : buckets_) best = std::max(best, b.tokens);
  return std::max<double>(best, avgTps());
}

std::vector<int> TurnMetrics::sparkline(int count) const {
  std::vector<int> out(count, 0);
  int n = (int)buckets_.size();
  for (int i = 0; i < count; i++) {
    int idx = n - count + i;
    if (idx >= 0 && idx < n) out[i] = buckets_[idx].tokens;
  }
  return out;
}

std::string TurnMetrics::nextPlan() const {
  if (!active_ && !frozen_) return "就绪";
  if (plan_ == "等待首个动作" && streamedTokens_ == 0 && toolCalls_ == 0) return "思考中";
  return plan_;
}

std::string TurnMetrics::hudLine(int maxWidth) const {
  if (!active_ && !frozen_) return "";
  static char const* kBlocks[] = {"\xE2\x96\x81", "\xE2\x96\x82", "\xE2\x96\x83",
                                  "\xE2\x96\x84", "\xE2\x96\x85", "\xE2\x96\x86",
                                  "\xE2\x96\x87", "\xE2\x96\x88"};
  double live = liveTps();
  double avg = avgTps();
  double rate = active_ ? (live > 0 ? live : avg) : avg;
  auto vals = sparkline(8);
  int peak = 1;
  for (int v : vals) peak = std::max(peak, v);
  std::string bars;
  for (int v : vals) {
    int idx = (int)std::round(v * 7.0 / peak);
    bars += kBlocks[std::max(0, std::min(7, idx))];
  }
  std::string toks = compactNum(completionTokens_ > 0 ? completionTokens_ : streamedTokens_);
  char rateBuf[32];
  std::snprintf(rateBuf, sizeof rateBuf, "%.1f", rate);

  std::string s = "\xE2\x9A\xA1 " + std::string(rateBuf) + " tok/s " + bars + "  " +
                  toks + " tok  " + std::to_string(toolCalls_) + " tools  \xC2\xB7  " + nextPlan();
  // Drop trailing segments first on narrow terminals, keep the core rate/tokens.
  if ((int)s.size() > maxWidth && maxWidth > 12) {
    std::string compact = "\xE2\x9A\xA1 " + std::string(rateBuf) + " tok/s  " + toks +
                          " tok  " + std::to_string(toolCalls_) + " tools";
    if ((int)compact.size() <= maxWidth) return compact;
  }
  return clip(s, (size_t)std::max(0, maxWidth));
}

std::string TurnMetrics::detailText() const {
  std::string s;
  char buf[128];
  std::snprintf(buf, sizeof buf, "本轮速率 (live / avg / peak): %.1f / %.1f / %.1f tok/s\n",
                liveTps(), avgTps(), peakTps());
  s += buf;
  std::snprintf(buf, sizeof buf, "Token: 输出 %s  输入 %s  缓存 %s\n",
                compactNum(completionTokens_ > 0 ? completionTokens_ : streamedTokens_).c_str(),
                compactNum(promptTokens_).c_str(), compactNum(cachedTokens_).c_str());
  s += buf;
  std::snprintf(buf, sizeof buf, "工具调用: %lld   首 token: %s   生成耗时: %lld ms\n",
                (long long)toolCalls_,
                firstTokenMs_ >= 0 ? (std::to_string(firstTokenMs_) + " ms").c_str() : "-",
                (long long)generationMs_);
  s += buf;
  s += "下一步计划: " + nextPlan() + "\n";
  if (!recentTools_.empty()) {
    s += "\n最近工具:\n";
    for (auto const& t : recentTools_) s += "  " + t + "\n";
  }
  return s;
}

}  // namespace agent
