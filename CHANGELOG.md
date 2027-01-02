# Changelog

All notable changes to Ember are recorded here. The version in `VERSION` is the
single source of truth; release packages are cut from that number. Entries for
0.8.0 and later are backfilled from the packaged release notes and git history;
builds before 0.8.0 shipped no per-version notes.

## Unreleased

### 0.18.0 — /tasks background task workbench

The background runner already had process-tree cleanup, session ownership and
auto-continue, but the TUI gave no way to see running tasks or their output:

- New `/tasks` page (`Ctrl+B`, also a header tab): `Table` of task ID, command,
  state (`● running` / `✓ done` / `✘ killed` / `⏱ timeout`) and buffered bytes;
  `↑↓` select, `Enter` output detail (rounded pane + scrollbar, `esc` back),
  `k` kill, `r` refresh, wheel and mouse hit zones throughout.
- Main-page footer shows a clickable `⚙ running/total bg` badge while tasks
  exist; clicking it opens `/tasks`.
- Added read-only `BackgroundRunner::peek(id, maxChars)` and `runningCount()`;
  `list()` now includes `killed` / `manual_kill`. `peek()` never advances the
  model's `consumed` cursor, so UI inspection cannot steal output from the
  agent.
- Fixed idle redraw: background state changes deliver no UI event, so the
  `/tasks` view and footer badge stayed stale until a keypress. A cheap
  `backgroundFingerprint()` is now compared on each idle tick and wakes
  `render()` automatically when a task starts, emits output, ends, or dies.

`test_background` 57/57 (new read-only peek + count checks), `test_controls`
117/117, 22 core suites + settings 20/20 + HUD/mouse 13/13 + auto mode 13/13
+ tasks pty 9/9 green.

### 0.17.0 — Signal Workbench: unified TUI design + palette quantization fix

Applied the 0.16.0 widget library to Ember's own interface, turning separate
full-screen pages into one navigable workbench:

- **Universal page tabs**: every full-screen page shows a clickable tab strip
  (`sessions | trajectory | usage | metrics | settings`) with the active tab
  underlined on the header rule. Clicking a tab switches pages directly;
  clicking the active tab returns to the conversation. Close hit zones now
  start below the header so they no longer swallow tab clicks.
- **Toast notifications**: `setStatus` feeds a level-aware toast (success /
  warn / error / info) that floats over the top-right of the transcript and
  auto-expires after 3.2s; hover tooltips show clickable control hints.
- **Dashboard pages**: `/metrics` uses flex-laid-out KPI cards (speed, tokens,
  tools) with meaningful progress bars, a peak-scaled 20s sparkline with time
  axis, and an aligned detail table; `/usage` adds cost/cache progress bars
  and a four-row detail table (clamped labels, no left-edge clipping).
- **Sessions & trajectory**: resizable `SplitPane` divider with mouse drag
  and a preview scrollbar; trajectory filters rendered with `Tabs` and a
  rounded detail viewer with scrollbar.
- **Transition polish**: brand-gradient scanline + smooth top progress bar
  during page reveals.
- **Renderer fixes found by visual inspection**: `Renderer::rgbTo256` and
  `nearestAnsi16` keyed their 32768-entry memo tables with 8-bit `r()` instead
  of 5-bit `r5()`, overflowing `uint16_t` and indexing past the array — this
  caused arbitrary palette entries (black/white text and bars) on 256-color
  terminals. Fixed both keys and widened the neutral-gray threshold to ±12.
  `drawProgressSmooth` painted block glyphs with the contrasting foreground
  instead of the fill color, turning bars black; fixed to use `fill`.

`test_controls` 117/117 (added color quantization + progress bar checks),
22 core suites + settings 20/20 + HUD/mouse 13/13 + auto mode 13/13 green.

### 0.16.0 — TUI library: layout engine + composable controls

Upgraded the dependency-free `tui` library with a layout solver and a set of
composable widgets built on the existing `Screen`/`Style`/`Event` model:

- **Layout** (`tui/layout.hpp`, `layout.cpp`): `inset`, `center`, `flex`
  (basis + weight + soft min/max that never overflows the parent), and
  `SplitPane` (draggable divider, Ctrl+arrow resize, `first`/`second`/`divider`).
