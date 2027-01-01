# DSH 新建任务 / MCP / 技能通道（2026-12-20）

用户：「看看 dshgo 是如何新建任务和选择 mcp 选择技能的，增强下能力」。

## dsh-go 的做法（读源码后的结论）

- **新建任务没有专门的页面，也没有服务端「新建」RPC 外的额外参数**：会话是在发
  第一条消息时懒创建的。RPC 是 `session/create {workspaceId | cwd, agentPreset?, sessionId?}`；
  创建后、首条消息前依次补三样：`agentPresets/select`（预设）、`/permission` 命令
  （权限档）、`session/selectModel`（模型 + 思考强度）。然后 `session/prompt` 发正文。
- **MCP 不是按会话选的，是主机级的**：`mcpManager/watch` 看状态（已连接/工具数/
  连接中/失败/已停），`connectors/setServerEnabled` 或 `settings/mutate` 改开关，
  `mcpManager/probe` 测试连接，`mcpManager/restart` 重启。开关对 DSH 里所有会话
  生效、立即生效，不用重启。
- **技能没有「启停」**：`skills/list {sessionId}` 按会话目录列（项目技能取决于目录），
  用法就是把 `/技能名` 写进消息开头，宿主看到就加载。技能的可见性由文件位置
  （`~/.dsh/skills`、`~/.agents/skills`、工作区的 `.dsh/skills` 与 `.agents/skills`、
  插件）与 frontmatter 决定，没有运行时开关 RPC。
- **预设**是会话级的插件组合（工具、技能加载器、上下文），内置 `standard / ptc /
  minimal / cordis`，不含 MCP 服务器；会话开跑第一轮后锁定（`agent-preset/locked`）。

## 本仓库的接入（对照本机 DSH 0.2.2-rc.5 的包核过）

链路：手机页/桌面动作 → `hostTask` → `MainWindow::runHostTask` → `HostTasks` 队列
→ `AgentBridge` `GET /task/pending` → DSH 插件进程内调宿主服务 → `POST /task/ack`
→ 原生端同步等到回执 → 页面。**不碰 DSH 的窗口和前台焦点**（原来桌面端「新建任务」
靠界面自动化点「新建会话」按钮，窗口不在就没辙）。

| kind | 入参 | 插件调什么 | 结果 |
|---|---|---|---|
| `create` | `{cwd\|workspaceId, agentPreset?, text?, model?}` | `sessionController.create()`；有 `model` 先 `agent.model.select()`（**不用** `sessionController.selectModel()`——它会改全局默认模型）；有 `text` 再 `agent.followup()` | `session_id`, `agent_preset`, `cwd`, `warning?` |
| `skills` | `{cwd?, agentPreset?, sessionId?}` | 有 `sessionId`：`sessionSkillCatalog.list({sessionId}, signal)`；没有会话：`agentPresets.acquireScope(agentPreset)` → `skills.list({cwd, scope})` | `skills:[{name,description,whenToUse,modelInvocable,userInvocable,source}]` |
| `mcp` | `{action:'enable'\|'disable'\|'probe'\|'restart', name}` | 开关：`settings.mutate('mcp-manager', [{op:'set', path:['servers',name,'enabled'], value}], revision)`；测试/重启：`mcpManager.probe/restart` | `enabled` / `probe` / `restarted` |
| `browse` | `{path?}` 或 `{action:'mkdir', parent, name}` | 宿主选择器是 browse 后端时走 `directoryPickerController`；桌面端是 native 后端（`list` 报 `directory-picker/unavailable`，2026-12-20 手机截图），插件用 Node `fs` 同进程列目录 / `mkdir` | `listing:{path,home,crumbs,entries,truncated,drives}` / `path` |
| `commands` | `{sessionId}` | `commands.list(agent)`（DSH 命令注册表，含插件命令） | `commands:[{name,description,hint,attachments}]` |
| `command` | `{sessionId, line}` | `commands.execute(agent, line, [], signal)`——斜杠命令真执行，不当正文发给模型 | `{executed, resultKind, text}` |
| `permission` | `{action:'get'\|'set', sessionId, preset?}` | `permissionPresets.catalog()` + `current(agent.session)`；`set` 走 `setPreset({sessionId,preset})` | `{options:[{value,name,description}], current}` |
| `mentions` | `{sessionId, query?}` | `fileReferences.list(agent,query,signal)` + `sessionReferenceResolver.remoteExportCandidates(agent,query,signal)` | `{files:[{path,kind}], sessions:[{sessionId,title,cwd,mention,…}]}` |

