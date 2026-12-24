#pragma once
#include "minijson.hpp"

namespace agent {

// Defined in app.cpp; shared with app_serve.cpp (headless NDJSON protocol).
void serveEmit(mini::Value const& v);
mini::Value serveEvent(char const* type);
void serveEmitCommands();
// Bounded outbound queue + writer thread used while serve mode runs. Events
// are queued (backpressure: producers wait when the queue is full) instead of
// writing to stdout on the producer's thread.
void serveOutStart();
void serveOutStop();
// Per-command request correlation: echoes the command's "req" value on every
// event emitted synchronously while handling that command.
void serveBeginRequest(mini::Value const& cmd);
void serveEndRequest();

}  // namespace agent