- **Controls** (`tui/controls.hpp`, `controls.cpp`): `ScrollView` (keyboard,
  wheel, draggable scrollbar, follow-bottom, `ensureVisible`), `Tabs`
  (arrow/number/mouse), `Table` (aligned UTF-8 columns, header, row selection,
  ellipsis, scrollbar), `Toggle`/`Checkbox`/`RadioGroup`, `Toast` (auto-expiring
  notification bar), and `FocusRing` (Tab/BackTab + spatial arrow navigation).
- `Rect` gained `operator==`/`!=`; `tui.hpp` exports both new headers.
- `examples/controls_demo.cpp` exercises every new control interactively;
  `tests/test_controls.cpp` adds 110 checks. All CMake / build.ps1 /
  build-linux.sh source lists updated. Existing Ember UI untouched (zero
  behavior regression: 22 unit suites + pty regressions all green).

### 0.15.1 — restructure App sources by responsibility

Pure structural refactor, no behavior change. `agent/src/app.cpp` (5,625 lines)
was split into thin `app.cpp` (`App::run`) plus 11 focused translation units
under `agent/src/app/`:

- `app_theme.cpp` — palettes/themes, shared internal helpers, command table
- `app_session.cpp` — init, session persistence, ask, workspaces, session panels
- `app_subagent.cpp` — delegation / parallel subagents
- `app_plugins.cpp` — plugin loading and `/plugin` commands
- `app_view.cpp` — layout tags, logo, signal rail, conversation blocks
- `app_turn.cpp` — tool execution, mode resolution, turn worker, event drain
- `app_command.cpp` — slash commands, help, completions, provider/model config
- `app_input.cpp` — keyboard/mouse dispatch, page transitions, modal, palette
- `app_panels.cpp` — settings, provider, trajectory panels
- `app_render.cpp` — main render + sessions/usage/metrics views
- `app_serve.cpp` — headless NDJSON protocol (moved from `agent/src/`)

Shared internal symbols are declared in `agent/src/app_internal.hpp`
(`app_detail`); all 93 `App` methods verified intact against the pre-split
file. CMakeLists.txt, build.ps1 and build-linux.sh updated with a single
`APP_SOURCES` / `$app_srcs` / `APP_SRCS` list. Largest unit: 918 lines (was 5,625).

### 0.15.0 — full agent-loop upgrade (state machine, tiered context, safe retries)

Studied the real loop implementations of Claude Agent SDK, OpenAI Codex
(`turn.rs` + official agent-loop article) and OpenCode (`session/prompt.ts`,
`processor.ts`, `compaction.ts`, `retry.ts`) before changing Ember's loop.
The loop skeleton was already aligned; the gaps were all in the engineering
state around it.

- **Explicit loop state & outcome vocabulary** (`agent/include/agent/loop.hpp`):
  `TurnState` + `ContinueReason` replace loose local counters; `TurnOutcome`
  (`Completed / Incomplete / Cancelled / ApiError / LoopStopped`) is surfaced
  in serve `turn_end.outcome` and the TUI error line instead of a bare `rc`.
- **Tiered context governance**: `pruneOldToolResults()` clears bulky old tool
  outputs (keeping a short head excerpt, protecting the recent window and the
  original user request) with zero model calls, *before* falling back to LLM
  compaction. Verified live on a low-budget long-output run: two prunes freed
  ~1537 tokens with zero compaction calls.
- **Safe retry boundary**: `Client::chat` reports `emittedPartial`; transient
  failures after any visible delta/reasoning/tool_call are never retried
  (avoids duplicated output and repeated tool execution). Deterministic quota
  429 (`insufficient_quota`, billing/credit/spend limit) is no longer retried,
  while transient rate-limit 429 is.
- **Conservative no-progress detection**: `ProgressLedger` fingerprints tool
  results (whitespace-normalized, digits preserved) to catch wider doom loops
  than identical-call repetition: one strategy-change nudge quoting the
  model's last words, then an honest `rc=-4` after 3 stateless rounds.