目录推送：插件每 30s 及 `mcp-manager/status`、`settings/document-updated` 事件时
`POST /task/catalog {exe, presets, mcp, workspaces, capabilities}`；原生端存
`dshTaskCatalog_`，随 `STATE.dispatch.dshTask` 下发给页面；`capabilities` 标出
这个 DSH 版本支持哪几项，缺服务时分别降级（入口藏掉、逐项报「这个 DSH 版本没有…」）。

### 技能目录的作用域（2027-01-01 用户报「技能目录不对，.agents/skills 调用不了」）

DSH 0.4 的 `dsh-web-app/cordis.patch.yml` 把宿主层的 `skill-filesystem` 与
`tool-skill` 都 `disabled: true`，改由每个**预设**的作用域挂载 `skill-filesystem`
（标准预设还带 `customSkillDirs` 指向随包技能）。`ctx.skills.list(options)` 的
`scope` 省略时**只读全局层**——于是插件原来直接调 `skills.list({cwd})` 只能看到
宿主插件 `skills.register()` 的运行时技能（`agentrmc-pet` / `agent-cursor` /
`computer-use` 等），`~/.agents/skills`、项目 `.agents/skills` / `.dsh/skills`
（文件系统提供者）一个都列不出来。

修法与 DSH 自己的 `/` 菜单（`@deepseek-ai/dsh-api-session-controller` 的
`SessionSkillCatalog`）同口径：

- 有会话（手机聊天 `/` 菜单，`hostTask` 带 `sessionId`）：走宿主
  `sessionSkillCatalog.list({sessionId}, signal)`——按会话 cwd + 预设作用域取，
  冷会话也能读；失败再回退到下一行。
- 没会话（新建任务面板，带 `cwd` 与所选 `agentPreset`）：`agentPresets.acquireScope(preset)`
  拿 standing 作用域租约 → `skills.list({cwd, scope: lease.key})` → 立即
  `Symbol.asyncDispose` 还租约；老版本没有 `acquireScope` 才退回不带 scope。
- 页面侧：`/` 菜单发 `kind=skills` 时带 `sessionId: chatSid()`；新建任务发
  `agentPreset: ntPreset`；目录或预设一变就作废技能清单/已选技能，并丢弃在途回包。

### 边界与安全

- MCP 开关是**主机级、立即生效**的，面板上写明了「主机级：开关对所有会话生效」。
  插件自带的（`mcpManager.register` 注册的）或非 Settings 配置的服务器改不了开关，
  `toggleable:false`，点了会得到「不是设置里配置的服务器」。
- 技能没有启停，所以页面只做「勾选 → 以 `/名字 ` 前缀写进首条消息」；`userInvocable:false`
  的不列，`modelInvocable:false` 的标「仅手动」。
- 新建任务的 `model` 走 `agent.model.select()`（会话级），不动 DSH 的默认模型。
- 目录浏览：宿主选择器是 browse 后端时用宿主的 `directoryPickerController`；否则插件用 Node `fs` 列目录 / 建目录（同进程同用户，权限与 DSH 自己一致），并返回 `drives` 盘符根列表供手机端切盘。
- 手机上只允许 `hostTask` 且 `exe == DeepSeek Harness.exe`（`LanWebServer::isAllowedAction`
  白名单 + `runHostTask` 校验）；桌面端走 WebView 的 `postMessage`。

## 已知限制

- 预设列表、MCP、目录选择依赖宿主包 API；DSH 版本不匹配（服务缺失）时逐项降级。
- 桌面端语音「新建任务」仍走原来的界面自动化路径（这次只动了手机/桌面派发页的
  「＋ 新建任务」面板与底层通道）。
- 本机没有 DSH 窗口在跑时，只能等到 `HostTasks` 取件超时（handed=false：插件没来取件）
  或插件取了件没回执（handed=true）的分别提示，不会假装建成了。

## 回归

- `plugins/deepseek-harness/test/plugin.test.js`（76 个：含任务通道 14 个，含 native 后端 fs 兜底 + 盘符列表）
- `AgentRMCTranscriptTest` 的「宿主任务队列」块（入队/取件/ack/去重/超时/wait）
- `AgentRMCBridgeTest`（`/task/pending`、`/task/ack`、`/task/catalog`）
- `rc_probe/mobile_page_probe.mjs flow` 的「新建任务」一组（面板渲染 / 预设 / 模型 /
  MCP 开关与测试 / 目录浏览 / 技能勾选 / 提交带目录·预设·模型·`/技能名`）
