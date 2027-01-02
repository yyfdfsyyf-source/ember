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

void App::loadPlugins() {
  pluginAdded_.clear();
  pluginOverrides_.clear();
  if (!cfg_.pluginsDir.empty()) loadOnePluginSource(cfg_.pluginsDir, "--plugins");
  for (auto const& src : cfg_.plugins) loadOnePluginSource(src, "");
}

void App::loadOnePluginSource(std::string const& src, std::string const& label) {
  std::string dir = src;
  if (src.rfind("git:", 0) == 0) {
    std::string url = trimStr(src.substr(4));
    if (url.empty()) {
      setStatus("plugin " + (label.empty() ? std::string() : label + ": ") +
                "empty git url");
      return;
    }
    std::error_code ec;
    std::filesystem::create_directories(defaultManagedPluginsDir(), ec);
    // Derive the clone dir name from the URL's file name.
    std::string name = url;
    while (!name.empty() && name.back() == '/') name.pop_back();
    auto slash = name.find_last_of('/');
    if (slash != std::string::npos) name = name.substr(slash + 1);
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".git") == 0)
      name = name.substr(0, name.size() - 4);
    std::string safe;
    for (char c : name) {
      if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
          c == '.' || c == '_' || c == '-')
        safe += c;
    }
    if (safe.empty()) {
      setStatus("plugin: cannot derive a clone dir name from " + url);
      return;
    }
    dir = (std::filesystem::path(defaultManagedPluginsDir()) / safe).string();
    if (!std::filesystem::is_directory(dir, ec)) {
      std::string cmd = "git clone --depth 1 \"" + url + "\" \"" + dir + "\"";
      CapturedCmd c = runCommandCaptured(cmd, 8192, 180000);
      if (c.exitCode != 0) {
        std::string tail = c.out;
        if (tail.size() > 400) tail = tail.substr(tail.size() - 400);
        setStatus("plugin git clone failed (exit " + std::to_string(c.exitCode) + ")" +
                  (tail.empty() ? "" : ": " + trimStr(tail)));
        return;
      }
    }
  } else {
    std::error_code ec;
    std::string abs = std::filesystem::absolute(src, ec).string();
    if (!ec) dir = abs;
  }
  std::vector<LoadedPluginInfo> infos;
  std::string e = loadPluginDir(dir, tools_, plugins_, &infos);
  if (!e.empty()) {
    setStatus(label.empty() ? "plugins: " + e : "plugins " + label + ": " + e);
  }
  for (auto& li : infos) {
    pluginAdded_.push_back(std::move(li.added));
    pluginOverrides_.push_back(std::move(li.overrides));
  }
}

void App::unloadAllPlugins() {
  for (size_t i = 0; i < plugins_.size(); i++) {
    if (i < pluginOverrides_.size())
      for (auto const& n : pluginOverrides_[i]) tools_.revert(n);
    if (i < pluginAdded_.size())
      for (auto const& n : pluginAdded_[i]) tools_.remove(n);
  }
  plugins_.clear();  // each unique_ptr destructor stops its child
  pluginAdded_.clear();
  pluginOverrides_.clear();
}

void App::runPluginCommand(std::string const& rest) {
  auto save = [&]() {
    if (!cfg_.settingsPath.empty()) saveSettingsFile(cfg_.settingsPath, cfg_);
  };
  if (rest.empty() || rest == "list") {
    if (convo_.streaming()) convo_.endStream();
    std::string out = "plugin sources (" + std::to_string(cfg_.plugins.size()) +
                      "), loaded " + std::to_string(plugins_.size());
    if (!cfg_.pluginsDir.empty()) out += "\n  --plugins: " + cfg_.pluginsDir;
    if (cfg_.plugins.empty() && cfg_.pluginsDir.empty())
      out += "\n  (no sources; /plugin add DIR|git:URL to register one)";
    for (size_t i = 0; i < cfg_.plugins.size(); i++)
      out += "\n  " + std::to_string(i + 1) + ". " + cfg_.plugins[i];
    for (auto const& p : plugins_) {
      out += "\n  \xC2\xBB " + p->name() +
             (p->version().empty() ? "" : " v" + p->version()) +
             (p->running() ? " [running, " : " [down, ") +
             std::to_string(p->toolCount()) + " tools";
      if (!p->hooks().empty())
        out += ", " + std::to_string(p->hooks().size()) + " hooks";
      if (!p->skills().empty())
        out += ", " + std::to_string(p->skills().size()) + " skills";
      out += "]";
    }
    out += "\n  /plugin add DIR|git:URL \xC2\xB7 /plugin remove N \xC2\xB7 /plugin reload";
    convo_.append(out + "\n", stAssistant());
    setStatus("/plugin 管理插件源：list | add | remove | reload");
    return;
  }
  if (rest.rfind("add ", 0) == 0) {
    std::string src = trimStr(rest.substr(4));
    if (src.empty()) {
      setStatus("用法: /plugin add DIR|git:URL");
      return;
    }
    std::string norm = src;
    if (src.rfind("git:", 0) != 0) {
      std::error_code ec;
      std::string abs = std::filesystem::absolute(src, ec).string();
      if (ec || !std::filesystem::is_directory(abs, ec)) {
        setStatus("不是目录: " + src);
        return;
      }
      norm = abs;
    }
    for (auto const& s : cfg_.plugins)
      if (s == norm) {
        setStatus("已是插件源: " + norm);
        return;
      }
    cfg_.plugins.push_back(norm);
    save();
    unloadAllPlugins();
    loadPlugins();
    setStatus("已登记并加载插件源: " + norm + "（共 " +
              std::to_string(cfg_.plugins.size()) + " 个源）");
    return;
  }
  if (rest.rfind("remove ", 0) == 0) {
    std::string arg = trimStr(rest.substr(7));
    if (arg.empty()) {
      setStatus("用法: /plugin remove N");
      return;
    }
    bool numeric = !arg.empty();
    for (char ch : arg)
      if (ch < '0' || ch > '9') numeric = false;
    int idx = -1;
    if (numeric) {
      int i = std::atoi(arg.c_str());
      if (i >= 1 && i <= (int)cfg_.plugins.size()) idx = i - 1;
    } else {
      for (size_t i = 0; i < cfg_.plugins.size(); i++)
        if (cfg_.plugins[i] == arg) {
          idx = (int)i;
          break;
        }
    }
    if (idx < 0) {
      setStatus("未找到插件源: " + arg + "（/plugin 查看列表）");
      return;
    }
    std::string gone = cfg_.plugins[(size_t)idx];
    cfg_.plugins.erase(cfg_.plugins.begin() + idx);
    save();
    unloadAllPlugins();
    loadPlugins();
    setStatus("已移除插件源: " + gone + "（剩 " +
              std::to_string(cfg_.plugins.size()) + "）");
    return;
  }
  if (rest == "reload") {
    unloadAllPlugins();
    loadPlugins();
    setStatus("插件已重载（" + std::to_string(plugins_.size()) + " 个进程）");
    return;
  }
  setStatus("用法: /plugin [list] | add DIR|git:URL | remove N | reload");
}


}  // namespace agent