- **First output-cap escalation**: on the first `finish_reason=length` with a
  known `max_tokens`, raise it once for the next request before falling back
  to continuation prompts.
- Tests: `test_loop` 64/64 (new HTTP-level 429 / partial-stream / tiered-prune
  cases), `test_loopstate` 48/48, core sweep + pty regressions all green.

### 0.14.1 — large-project loop fixes (found by real multi-module run)

A real 44-minute, 545-tool-call run on spark-x2.6-4b (building a 6-module
Python project with 25 unit tests) exposed two loop reliability bugs:

- **Text-only nudge loop**: after writing 6 modules and spotting a bug in
  `parser.py`, the model got stuck repeating "let me fix it" as plain text
  (2/2 nudges) without issuing any tool call. Nudges now quote the model's
  own last sentence, demand ONE concrete tool call (or an explicit
  INCOMPLETE finish), and escalate to an honest-report instruction on the
  second pass. Before: 26 tool calls then stuck. After: 282 tool calls and
  the full project skeleton (8 modules, 6 samples, 8 HTML pages, 25 tests).
- **Fake success on text-only cap**: exhausting text-only continuations
  still returned `rc=0 completed` when `finish` was never called. Now
  returns `-4` with an explicit "no final answer was produced" note,
  matching the empty-response path. `test_loop` case G updated accordingly.

Also confirmed the honest `rc=-4` ending and session-resume iteration on
the same project (errors 19 -> 7 in pass 2).

### 0.14.0 — auto mode: scenario prompts × direction prompts

- **`/mode auto`** picks a scenario per turn from the user's message plus weak
  workspace signals, and composes the existing scenario prompt
  (`modeInstructions`) and tool allowlist for that turn. Tool gating only
  tightens on an *explicit* textual match for a restrictive scenario; an
  ambiguous message keeps the full tool set so a misclassification can never
  block real work. Each auto turn shows one dim line
  `↳ auto → coder + build (代码任务)` so the choice is visible and overridable.
- **`/direction auto|explore|plan|build|review|deliver`** adds an orthogonal,
  short 1-2 sentence direction prompt on top of any scenario (manual or auto):
  gather evidence, plan before acting, build + verify, review without fixing,
  or deliver a finished artifact. `auto` infers the direction from the request;
  "先别做/不要改/只分析" holds execution regardless of build verbs.
- Both settings are persisted in `settings.json` (`mode`, `direction`) and
  editable in the settings page; `/mode` and `/direction` support Tab/↑↓
  completion and Chinese aliases (自动/探索/规划/构建/审查/交付).
- Fixed a command-completion ambiguity exposed by `/mode`: an exact command
  name now wins over a longer prefix-sharing command, and `/mode` /
  `/direction` no longer force an argument on bare queries (previously
  `/mode` + Enter completed to `/model ` and swallowed the next input as a
  model name).
- New `agent/include/agent/automode.hpp` (zero extra model calls, local
  deterministic detection) and `tests/test_automode.cpp` (62 checks);
  `test_tools` / `test_inputflow` updated for the new mode. pty acceptance
  13/13 (real model turns + persistence + manual override), settings 20/20,
  HUD/mouse regression 13/13, all core unit suites green.

### 0.13.5 — settings page actually editable (keyboard save + full mouse)

- **Ctrl+S inside the settings page saved nothing**: the global "open
  settings" shortcut ran before the page's own handler, so Ctrl+S re-opened
  the page and silently discarded every unsaved edit. The page handler now
  wins; Ctrl+S writes `settings.json` again. Found by a pty-driven end-to-end
  run (edits stuck in the UI, file untouched).
- Mouse support for the settings page (page previously ignored clicks):
  `Form::render` now records each field row's absolute rect; the app
  registers one hit zone per row, so clicking selects and acts — toggles
  flip, text/secret/int fields start inline editing. The hint bar's
  "Ctrl+S save" span is itself a click target; the rest of the bar closes.
  The wheel scrolls the field list (`Form::scroll`, selection clamps into
  view).
- Visible save feedback: the page has no transcript status bar, so a bare
  Ctrl+S gave zero reply. The hint bar now flashes "✓ settings saved"
  (or the failure reason) for ~3 s.