## 目录浏览的宿主能力缺口（2026-12-20 手机实测）

桌面端 DSH 组合的目录选择器是 `@deepseek-ai/dsh-host-directory-picker-auto`，本机实际
落到 **native** 后端（只能弹系统选择框）。它的 `directoryPickerController.list` 会直接
抛 `directory-picker/unavailable：directoryPicker.list needs the browse capability; the
composed picker serves "native"`（手机截图实锤）。只有 compose 了 browse 后端（网页版 /
远程）才有 `list/createDirectory`。

插件与 DSH 同进程、同用户、同文件系统，所以 `browse` 分支在宿主选择器不是 browse 后端
（或调用抛 unavailable）时，直接用 Node `fs` 列目录 / 建目录，口径照宿主
`dsh-host-directory-picker-browse`：只列目录（含指向目录的符号链接）、按名排序、`.`
开头算隐藏、单层 1000 条并在截断时标 `truncated`、`crumbs` 从根到当前目录。
`capabilities.browse` 因此恒为 `true`。
兜底判据必须同时读 `e.code` 与 `e.message`：桌面 native 后端的错误码是
`directory-picker/unavailable`，而 message 只写 `needs the browse capability`；
2026-12-25 手机端「新建子目录」只匹配 message，导致目录页能浏览、创建却报
`directory-picker/unavailable`（已补回归，读 `error.code` 后走 fs `mkdir`）。

`listing.drives` 是盘符根（Windows：`C:\`、`D:\`…；非 Windows `/`），由 fs 兜底用
`fs.existsSync(<X>:\)` 枚举。crumbs 只给当前路径的祖先链，没有 drives 时手机端只能在
一个盘里打转（2026-12-21 用户「没有 D 盘的选择吗」）；手机页「选择目录」页把它画成
磁盘 chip，点一下 `browse(<X>:\)` 切盘。

## 目录选择的层级与确认（2026-12-21 第二轮手机反馈）

用户：「D盘选择有了只是现在工作区目录选择层级排序和选择确认不太好用」。

- 盘符根随 `catalog.drives` 一起推（插件 `buildTaskCatalog` 里调同一个 `listDrives()`）：
  「选择目录」第一屏就列 磁盘 → 工作区 → 浏览本机目录…，不用先点一次 browse 才见 D 盘。
- **已有工作区一步选中**（2026-12-21 午间用户：「选择已有的工作区怎么还要多次确认」）：
  工作区行主体点下去直接 `ntPickCwd(w.path)` 回表单（之前是先进目录页，还要再点一次
  「选择这个目录」）；想挑子目录走行右侧的「浏览 ›」（`.ntwsgo` → `ntBrowseTo`）。
- 工作区列表视觉收口（2026-12-21 用户截图）：只有当前所选工作区高亮底色 + 一个 ✓
  （之前所有行都画了 ✓，像是全选中）；「浏览 ›」从描边按钮改成轻量文字按钮，
  长路径仍省略显示；新增 `ntDir` / `ntDirList` 两张亮/暗主题截图场景。
- 目录页重排为：磁盘 chips → 面包屑（根 → 当前，祖先目录可点回跳）→ ↑ 上一级（标上级
  路径）→ 子目录（客户端自然排序，隐藏点目录）→ 新建子目录…。crumbs 不再当目录项和
  子目录混排，也不再铺一串绝对路径；当前目录在面包屑末尾高亮。
- 「选择这个目录」是底部固定主按钮（`#ntFoot .shbtn.primary`），列表滚多远都看得到；
  点后 toast 报所选路径，回表单的目录行换行显示完整路径。新建子目录成功后进入新目录
  （保留层级），仍由这个按钮确认，不再建完直接跳回表单。
- 浏览有路径栈 `ntBrowseStack`（每层带已读 listing，`ntBrowseJump` 截栈）：上一级 /
  面包屑 / 返回都回到上一层目录，不重复发 browse。`#ntBack` 和系统返回/侧滑共用一个
  `ntGoBack()`：子目录 → 上一级目录 → 工作区首屏 → 表单 → 关面板。
- 侧滑/系统返回（`popstate`）：打开面板时 push `{v:'newtask'}`；子页里返回先
  `ntGoBack()` 再 pushState 把面板层垫回去，所以能连续一级级退，最后才关面板，不会
  把页面直接退掉。「关闭」按钮走 `ntDismiss()`（顺带 history.back 清掉面板层）；
  新建成功把面板层 replaceState 成 chat，聊天页返回回派发页。
