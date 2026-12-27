# Ember 提示词资产（0.11.3 起：按模式装配）

依据 FrontierHarness Eval v1.1 榜单前列 6 家的系统提示词源码分析（见 `/workspace/frontierharness-prompts-v1.1.md`）重写。不再按题目难度分档，改为**静态前缀 + 条件片段 + 模式片段**，并在会话内锁定 system 字节以复用 prompt cache。

## 真源文件

| 文件 | 角色 | 大小 |
|---|---|---|
| `ember_static.md` | **静态前缀**：身份、harness 通道规则、沟通与反废话、安全与用户工作保护 | 2093 B |
| `ember_coding.md` | **条件片段**：编码判断（先读再改、匹配周围风格、依赖确认、最小改动、测试约定） | 805 B |
| `ember_interactive.md` | **interactive 模式片段**（默认）：小步可审、聚焦验证、真决策才问 | 911 B |
| `ember_unattended.md` | **unattended 模式片段**：KimiCode 式交付验收清单、阻塞与硬阻断处理、最终核对与临时文件清理 | 2067 B |
| `ember_minimal.md` | **minimal 模式**：独立短文本，不共享静态规则；强模型 + 清晰短任务 | 383 B |

装配结果：`interactive` 3813 B、`unattended` 4969 B、`minimal` 383 B。工具 schema 不进正文；长度截断、空响应、跨轮重复、最后一步、压缩熔断都由 0.11.2+ 引擎负责，提示词不重复流程条款；无预算/截止时间/评分词汇。

## 生效方式

优先级（高 → 低）：

1. `--system TEXT` / `AGENT_SYSTEM_PROMPT` / settings `system_prompt` 非空 → **整段替换**内置提示词。
2. 否则按 `prompt_profile` 选择内置装配：`--prompt-profile interactive|unattended|minimal` / `AGENT_PROMPT_PROFILE` / settings `prompt_profile`（默认 `interactive`，未知值回退 `interactive`）。
3. 之后统一追加 `rules_path`（AGENTS.md）→ 插件 skills → `modeInstructions`（`--mode` 的工具预设说明）→ `workspaceNote()`。

**会话 snapshot**：0.11.3 在 App 内缓存一次装配好的 system 文本，同会话逐轮发送完全一致字节；只有 `prompt_profile`、`system_prompt`、`rules_path`、`mode`、活动工作区或插件数量变化时才重建。压缩调用也复用同一份文本。

## 从 md 到二进制

```bash
python3 /workspace/prompts/build_prompts.py   # 生成 agent/include/agent/prompts.hpp + agent/src/prompts.cpp
# 在构建容器 ebuild 中 ninja -C build-0112 agent，产出 /workspace/ember-0.11.3-linux-x64
```

## 历史版本

- 0.15.1 三档（`minimal/balanced/expert`，按题目难度注入）已归档到 `archive/*_0.15.1.md`，`task_difficulty.json` 随难度分档退役。
- 0.13–0.15.0 的旧稿见 `archive/`；`ember_system_v1.md` / `v2.md` / `realproject_v1.md` 为早期评测调优产物，保留对照。
- 依据与轨迹证据见 `DESIGN_TIERS.md`、`CHANGELOG.md`、`research/PROMPTS_RESEARCH.md`。