- `Form` API for the above: `rowRects()`, `setSelected()`,
  `activateSelected()`, `clickRow()`, `scroll()`. Widest label keeps a blank
  column before its value (values no longer touch the label).
- Settings group headers are located by field tag instead of hard-coded
  offsets that silently went stale as fields were added (mode/thinking/
  budget had fallen under the wrong headers).
- `test_form` extended to 44 checks (mouse API, scroll clamping, rect
  recording); pty acceptance: 20/20 settings checks + 13/13 HUD/mouse
  regression.

### Plugins (A-track, milestone 1)

- Transport extracted to `RpcProcess` (`agent/include/agent/rpc.hpp` +
  `agent/src/rpc.cpp`): spawn/teardown, line-framed JSON-RPC 2.0, request
  correlation and fire-and-forget notifications, shared by native plugins,
  MCP stdio servers and future delegate agents. `PluginProcess` now extends it.
- Tool override protocol: `tools/list` entries may carry `target` (a
  registered tool to patch) and `replace` (true also moves the implementation
  to the plugin). Metadata-only overrides re-skin description/parameters;
  unknown targets are skipped, never created. New
  `ToolRegistry::override(name, patch)`. Native plugins only — MCP tools
  keep their `<server>_` prefix isolation.
- Lifecycle hooks: plugins advertise `tool.before` / `tool.after` via
  `hooks/list` (3 s budget at startup; a plugin that does not speak the
  extension costs nothing but its error reply). Every dispatch through
  `App::execTool` — main turns and sub-agents — emits `events/emit`
  notifications with `{tool, arguments, ok, duration_ms, result(capped 2 KB)}`.
- Skill bundles: the initialize result may advertise `skills`
  (`[{name, content}]`, markdown); they are injected into the system prompt
  at turn start via `pluginSkillsText`, capped at 8 KB.
- `test_plugins` extended (overrides incl. unknown-target skip, hook fan-out
  against a live child, skill extraction/rendering); `examples/plugin_echo`
  grew env-switched modes (`ECHO_PLUGIN_OVERRIDE/HOOKS/SKILLS/LOG`) so one
  helper covers the plain and extension protocols.

### Plugins (A-track, milestone 2)

- `AppConfig.plugins` (settings `plugins` array + settings-UI field) holds
  plugin sources — a local dir or `git:<url>`, cloned once into
  `defaultManagedPluginsDir()` via the system git. Directories may carry a
  `plugin.json` manifest (`name`, `version`, `entry` single-or-list, extra
  `skills`); without one every plugin-capable executable is scanned (legacy
  behavior, now via `loadPluginDir`).
- New `/plugin list|add DIR|git:URL|remove N|reload`. Unloading reverts
  overrides and removes added tools (new `ToolRegistry::revert`/`remove`;
  nested overrides stack per tool) so a reload cannot leave patched builtins
  behind. `--plugins DIR` keeps working.
- `test_plugins` +2 blocks (manifest incl. the missing-entry error,
  revert/remove machinery), `test_settings` +1 key roundtrip.

### Interface

- The TUI is re-skinned to opencode 2.x's terminal language: a flat,
  transparent canvas (the terminal's own background shows through; only the
  prompt and turn cards paint one) with no header bar or frame, the
  `┃`-railed prompt card pinned to the bottom (the home screen centers a
  75-column prompt under the two-tone wordmark), the
  `Build · model provider [think:x] ctx N` metadata row, the `╹▀▀` bottom cap
  and a footer carrying the working directory (or transient status) on the
  left and the build tag on the right. User turns render as raised cards with
  the same rail. Full-screen pages (sessions, usage, trajectory, settings,
  command palette) no longer paint a status-bar slab either: their hint row is
  transparent like the rest of the canvas.
- Theme names: `opencode` (the new default look) and `opencode-light`, with
  `dark`/`light` kept as aliases so existing settings files keep working; the
  old light palette moved to `daylight`.

### Documentation

- `CHANGELOG.md` backfilled for 0.8.0–0.10.1 from the packaged release notes
  and git history (the per-version notes used to live only in
  `releases/*/README.txt`; builds before 0.8.0 shipped none).
