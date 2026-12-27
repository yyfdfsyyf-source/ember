#pragma once

#include <string>

namespace agent {

// Built-in system prompt profiles:
//   interactive (default) : human-in-the-loop collaboration
//   unattended            : explicit autonomous mode with verification checklist
//   minimal               : single short block for strong models and clear tasks
// An empty/unknown profile falls back to interactive.
// A non-empty caller-supplied systemPrompt replaces the composed built-in.
std::string composeEmberSystemPrompt(std::string const& profile);
bool isPromptProfile(std::string const& profile);
std::string const& defaultEmberSystemPrompt();

}  // namespace agent
