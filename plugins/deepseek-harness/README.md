# AgentRMC Bridge —— DeepSeek Harness 版

把 [AgentRMC](https://github.com/AgentRMC/Agentrmc) 桌宠接进 DeepSeek Harness（下称 DSH）。

这是 `plugins/agentrmc-bridge/`（ZCode / WorkBuddy / Qoder 版）的 DSH 移植：**效果一样，
接法完全不同**。原版靠宿主自己的 `hooks.json`——宿主在固定事件上 fork 一个 node 脚本；
DSH 没有那种 hooks，它的扩展单位是 **Cordis 插件**，事件是进程内的 Event。所以这份
实现是一个 Host 插件：监听事件 + 注册原生工具，走的还是同一个本机回环口
`127.0.0.1:45915`，**原生端一行不用改**。

| 能力 | 原版（hooks + MCP） | 本版（Host 插件） |
| --- | --- | --- |
| 等工具授权 | `PermissionRequest` hook → `agentrmc-notify.js permission` | 会话事件 `approval/asked` |
| 等选方案 | `PreToolUse` + `matcher:"AskUserQuestion"` | 会话事件 `tool/call` 且 `name=ask_user_question` |
| 一轮结束 | `Stop` hook（读 transcript 捞最终回复） | 监听 `agent/turn-stopping`（从 `agent/assistant-stream` 攒最终回复） |
| 新对话开始 | `UserPromptSubmit` hook | 监听 `agent/inbox/claimed` |
| 四个工具 | stdio MCP server（每宿主一份子进程） | 直接注册成 Host 原生工具（无子进程） |
| 模型使用指南 | 随包 `skills/agentrmc-pet/SKILL.md` | 同样的正文，`apply` 里注册进 skills 服务 |

> **为什么不挂 `approval/request` 和 `user-questions/request` 这两个瀑布事件**：
> DSH Web UI 的应答者本身就是这两个瀑布的监听器，它一旦作答就不再调 `next()`，
> 排在它后面的监听器永远轮不到——实测桌面端点完选方案，桌宠一声没响、`/notify`
> 一条没到。改成挂**持久会话事件**（`session/event` 是 emit，所有监听器都会跑，
> 与顺序无关）：`approval/asked` 是授权服务问人之前落的审计事件，
> `tool/call`（`ask_user_question`）是提问被记录时落的。这与原版用 `PreToolUse`
> 旁听、而不是去当应答者的思路是同一个。

提醒文案、`event` 类型、payload 字段（`title` / `message` / `speech` / `raise` /
`session_id` / `project` / `event_id` / `plugin_version`）、离线补投文件
`%APPDATA%\LIG\AgentRMCNative\pending-events.jsonl`——全部与原生端 `AgentBridge.h`
的契约一致，和别的宿主混着跑也不冲突。

## 文件

- `package.json` —— bundle 清单（`dsh.bundle.patch` 指到下面的 patch）；
- `cordis.patch.yml` —— 往当前 profile 插一行 `agentrmc-bridge`；**改配置就改这里**；
- `index.js` —— Host 插件：事件监听、四个工具、skill 注册；
- `lib/bridge.js` —— 本机回环口客户端（零依赖，含离线落盘与日志节流）；
- `lib/text.js` —— 把最终回复压成「念得完的一句话」；
- `skills/agentrmc-pet/SKILL.md` —— 模型使用指南（正文会在 `apply` 时注册成 runtime skill）；
- `locale/en.json`、`locale/zh.json` —— 插件管理页显示的标题与说明；
- `icon.svg` —— 插件页图标；
- `test/plugin.test.js` —— `node test/plugin.test.js`，19 个用例，零依赖。

本包**不 import 任何 `@deepseek-ai` 包**：装进哪个 profile 都能加载，也不会被
DSH 版本升级带走。

## 安装

前提：AgentRMC 正在运行（`curl --noproxy '*' http://127.0.0.1:45915/state` 有 JSON 就是活着）。

**让 Agent 装（推荐）**：把这一句发给正在干活的 Agent——

> 用 plugin_manager 的 install_bundle，把 `D:\githubrepos\Agentrmc\plugins\deepseek-harness`
> 这个本地 bundle 目录装进当前 profile。

**命令行**：`plugin_manager` 是 Agent 工具，没有 shell 入口时手工改 profile 也可以：

```powershell
# 1) 让 profile 把这个目录当本地包（link 不复制，改代码即改生效内容）
cd "$env:DSH_PROFILE_DIR"
pnpm add "link:D:\githubrepos\Agentrmc\plugins\deepseek-harness"
# 2) 把它列进 profile 的 bundle 列表：package.json 的 dsh.profile.bundles 追加一项
#    "@local/agentrmc-bridge"
```

装完**重启 DSH**（Host 插件换了 JavaScript 代际，热更新不保证）。重启后：

- 插件页能看到「AgentRMC 桌宠联动」，图标与说明来自 `locale/` 与 `icon.svg`；
- 工具列表里多出 `pet_notify` / `pet_speak` / `pet_state` / `pet_work_update`；
- skill 目录里多出 `agentrmc-pet`。

停用：`plugin_manager` 的 `set_bundle` 关掉，或 `remove_bundle` 移除。

**AgentRMC 的「系统」页会替你盯版本**：它扫 `~/.dsh/profiles/*/package.json` 的
`link:` 依赖得到盘上版本，从本插件发的通知里拿 `plugin_version` 得到「进程里真在跑
的版本」，两个数一起和安装包内置版本对账。它**不会替你升级**（升 bundle 要 pnpm
+ 重启 Host）：落后时只在事件行里提示你重新装一次。
装法在 AgentRMC「系统」页的「接入 Agent」弹窗里（新手引导的「联动插件」同一个）：
点「复制安装话术」，粘给 DSH 里的 Agent 即可；那一句里写的路径就是
`安装目录\plugins\deepseek-harness`。

> 本插件随 AgentRMC 安装包一起发到 `安装目录\plugins\deepseek-harness\`（源码形态，
> DSH 不需要 zip），所以别人机器上直接指这个目录安装即可。
>
> ⚠ **别把 profile 长期 link 在安装目录里**：`install_bundle` 装的是 `link:`
> 依赖，profile 记住的是那个路径；安装目录会被卸载/覆盖安装动到。要长期用就把
> 这个目录复制到自己的固定位置再装，例如
> `Copy-Item -Recurse 安装目录\plugins\deepseek-harness "$env:USERPROFILE\.dsh\bundles\"`。

## 配置

改 `cordis.patch.yml` 里那一行的 `config:`。**整块替换**：写哪个字段就覆盖哪个，
没写的走 `index.js` 的 `DEFAULTS`。

| 字段 | 默认 | 说明 |
| --- | --- | --- |
| `port` | `45915` | AgentBridge 端口；也可用环境变量 `AGENTRMC_PORT` |
| `agentName` | `DeepSeek Harness` | 气泡署名 / 语音里念的宿主名 |
| `raiseExe` | `DeepSeek Harness.exe` | 拉前台的进程映像名，原生端按名字精确找窗口 |
| `requestTimeoutMs` | `1500` | 单次 HTTP 超时；超时就落盘等补投 |
| `spoolDir` | 空 → `%APPDATA%\LIG\AgentRMCNative` | 离线补投目录（与原版同一个文件） |
| `notifyApproval` | `true` | 等工具授权时出声 + 拉前台 |
| `notifyQuestion` | `true` | 等选方案时出声 + 拉前台 |
| `notifyTurnStart` | `true` | 新对话开始时告诉原生端归档旧「待验收」 |
| `notifyStop` | `true` | 一轮结束念最终回复 |
| `notifyProgress` | `true` | 回合内活动回声：把「已开工 / 调用 X / 生成回复中 · 已运行时长」刷进已有卡（RMC 长思考轮不再只剩「静默 N 分」）；无卡不动、永不出声 |
| `speakFinalReply` | `true` | 念正文；`false` 时只念「做完了」 |
| `registerTools` | `true` | 注册四个 `pet_*` 工具 |
| `registerSkill` | `true` | 注册 `agentrmc-pet` skill |
| `dispatch` | `true` | 定向派发通道：轮询原生端取件 → `agent.followup()` 注入 → ack 回执 |
| `approvalInline` | `false` | 授权独占应答：prepend 抢在 GUI 转发器前 hold，RMC 聊天页允许/拒绝，桌面 GUI 授权卡不再弹 |
| `approvalHoldTimeoutMs` | `180000` | hold 授权的兜底时长；到点 `next()` 放行给桌面 GUI |
| `questionInline` | `false` | 提问独占应答：抢在 GUI 转发器前 hold，RMC 选完**当轮**回给工具调用（见下节） |
| `questionHoldTimeoutMs` | `180000` | hold 提问的兜底时长；到点 `next()` 放行给桌面 GUI，绝不挂死工具调用 |
| `newTask` | `true` | 宿主任务通道：轮询 `/task/pending`，建会话 / 列技能 / MCP 开关·测试·重启 / 列目录；推 `/task/catalog` |
| `taskReportMs` | `30000` | 任务目录兜底重推周期（事件驱动即时重推） |
| `dryRun` | `false` | 只打印将要发送的 payload，不真发（也可用 `AGENTRMC_DRY_RUN=1`） |

本包**没有导出 `Config`**，所以插件管理页不会给这几个字段生成表单（配置状态显示为
`absent`），改配置只能编辑 `cordis.patch.yml`。这是为了不 import `@deepseek-ai/schemastery`
换取「换 DSH 版本也照样能加载」——字段本身在 `normalizeConfig()` 里有类型兜底。

## 四个工具

与原版 MCP server 完全同语义（详见 `skills/agentrmc-pet/SKILL.md`）：

- `pet_notify` —— 阶段进度气泡（不出声）；
- `pet_speak` —— 气泡 + TTS 念一句；
- `pet_state` —— 查桌宠状态；
- `pet_work_update` —— `progress` / `blocked` / `ready` 写进「待我处理」；后两个会冒气泡 + 语音。

比原版多带一个 `agent_exe` 字段：原生端按进程映像名把工单归到 Worker 行，
`DeepSeek Harness` 不在它的已知宿主白名单里，靠产品名反查会挂空。

## 定向派发通道（2026-11-07 接线）

AgentRMC 待办卡可以把指令**定向派回某条会话**。DSH 这条线不走 UI 自动化也不走
CLI：原生端把派发排进队列（`GET /dispatch/pending?exe=…` 取件），本插件每 1.5s
轮询取件，按 `session_id` 从 `ctx.get('agents')` 拿活 Agent，手搓 UserMessage
（`source:{kind:'user'}`，与 ACP 桥同形，不 import 任何 @deepseek-ai 包）调
`agent.followup()` 注入，再 `POST /dispatch/ack` 回执。

- **回执语义**：`followup` 同步落 durable inbox，ack ok 就是「确实到了那条会话」
  的证明（原生端据此把工单转进行中）；守卫拒绝（会话不在活表等）走
  ack `ok:false` 带原因，原生端按派发失败上卡——证明不了目标就不发。
- **只认活会话**：`agents.get()` 没命中就拒绝注入（离线 resume 需要 composition，
  插件里不复制那套；会话没打开时原生端 60s 取件超时取消）。
- 这条通道只在会话里多一轮普通对话，气泡/语音提醒由既有的 turn-start / stop
  自动提醒照常完成，不需要插件额外做什么。

## 停止生成 / 插话（`control`，2026-11-20）

与派发是**两条队列**：派发＝新的一轮，这两件＝动正在跑的这一轮。原生端排件
（`GET /control/pending?exe=…` 每 1.2s 取），插件执行后 `POST /control/ack`：

- `action:"stop"` → `agent.cancel({ kind: 'user' })`。**与 DSH 自己的停止同一入口**
  （不带 `keepInbox`：排队里没开跑的一起收，不会出现「点了停止还在跑旧活」）。
- `action:"steer"` → `agent.steer({id, role:'user', content:[{type:'text',text}],
  source:{kind:'user'}})`，与 `followup` 同形，正文并进当前这一轮、不另起一轮。
  只在 `agent.status === 'running'` 时成立（DSH 自己的前置条件）；跑完了回
  `ok:false`「这一轮已经跑完了」，原生端把正文回填成草稿，不吞字。
- 会话不在活表、agents 服务不可达 → `ok:false` 带人话原因，原生端 10s 无回执也
  会兜底报「没取件 / 取了没回执」两种说法（别再混成一句）。
- 页面侧：聊天页输入框空着时发送键就是「停止」，有正文时发送＝插话。宿主报
  `running` 才切换，没报账时保持旧的普通派发行为。

## 活会话上报（`liveReport`，2026-11-20）

每 5s（首帧立刻发一次）`POST /live/sessions {exe, open:[会话id], running:[会话id]}`
——只报 id 与 `agent.status`，不碰会话内容。原生端拿它：

- 派发页/派发口：目标会话不在 `open` 里就提前拦下（「这条会话没在宿主里打开」），
  不再让插件守卫回一句人看不懂的「不在活表里」。
- 聊天页：`running` 里有它就切「停止/插话」。
- 账 15s 过期（宿主关了/插件没加载）：过期一律不做判断，退回旧行为。

## 宿主任务通道（`newTask`，2026-12-20）

参考 dsh-go 的「新建任务 / 选 MCP / 选技能」：原生端把活放队列，本插件每 1.5s
`GET /task/pending?exe=` 取件，在**进程内**调宿主服务执行后 `POST /task/ack`。
全程不碰 DSH 的窗口和前台焦点（桌面端语音「新建任务」原来靠界面自动化点按钮）。
四类任务：

| kind | 入参 | 做什么 | ack 带回 |
|---|---|---|---|
| `create` | `{cwd 或 workspaceId, agentPreset?, text?, model?}` | `sessionController.create()` 建会话（与 DSH 自己的「新建会话」同一条路）；有 `model` 先 `agent.model.select()`（不碰默认模型），有 `text` 再 `agent.followup()` 发首条消息 | `session_id` / `agent_preset` / `cwd` / `warning?` |
| `skills` | `{cwd?}` | `skills.list({cwd})` 按目录列技能（技能没有启停；用法是把 `/名字` 写进消息） | `skills:[{name,description,whenToUse,modelInvocable,userInvocable,source}]` |
| `mcp` | `{action:'enable'\|'disable'\|'probe'\|'restart', name}` | 开关走 `settings.mutate('mcp-manager', [{op:'set',path:['servers',name,'enabled'],value}], revision)`（**主机级**：对 DSH 里所有会话生效，立即生效）；测试/重启走 `mcpManager.probe/restart` | `enabled` / `probe:{ok,durationMs,toolNames,message}` / `restarted` |
| `browse` | `{path?, action?:'mkdir', parent?, name?}` | 宿主选择器是 browse 后端时走 `directoryPickerController.list`；桌面端实际组合的是 native 后端（只弹系统框，`list` 会报 `directory-picker/unavailable`，2026-12-20 手机截图实锤），这时插件用 Node `fs` 同进程列目录 / `mkdir`（同口径：只列目录、按名排序、`.` 开头算隐藏、单层 1000 条截断；另带 `drives` 盘符根列表） | `listing:{path,home,crumbs,entries,truncated,drives}` / `path` |

另：每 30s 与 `mcp-manager/status`、`settings/document-updated` 事件时把目录
`POST /task/catalog {exe, presets, mcp:[{name,state,toolCount,error,toggleable}], workspaces, capabilities:{create,mcpToggle,mcpProbe,skills,browse}}`
推给原生端（`STATE.dispatch.dshTask`）。MCP 列表合并两处：`mcpManager.list()`
的运行时状态 + Settings 里配置了但没起来/停着的（补成 `disabled`，也能开关）。
服务缺失（DSH 版本不匹配）时逐项降级并在 `capabilities` 里标出来（`browse` 恒可用——靠 fs 兜底）。

配置：`newTask`（默认 `true`）、`taskReportMs`（默认 30000）。


## 当轮应答（questionInline / approvalInline，2026-11-16）

**授权和提问是同一个病、同一副药**（`approval/request` 与 `user-questions/request`
都是转发给桌面 GUI 的瀑布，转发器都是普通 `ctx.on` 且轮到就不再 `next()`）：

- 提问默认（`questionInline: false`）时，RMC 选的答案只能走 steer 旁路：一条
  `source.kind='user-question-reply'` 的用户消息。对 **legacy 模式**的
  `ask_user_question`（桌面 profile 的默认）这条路救不了——工具调用正卡在
  `user-questions/request` 瀑布上等答案，而 inbox 里的用户消息要等下一步边界才被
  认领，于是答案只能「排队」成下一轮的一条消息。
- 授权即使 `approvalInline: true`，只要应答者排在转发器后面就永远轮不到：卡片
  照样弹（那是 `approval/asked` 会话事件推的，跟瀑布无关），点「允许」却因为
  插件没 hold 而找不到 waiter —— 真机表现就是**「点了没反应」**（2026-11-16 踩到）。

所以两处都用 `{ prepend: true }` 注册监听器（cordis `register()` 里 `prepend` 走
`unshift`，与注册先后无关），抢在转发器前面 hold 住请求；RMC 的决定一到就 resolve
瀑布 —— 答案/裁决**当轮**回给工具调用，桌面 GUI 的卡不弹也没有残留。踩坑记：这里
本来**不是** scope 问题（`dsh-scope` 的 `scopeTarget` 对未打 scope 标签的监听器
一律放行），只是顺序问题。

三道安全门（否则「独占」＝挂死）：

- **活性门**：hold 住之后只有 RMC 能答，所以先确认桌宠在线——只认轮询成功记账
  （`/request-answer/pending` 每 1.2s、`/dispatch/pending` 每 1.5s，缓存 15s）。
  **不在瀑布里做探测**：hold 的注册必须同步，一旦在瀑布里等一次网络往返，原生端
  抢在那几毫秒送回来的答案就会因为「还没有 waiter」被当成旁路答案丢掉。桌宠不在线
  时轮询不会成功、缓存自然过期 → 直接 `next()`，让 GUI 照常弹卡。
- **兜底超时**：`questionHoldTimeoutMs` / `approvalHoldTimeoutMs`（默认 180s）到点
  `next()` 放行给 GUI。提问放行之后 RMC 再答会落到 steer 旁路（变成一条普通用户
  消息，不会重复扣卡）；授权放行之后 RMC 再点会回 ack `ok:false` 说明已不在等待。
- **取消**：请求被取消（`request.signal` abort）时原样收场，不多次 `next()`。

删掉的旧路：`wait.completion.resolve(batch)`（2026-11-16 读包核实**无效**）——
`TimedQuestionWait.completion` 只是 wait 自己的结束信号（`close()` 里 resolve），
不是答案通道；留着它会把答案吞掉还回 `ok:true`（原生端显示已答、会话其实还在
等）。timed 提问超时后处于 `continued` 态时改走官方 `ctx.userQuestions.answer()`。

## 行为细节

- **不阻塞会话**：`approval/request` 与 `user-questions/request` 是 waterfall，
  默认监听器发完通知立刻 `next()`；开了 `approvalInline` / `questionInline` 才会
  hold（那时插件就是唯一应答者，靠活性门 + 兜底超时保证不挂死）；
  `agent/turn-stopping` 是 serial，同样不等网络。
- **离线不丢**：连不上 / 5xx / 超时 → 追加进 `pending-events.jsonl`，原生端启动与
  每 5 秒补投（补投只落工单，不补喊）。
- **日志节流**：桌宠没开时每条事件都会失败，失败日志 60 秒只报一次；
  原版是一次性进程，看不见这个问题。
- **一轮结束念的是最后一条不带工具调用的回复**：只认 `assistant/message` 的
  committed 帧，中间阶段的输出不会被念出来；压成一句（去代码块、去 markdown、
  只留第一句、限长 80）。
- **同一轮只报一次 `turn-start`**：`agent/inbox/claimed` 对一轮里的多条消息都会
  触发，按 `turn` 去重。

## 已验证 / 未验证

已在真机跑通（DSH Desktop + AgentRMC 0.3.9，全部四类语音通道逐条触发过）：

- `install_bundle` 装进 `desktop` profile，`application: applied`；工具出现在工具的
  schema 列表里，`pet_state` 返回真实桌宠状态；`agentrmc-pet` skill 出现在会话
  skill 目录里；停用再启用会完整卸载/重装（skill 会跟着消失再回来）。
- **说话通道**：`pet_speak` → 气泡 + TTS 出声。
- **卡住通道**：`pet_work_update stage=blocked` → 气泡 + 语音；工单从 `working`
  合并成 `needs-me`（同一 id，不新长一张卡）。
- **完成通道**：`pet_work_update stage=ready` → 气泡 + 语音，工单转 `review`。
- **轮末自动提醒**：`agent/turn-stopping` → 桌宠念「DeepSeek Harness：<最终回复>」，
  并落一条 `stop` 工单；下一条用户消息触发的 `turn-start` 会把它自动归档。
- **选方案通道**：真实调用一次 `ask_user_question` → 桌宠念「DeepSeek Harness
  在等你选方案」并把 DSH 窗口拉回前台，工单落成 `question / needs-me`。
- 原生端 `/workers` 里出现 `DeepSeek Harness.exe`（`alive: true`、工单归到这一行），
  说明 `AgentWindow::knownExes()` 已经把它算进编制内。
- 43 个单元/集成用例全过（假 ctx 跑真插件；工具那条用真的假桥接验 body 字段；
  含 authorization/question 两条独占路的 prepend 注册、活性门、取消、兜底超时）。
- **提问当轮应答（questionInline）已真机验完（2026-11-16）**：桌宠开着时在
  桌宠/聊天页选方案 → `ask_user_question` **当轮**拿到 tool result（不再是下一条
  `answer_to_pending_question` 用户消息），桌面 GUI 不再弹提问卡。

未验证 / 已知边界：

- **授权当轮应答（approvalInline）真机待复核**：2026-11-16 真机触发到了一次
  `approval/asked`（沙箱升级授权），表现是「卡片能弹、点允许没反应」——根因就是
  应答者没 prepend（抢不到瀑布、hold 不到请求）；已修 + 单测，但要等下一次真实
  授权再复核一遍（本机这个会话的审批策略平时是 `never`，不常弹）。
- Web 端（浏览器打开 `http://127.0.0.1:3136`）没有自己的窗口，`raise` 静默无效，
  气泡 / 语音照常。
- 插件页里的标题、说明、图标只验证了资源导出与安装无告警，**渲染外观未目视确认**。

## 测试

```powershell
node plugins\deepseek-harness\test\plugin.test.js
```

测试把 `AGENTRMC_PORT` 指到 `1`（必然连不上），于是每条通知都走「落盘等补投」这条
真实路径，断言读的就是真要发出去的内容——不 mock HTTP，也不会真的去喊你桌面上的桌宠。

改完 Host 插件**不用重启 DSH**：`plugin_manager` 对这个 bundle 做一次
`set_bundle(enabled:false)` → `set_bundle(enabled:true)` 就会原地重放（技能目录
消失/回来就是重放成功的读数）。**但有个坑**（2026-11-16 实测）：连改插件源码会各自
起一个 HMR 事务，事务没落定时再调 `set_bundle`/`set_plugin` 会直接失败
（`HMR transactions cannot be nested`，`application: failed`）——这时唯一的干净
办法是**重启 DSH**（顺便保证新代码一定加载）。真机复核 `questionInline` /
`approvalInline` 时还要记住**桌宠必须开着**：活性门不过会直接放行给 GUI，看到的
现象跟没改一样。

## 版本

插件版本只有一个来源：`plugins/agentrmc-bridge/VERSION`。构建时
`native/tools/sync-plugin-version.ps1` 把它同步进 3 个 `plugin.json`、2 个
`marketplace.json` 和本包的 `package.json`；`check-version.ps1` 会核对全部六处。
**不要单独改本包的 `version`**。
