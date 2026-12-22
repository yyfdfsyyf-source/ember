Ember @VERSION@ - 文本优先 CLI Agent(内测版)
============================================

Ember 是一个运行在终端里的命令行 AI 智能体:TUI 界面、OpenAI
兼容 / Ollama 后端、集成了 shell、文件、代码搜索、网页、浏览器、
后台任务、用量与成本统计等功能。本包为内测版,单文件便携,无需安装。

@VERSION@ 更新(相对 0.10.1)
------------------------------------------------------------
- 新增:网络层统一。所有 HTTP 请求走同一套传输层:连接超时 10 秒、
  空闲超时 60 秒(60 秒收不到一个字节即断)、总时限 600 秒。重定向手动
  跟随(最多 5 次,301/302/303 转为 GET,307/308 保持原方法),gzip /
  deflate 自动解压,响应短读会明确报"截断"而不是半截答案。HTTP
  4xx/5xx 会显示服务端错误正文(最多 2 KB)。
- 新增:真实取消。回合进行中按 Esc(或再按一次 Ctrl+C)直接断开请求,
  不再只是把流藏起来;--serve 客户端发 {"type":"cancel"} 同样生效。
- 新增:/net doctor 网络体检。对当前端点(base_url + /models)做一次
  健康检查,打印解析后的 URL、key 来源、代理变量、延迟;失败时指出
  卡在哪一层(DNS / 连接 / TLS / 代理 / 超时 / 协议)。
- 修复:Windows WinHTTP 两处缺陷——请求 URL 上的查询串被丢弃、读数据
  失败被当成正常结束。
- 新增:api_key_env。settings.json 里可写 "api_key_env": "环境变量名",
  密钥只在启动时从环境变量读入内存,不落盘;与明文 "api_key" 同时
  存在时 api_key_env 优先。
- 配置:settings.json 改为原子写入(临时文件+改名),并带
  "schema_version": 2;新版本新增的配置项在旧版本保存后不再丢失。
- 结构与测试:SSE 解析、--serve 协议拆分为独立编译单元;新增
  test_sse / test_http / test_retry 三个测试套件,Windows 26 套全过。

一、启动
------------------------------------------------------------
建议在 Windows Terminal / ConEmu 等现代终端中运行(需要真实终端,
不支持在资源管理器中双击直接交互):

    agent.exe --trace traj.jsonl

参数说明(均为可选,环境变量同样有效,CLI 优先于环境变量):
    --base-url URL     API 地址,如 https://api.deepseek.com/v1
    --model NAME       模型名,如 deepseek-v4-flash
    --api-key KEY      API 密钥
    --system TEXT      系统提示词
    --session PATH     单一会话文件(JSON,重启同文件可续聊;界面内 /save)
    --sessions DIR     多会话目录(每会话一个文件;/sessions 列表切换)
    --trace PATH       事件轨迹(traj.jsonl,界面内 /trajectory 查看)
    --plugins DIR      插件目录(可执行文件,JSON-RPC over stdio)
    --config PATH      settings 文件(默认 settings.json;/settings 写回)
    --budget N         上下文预算 token 数(0 关闭,默认 6000)
    --tool-cap N       工具结果字节上限(0 = 不限,默认 4096)
    --no-prune         关闭发送前冗余工具输出裁剪
    --rules PATH       AGENTS.md / SKILL.md 规则文件(默认读工作目录)
    --mode NAME        运行模式 standard|minimal|ptc|creator
    --thinking NAME    思考强度 auto|none|minimal|low|medium|high|max
    --json             结构化 JSON 输出模式
    --no-shell         禁用 shell_exec 工具
    --token-summary    退出时打印 token 台账一行(基准用)
    -v, --version      打印版本号并退出

环境变量:AGENT_BASE_URL / AGENT_MODEL / AGENT_API_KEY /
OPENAI_API_KEY / AGENT_SYSTEM_PROMPT / AGENT_SESSION / AGENT_SESSIONS /
AGENT_TRACE / AGENT_PLUGINS / AGENT_MODE / AGENT_THINKING

命令 <-> CLI 参数 对照(界面内 /help 亦有):
    /sessions   <-> --sessions DIR / AGENT_SESSIONS
    /save       <-> --session FILE / AGENT_SESSION
    /model NAME <-> --model          /json <-> --json
    /mode NAME  <-> --mode NAME      /think NAME <-> --thinking NAME
    /trajectory <-> --trace(别名 /trace 即 CLI 名)
    /settings   <-> --config PATH

二、首次启动(重要)
------------------------------------------------------------
第一次运行会自动弹出"first-time setup"配置向导,请填写三项并保存:

    base url   API 端点,形如 https://xxx/v1
    api key    密钥(明文显示为 * )
    model      模型名,如 deepseek-v4-flash

按键:Enter 编辑选中项,Tab 移到下一项,Ctrl+S 保存并继续,Esc 跳过。
保存后写入同目录下的 settings.json,下次启动自动读取;跳过后可随时
用 /settings 补齐。settings.json 里的 "api_key" 可换成
"api_key_env": "环境变量名",让密钥只在内存里、不落盘(两者都在时
api_key_env 优先)。

三、基本用法
------------------------------------------------------------
直接输入文字并按 Enter 即可对话。模型可以使用内置工具,无需手动
调用,交给你想让它完成的任务即可。