- 2026-12-25 手机反馈：新建子目录时输入法反复自动收起。根因是 2.5s 的
  `/m/state` 轮询在 `adopt()` 里无条件 `ntRender()` 当前子页，`replaceChildren`
  把 `#ntDirName` 输入框换掉、焦点丢失；现在轮询只更新 STATE/render 底层页，
  子页由自己的异步回调触发重画。`mobile_page_probe flow` 增加了「adopt 后输入框
  节点与焦点不变、已输内容不丢」断言。

## 手机聊天输入框：`/` 命令与技能菜单 / 权限档位（2026-12-21 夜间）

- 输入框上沿新增快捷条（`#chatTools`，只对 DSH 可派发的会话显示）：
  `权限 <当前档位> ▾` 与 `/ 命令与技能`。
- `/` 菜单（`#chatSlashPanel`）：输入 `/` 或点按钮打开；`commands.list(agent)` 的
  DSH 斜杠命令 + `skills.list(cwd)` 的技能并列成两组，输入可过滤，点一行/回车选第一条
  把 `/名字 ` 填进输入框。技能仍按 DSH 的用法以 `/技能名` 写进消息。
- 回车发送时若第一个词命中 `commands` 列表里的命令 → `hostTask command` 走
  `commands.execute`（例如 `/compact`），不当普通正文；结果文本显示在输入框上方
  的 notice 并刷新会话记录。没命中的 `/技能名` 仍走原来的 `dispatchSession` 正文。
- 权限胶囊：进 DSH 会话时 `permission action=get` 读 `permissionPresets.catalog()` 与
  `current(session)`；点开列档位（名称+说明+当前 ✓），选一个发 `action=set`（宿主走
  `setPreset({sessionId,preset})`，写会话日志、下一步生效）。没有服务则整条隐藏。
- 输入框上方的面板互斥：模型 / 文件 / slash / 权限面板 `chatPanelsClose()` 开一个关其它。
- `@` 引用（`#chatAtPanel`）：输入框快捷条的 `@ 文件 / 会话` 或手打 `@` 触发；候选来自
  `hostTask mentions`。文件候选用 `@相对路径 `（带空格用 `@"…"`）写进正文，按 DSH 的
  `@path` 语法；会话候选用 Host 给的 canonical mention
  `@[标题](dsh-session:<base64url>)` 写进正文——DSH 的 `agent/pre-step` 会解析它并把
  被引会话快照作为背景上下文挂在这条消息后，手机端不自己造上下文。输入可过滤（160ms
  防抖），回车选第一条，选完再回车才发送；候选行带路径/项目作副标题。
- 新建任务所选目录若正好是已有工作区，`create` 会带 `workspaceId`；不是工作区的目录则
  插件先 `workspaceRegistry.create(path)` 再按 workspaceId 建（会话挂到工作区，
  DSH 的按工作区分组列表才看得到）；建完 `sessions.flush` 一次，页面 0.8s/2.5s 补刷
  会话目录，回聊天页时也 `loadSessions(true)`。

### 2027-01-02：`/` 菜单单行 + goal/plan 前置 + 输入框草稿保留

- `/` 菜单每行改成「`/名字` + 描述」单行（`.mprow.oneline`，描述 `nowrap` + 省略号，
  行高 ≤48px），技能那几百字描述不再把列表撑成多屏；`/goal`、`/plan` 排在命令最前
  （`slashItems` 客户端排序，其余命令保持宿主给的顺序）。
- 输入框文本 + 附件按会话存草稿：手机页 `localStorage['armc_chat_drafts_v1']`、桌面外壳
  `localStorage['drafts_v1']`（不可用时退化为页面内存），key 为 `sess:<exe>|<id>` /
  `work:<待办 id>` / `dchat:<exe>|<id>`。退出会话、切会话、页面隐藏/卸载时落盘；回到
  同一条会话自动回填文本与附件；发送成功（普通发送 / `/命令` / 插话）才清，失败保留。
  桌面端附件是本机路径引用，手机端附件已在电脑落盘、草稿只记元数据（图片重进用
  `/m/file` 预览）。
- 回归：`mobile_page_probe.mjs flow` 新增单行菜单、`/goal` `/plan` 最前、退出重进草稿
  保留与清空断言；`desktop_web_probe.mjs` 新增 dchat 退出重进草稿恢复断言。
