#pragma once
// Internal glue shared between the app/*.cpp translation units and app_serve.cpp.
// The App class interface stays in agent/include/agent/app.hpp; everything here
// is implementation-private.

#include "agent/app.hpp"
#include "minijson.hpp"
#include <cstdint>
#include <mutex>
#include <string>

namespace agent {

// ---- headless NDJSON (--serve) --------------------------------------------
// Defined in app_theme.cpp; shared with app_serve.cpp (headless NDJSON protocol).
extern std::mutex g_serveOutMu;
void serveEmit(mini::Value const& v);
mini::Value serveEvent(char const* type);
void serveEmitCommands();

// Shared theme accessors and small helpers (also defined in app_theme.cpp).
// Each app/*.cpp unit does `using namespace app_detail;` inside namespace agent.
namespace app_detail {
void applyTheme(std::string const& name, ThemeOverride const& ov);
tui::Color cGold();
tui::Color cInfo();
tui::Color cBgBase();
tui::Color cBgRaised();
tui::Color cBgPrompt();
tui::Color cBorder();
tui::Color cAgent();
tui::Color cTextBase();
tui::Color cTextMuted();
tui::Style stUser();
tui::Style stAssistant();
tui::Style stReasoning();
tui::Style stTool();
tui::Style stToolResult();
tui::Style stError();
tui::Style stHeader();
tui::Style stHeaderDim();
tui::Style stPrompt();
tui::Style stInputText();
tui::Style stCursor();
tui::Style stDim();
tui::Style stRule();
tui::Style stBarBase();
tui::Style stBarAccent();
tui::Style stBarBusy();
tui::Style stCard();
tui::Style stCardDim();
tui::Style stPromptCard();
tui::Style stPromptDim();
tui::Style stRailCard();
tui::Style stRailPrompt();
tui::Style stRailBase();
tui::MdTheme mdTheme();
void enableModes(tui::Capabilities const& c, bool mouseOn);
std::string excerpt(std::string const& s, size_t max);
std::string truncCols(std::string const& s, int maxCols);
std::string fmtClock(int64_t ms);
tui::Style trajStyleOf(agent::TrajKind k);
std::string loadRulesText(std::string const& path);
std::string trimStr(std::string const& s);
int widthOf(std::string const& s);
std::string clipToWidth(std::string const& s, int maxW);
std::string lowerAscii(std::string const& s);

struct CmdDef {
  char const* name;      // command name after '/'
  char const* desc;      // palette description
  char const* key;       // shortcut hint ("" when none)
  bool needsArg;         // requires a parameter (palette fills the input line)
};
extern CmdDef const kCommands[];
inline constexpr size_t kCommandCount = 24;
int displayWidth(std::string const& s);
std::string trimDisplay(std::string s, int max);
}  // namespace app_detail

}  // namespace agent