常用命令(输入 / 后不带空格):
    /help        完整指引            /clear 清空对话
    /new         新会话              /compact 压缩上下文
    /json        切换 JSON 模式
    /model NAME  切换模型;/model(或 /models)拉取可用模型列表,
                 /model add|rm NAME 维护列表(服务商随分组自动切换)
    /theme NAME  切换主题 dark|light|terminal|nord|gruvbox|dracula|solarized
    /mode NAME   运行模式 standard|minimal|ptc|creator
    /think NAME  思考强度 auto|none|minimal|low|medium|high|max
    /mcp         MCP 服务器连接状态
    /ws          工作区:/ws list|use N|add PATH|rm N|on|off
    /provider    弹窗填写服务商(base_url / key / 模型)
    /settings    设置(价格 / 预算 / 工具开关,写入 settings.json)
    /usage       用量与成本环(快捷键 Ctrl+U)    /stats 一行统计
    /net doctor  网络体检:端点/代理/哪一层失败一次说清
    /plugin      插件源: /plugin list|add DIR|git:URL|remove N|reload
    /trajectory  事件轨迹(快捷键 Ctrl+T)
    /sessions    会话列表(快捷键 Ctrl+O,--sessions 目录模式)
    /save        立即保存会话到文件
    /copy        复制最近回答   /copy all 复制整场对话

快捷键:
    Ctrl+P  命令面板(输入过滤、↑↓/Tab 选择、Enter 执行)
    / + 前缀自动联想命令,↑↓ 选择,Tab / Enter 补全或执行
    Ctrl+T  轨迹       Ctrl+U  用量      Ctrl+O  会话
    Ctrl+G  下一个会话                  Ctrl+S  设置页保存
    Esc     关闭覆盖页 / 清空输入;回合进行中按下=取消当前请求
    PgUp/PgDn 或滚轮   滚动
    Ctrl+C  退出(请求进行中再按一次强制)

四、模型可用工具
------------------------------------------------------------
shell_exec、verify(构建+测试闭环)、file_read / file_write / edit /
patch / file_list / grep / glob、web_fetch / web_search、
rag_index / rag_search、git_status / git_diff / git_log / git_commit、
background_start / background_status / background_kill / background_list、
subagent / subagent_parallel、ask_user、todowrite、remember / recall、
run_code(一次提交多步工具调用)、browser_*(headless Chrome/Edge over CDP)、
desktop_*(Windows UI Automation)。

五、后台任务
------------------------------------------------------------
耗时命令交给后台执行,不阻塞对话,完成后会收到模型通知:
    "用 background_start 跑 <命令>,完成后在后台任务通知里报结果"
也可手动轮询:background_status <id> / background_kill <id> / background_list。

六、MCP 与本地插件
------------------------------------------------------------
MCP 服务器在 settings.json 里配置(stdio JSON-RPC 2.0,一行一帧):

    "mcp_servers": [
      { "name": "filesystem", "command": "npx",
        "args": ["-y", "@modelcontextprotocol/server-filesystem", "C:\\src"],
        "enabled": true }
    ]

它们的工具以 "<服务器名>_" 前缀注册,用 /mcp 查看连接状态与工具数。
本地插件(可执行文件,同样是 stdio JSON-RPC)用 --plugins DIR 加载,
插件通过 tools/list 自报工具。插件协议还支持三项扩展:tools/list 的
条目带 target/replace 可覆盖内置工具(元数据或连实现一起换)、
hooks/list 广告 tool.before/after 生命周期钩子、initialize 结果里的
skills 数组把 markdown 技能包注入系统提示词。

七、用量与成本
------------------------------------------------------------
/usage 页面有成本 / 预算圆环和缓存命中率圆环,底部状态栏显示迷你
统计。成本按 tokens x /settings 中配置的 $/M 单价估算,预算封顶值
也在 /settings 中设置。

八、常见问题
------------------------------------------------------------
- 想确认手上是哪个版本:agent.exe --version,或看欢迎卡片 / 输入框
  脚注右下角的 "v<版本> <列>x<行>"。
- 提示 no credentials / client invalid:检查 base url 与 api key,
  在 /settings 里修改后 Ctrl+S 保存(会被写入 settings.json)。
- 中文显示为乱码:结果字符串为 UTF-8 而 Windows 控制台为 GBK 时,
  仅显示受影响,不影响功能(Windows 11 新版终端一般自动处理)。
- 工具超时:默认 120 秒强制终止并向上报错,可让模型重试或拆分。
- 网络超时:连接 10 秒 / 空闲 60 秒 / 总时限 600 秒;端点连不上先跑
  /net doctor,它会告诉你是 DNS、连接、TLS、代理还是协议层的问题。
- 程序闪退或异常退出时,请把同目录的 agent_crash.log 一并反馈。
- 想重置"首次向导":删除运行目录下 .agent_first_run 后重启。

版本历史交由内测反馈集中收集。反馈请附 traj.jsonl 与复现步骤。

许可:AGPL-3.0-only(全文见同目录 LICENSE)。你可以自由运行、研究、修改和
分发本程序;但只要你分发改动后的版本,或者让他人通过网络使用它(包括
--serve 协议和桌面端),就必须按同一许可公开对应源码。