- The packaged README template now documents the 0.11.0 networking semantics,
  `/net doctor`, `Esc`-cancellation and `api_key_env`.

## 0.11.0

### Networking

- One transport layer (`agent/src/http.cpp`) now backs every request, with
  explicit connect / idle / total timeouts instead of a single 120s cap.
- Fixed two WinHTTP defects: the query string was dropped from request URLs, and
  a failed `WinHttpReadData` was silently treated as a complete response.
- Redirects are followed manually (max 5, method-preserving 307/308), `gzip` /
  `deflate` bodies are decompressed, and short `Content-Length` reads surface as
  `NetError::Truncated` rather than a half answer.
- POSIX path: `curl_global_init` once, handle reuse per thread, `CURLOPT_NOSIGNAL`,
  `ACCEPT_ENCODING`, low-speed aborts and `CURLE_*` mapped to `NetError`.
- Real cancellation: `ChatOptions::cancel` aborts the socket; `Esc` / a second
  `Ctrl+C` during a turn, or `{"type":"cancel"}` in `--serve`, stops the request
  and returns `-3`.
- HTTP 4xx/5xx now print up to 2 KB of the server error body.
- `RetryPolicy` (`agent/include/agent/retry.hpp`) centralises chat/tool retry
  counts and backoff; `/net doctor` diagnoses endpoint, proxy and transport
  layer in one command.
- SSE parsing moved to `agent/include/agent/sse.hpp` + `agent/src/sse.cpp`
  (CRLF, multi-line data, comments, 1 MiB line guard).

### Structure

- First `app.cpp` split: the `--serve` NDJSON protocol and its status/notice
  emitters moved to `agent/src/app_serve.cpp` (4770 → 4364 lines in `app.cpp`),
  with shared declarations in `agent/src/app_internal.hpp`.

### Configuration

- `settings.json` writes are atomic (temp file + rename).
- Schema v2: `"schema_version": 2` is written and keys added by newer builds are
  preserved instead of being dropped on save.

### Compatibility and engineering

- README no longer claims macOS support that has no build script or CI job.
- GitHub Actions CI builds and tests Linux (gcc) and Windows (mingw-w64).
- `build.ps1`, `build-linux.sh` and the CMake targets know about the new
  translation units.

### Tests

- 26 suites pass on Windows. New: `test_sse` (34 checks), `test_http`
  (17 checks, Windows skips the loopback timeout case documented in the test),
  `test_retry` (13 checks); `test_settings` gained unknown-key preservation
  coverage (56 checks).

## 0.10.1

### Fixed

- SGR mouse decoding subtracted 32 from every button code (bit 32 means
  "drag", not the base offset), so left clicks decoded as scroll-up and the
  wheel was dead; the Windows console encoder added 32 to all events. Encoding
  and decoding now share one bit definition (`test_core` +4 checks).
- Windows `shell_exec`/`verify` stopped reading the pipe at `max_chars`, leaving
  the child blocked on a 4 KB buffer — the command finished but was reported as
  `timed_out`. Truncation now keeps draining and appends `\n...[truncated]`.
- POSIX `runCommandCaptured` never read its `timeout_ms`; rewritten as
  fork/dup2/execl with a poll deadline, SIGKILL on timeout and
  `WEXITSTATUS` exit codes.
- POSIX: background tasks drain the pipe after reaping the child (output was
  dropped) and kill by pid instead of `kill(-1)`; the plugins handshake no
  longer calls `stop()` while holding its own lock (deadlock) and reads
  non-blocking; `shell_exec` interprets `pclose`'s wait status via
  `WEXITSTATUS`; session and cache directories share one XDG/AppData resolver;
  the TUI paints a frame before the event loop.
- `test_alltools`' MiniServer accepted connections without socket timeouts and
  could hang `join()` forever; 2 s `SO_RCVTIMEO`/`SO_SNDTIMEO` added.

### Added and changed

- `/think` accepts `max`, DeepSeek V4's name for its strongest tier; ten
  hand-copied tier lists (CLI help, settings hints, packaged README, desktop
  selector) were aligned — the desktop `THINK_LEVELS` could not select `max`
  at all.
