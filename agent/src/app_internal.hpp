#pragma once
#include "minijson.hpp"

namespace agent {

// Defined in app.cpp; shared with app_serve.cpp (headless NDJSON protocol).
void serveEmit(mini::Value const& v);
mini::Value serveEvent(char const* type);
void serveEmitCommands();

}  // namespace agent