- License moved from a claimed-but-missing MIT to **AGPL-3.0-only**; both
  packages carry `LICENSE` (`pack.ps1` fails hard when it is missing),
  `build-linux.sh` sources `verify.sh` / `README-linux.txt` from
  `tools/package/templates`, and `.sh` files are pinned to LF.
- Release packaging switched to in-tree `releases/` archives alongside the
  GitHub Release assets.
- CMake: `test_desktop` / `test_inputflow` moved into the `agent_core` branch
  (with `EMBER_VERSION` for the latter), and `agent_core`'s winhttp / ws2_32 /
  UIA / OLE / curl links became `PUBLIC` so test executables inherit them.

## 0.10.0

### Added

- `VERSION` single source of truth, injected into the binary by every build
  path; `agent --version` prints it and the TUI shows `v<version> <cols>x<rows>`.
- MCP client: `mcp_servers` in `settings.json` attaches stdio MCP servers,
  tools register under a `<server>_` prefix, `/mcp` shows connection state.
- Multiple providers with model groups: `providers` define endpoints, `groups`
  bind models to them; `/model <name|#>` switches the model together with its
  base URL and key.
- Thinking strength: `/think auto|none|minimal|low|medium|high`, adapted
  per provider via `thinking_style` (effort / thinking / enable_thinking /
  chat_template_kwargs).
- Workspaces: `/ws list|use N|add PATH|rm N|on|off`; with `workspace_guard`
  on, out-of-workspace tool access asks for approval first.
- Run modes: `/mode standard|minimal|ptc|creator`; `ptc` mode exposes
  `run_code` for multi-step tool programs, `creator` does runtime self-checks.
- Tools: `rag_index`/`rag_search`, `todowrite`, `remember`/`recall`,
  `verify`, `git_status`/`git_diff`/`git_log`/`git_commit`,
  `subagent`/`subagent_parallel`, `file_list`, `ask_user`.
- `--serve`: headless NDJSON protocol for the desktop shell and scripts,
  sharing the terminal's command implementations with `notice` receipts.
- `desktop/`: Tauri 2 + React 19 + TypeScript shell that runs
  `agent --serve` as a sidecar; the design system lives in
  `FRONTEND_DESIGN.md`.

## 0.9.1

- `/model` (or `/models`) fetches the model list from the endpoint's
  `/models` API; `/model <name|#>` switches directly, failures say why.
- Fixed: busy indicators froze without input — the frame loop now renders
  unconditionally at 60 fps (empty output when nothing changed).
- Fixed: scrolling (PgUp/PgDn/End/wheel) triggered a full-window repaint,
  which ends the lingering stale-row / character-overlap problems; streaming
  shrink also clears leftover lines.

## 0.9.0

- Theme system: `/theme dark|light|terminal|nord|gruvbox|dracula|solarized`,
  also selectable in settings; `theme_colors` in `settings.json` overrides the
  palette for nord/gruvbox/dracula/solarized.
- Fixed: ghost characters from the previous frame when scrolling back or
  shrinking streaming output.

## 0.8.0

- Fixed: over-long status-bar text crashed the program (`/sessions` triggered
  it); uncaught exceptions no longer exit — the terminal is restored and
  `agent_crash.log` written.
- Fixed: `--session` persistence was throttled to 30 s, losing the last turns
  on quick exit; `/save`, `/clear`, `/new`, session switches and exit now
  force an immediate save.
- Added: command palette (Ctrl+P), `/` prefix suggestions (↑↓/Tab/Enter),
  `/save`; `/help` and `--help` list the command ↔ CLI flag mapping.
- Added: `/model` and `/json` are safely refused while a request is running.
- Worker / background thread exceptions surface as error events instead of
  crashing the process.

## 0.7.0 and earlier

No per-version notes were packaged for 0.6.0–0.7.1; the READMEs bundled with
those builds were stale template copies, so their history is not recoverable.
The feature set of that era (TUI chat over OpenAI-compatible endpoints, shell /
file / web tools, trajectory log, stdio JSON-RPC plugins, multi-session, first
themes) is visible in the surviving package READMEs.
