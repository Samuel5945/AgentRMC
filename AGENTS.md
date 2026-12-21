# 项目约定

## 交付方式：改动后必须打包到 dist

- native 端（Qt/C++）代码改完、测试通过后，**必须出包**：运行
  `native\tools\package.bat`（= build.bat 构建 + windeployqt + NSIS），
  产出 `dist\AgentRMC-Setup.exe`，把这份安装包作为交付物告诉用户。
- 打包成功后**直接静默装到本机**（用户约定）：用
  `native\tools\install-silent.bat`（内部就是 `dist\AgentRMC-Setup.exe /S`）。
  **不要在 Git Bash 里直接写 `./dist/AgentRMC-Setup.exe /S`**——MSYS 可能把
  `/S` 当路径参数转换，安装器会弹出向导让人手点「下一步」。命令行临时用时走
  `cmd //c "dist\AgentRMC-Setup.exe /S"`。安装器按注册表
  `HKCU\Software\AgentRMC\InstallDir` 原地升级（本机现装在
  `%LOCALAPPDATA%\AgentRMC` = `C:\Users\航\AppData\Local\AgentRMC`；早期曾装
  `D:\apps\AgentRMC`，以注册表读数为准）。注意 Git Bash 里
  `reg query ... /v X` 的 `/v` 也会被 MSYS 吞掉，要查就查整个键。装完手动启动
  安装目录里的 AgentRMCNative.exe——静默模式会跳过完成页的「立即启动」，
  应用不会自己起来。安装器自己会 taskkill 旧实例，不用先关应用；装完用
  `curl --noproxy '*' http://127.0.0.1:45915/state` 验证新实例活着。
- **启动应用绝对不要用 `cmd //c start ...`**：MSYS 会把 `start "" "D:\..."` 里的
  空标题和路径揉成 `\\`，Windows 当成 UNC 路径，直接弹「找不到网络路径」对话框
  （已经反复踩过）。要么让用户自己点开始菜单 / 安装目录里的 exe，要么在
  PowerShell 里 `Start-Process "$env:LOCALAPPDATA\AgentRMC\AgentRMCNative.exe"`。
- **`Start-Process` 起的 GUI 会随工具会话被回收**（2026-11-16 实测）：进程能活
  几秒到十几秒（`/state` 当时通），随后无声消失，**没有 crash dump、事件日志
  也没有记录**——别当成新版崩溃去查代码。起来后 `/state` 能连、`Get-Process`
  连续几十秒都在才算真的活着。
- **`Start-Process explorer.exe -ArgumentList '<exe>'` 这条老办法在沙箱会话里会
  弹系统错误框**（2026-11-23 实测）：explorer 在那个环境下 DLL 初始化失败
  （`0xc0000142`），CSRSS 直接在桌面弹一个
  「explorer.exe - 应用程序错误 / 应用程序无法正常启动(0xc0000142)」的 `#32770`
  框。**它属于 csrss 进程，不是 explorer、更不是 AgentRMC**，所以别当成应用崩溃
  去查代码；也**别用 `WM_CLOSE` 关**（跨线程消息被忽略，框会一直赖着）——要
  `SetForegroundWindow(hwnd)` 后 `PostMessage(hwnd, WM_KEYDOWN, VK_RETURN, 0)`
  触发它的默认「确定」，或干脆让用户自己点。
  替代做法：用 ShellExecute 起、不继承工具会话的作业对象——
  `$si=New-Object System.Diagnostics.ProcessStartInfo; $si.FileName='<安装目录>\AgentRMCNative.exe'; $si.UseShellExecute=$true; $si.WorkingDirectory='<安装目录>'; [System.Diagnostics.Process]::Start($si)`
  （2026-11-23 实测：起完立刻 `/state`=200，`45916` 也正常 LISTEN）。最省事的
  还是让用户自己双击安装目录里的 exe。
- curl 验证要带 `--noproxy '*'`：本机开着代理，不带的话 127.0.0.1 也会被拦成
  `upstream connect failed`，看起来像应用没起来。
- 可带参数 `lean`，但**它的真实语义是关闭 sherpa-onnx 编译**（build.bat 把
  `AGENTRMC_ENABLE_SHERPA` 设 OFF）：装出来的包本地转写不可用，语音页报
  「当前构建未包含 sherpa-onnx 运行库」。模型本就不随包（安装目录 models/
  由下载脚本/用户自备），所以「lean 只跳模型」的说法是错的（2026-11-03 踩坑：
  连续 lean 出包把用户本地语音弄坏）。**本机交付一律不带 lean**；lean 只用于
  明确不需要本地语音的临时构建。
- 打包链路依赖：VS 自带 CMake、Qt 6.8.3（`native\.qt\`）、
  NSIS（`C:\Program Files (x86)\NSIS\makensis.exe`）。
- **build.bat 只编 exe，不更新安装包**（2026-11-13 踩坑）：迭代时跑 build.bat
  没问题，但**装机前必须重跑 package.bat**——否则装的是 dist 里上一版安装包，
  NSIS 静默模式不报错，exe 时间戳不变，验证全跑在旧代码上。装机后先看
  `D:\apps\AgentRMC\AgentRMCNative.exe`（以注册表 InstallDir 为准）时间戳是否
  是本次构建，再启动验证。安装器 taskkill 偶发杀不净时先手动
  `Stop-Process -Name AgentRMCNative -Force` 再装。
- 临时验证用的 exe 不要留在 `native\build\Release`：installer.nsi 只按名字
  排除 `*Test.exe`，其它多余 exe 会被打进安装包。
- Python 旧版 GUI（agentrc_gui.py）如需打包用 `tools\build_exe.bat`，产物在
  `release\`（与 native 的 dist 交付无关）。

## UI/UX 约定（用户 2026-11-03）

- **所有地方都不要明显滚动条**：全局 QSS 已把 QScrollBar 宽/高设 0（滚轮照常滚）；
  新增滚动容器一律 `ScrollBarAlwaysOff`，别 reintroduce 可见滚动条。
- 自绘控件几何必须随控件尺寸缩放（写死像素会在小尺寸上裁切变形）；颜色走主题
  token；QSS 管不到的（如 QLineEdit placeholder）用 palette 手动同步并挂
  themeChanged。
- 嵌入主窗的面板跟卡片体系走（card.bg + 细边圆角）；高度紧张时先压 stretch 项
  （历史列表等），关键控件（下拉/输入）不许掉到滚动折叠线下面。
- **简洁有序**：能一行的不拆两行（标签+控件合并行、麦克风与状态同行）；
  **控件整体不滚动**——只允许对话/历史块内部滚（滚轮），不套外层滚动容器。
- **改 UI 要看全联系**（用户 2026-11-03）：验收必须跑矩阵——classic×light、
  classic×dark、美术主题（如 xiaoai-whale）× 嵌入/独立双形态（rc_probe/ux_matrix.py
  + ux_shots.py）。面板表面一律复用 QSS 卡片管线（@card.bg@ 渐变，美术主题下是
  半透明 rgba）；自绘或 @bg@ 兜底会在美术主题下变成死黑板。相邻元素垂直居中、
  环/盘不留背景缝、键位标注标题 case（Ctrl+Alt+V）。

## 主题分发：安装包只带「经典 + 鲸鱼娘」，新主题走导入包

（用户 2026-11-04 定）

- 随安装包走的主题**只有两个**：`classic`（经典，代码内置调色板，不占松散目录）和
  `themes/xiaoai-whale`（鲸鱼娘）。`build.bat` 只 robocopy `themes/`（`/E`，不镜像删除），
  installer 把 `build/Release/themes` 整个铺进安装目录——所以**新主题别往 `themes/` 里放**。
- 新主题一律出**导入包**：一个 zip，`theme.json`（清单+配色+人设+音色）放根目录或套一层
  文件夹皆可（取最浅的那个），素材同目录带着；用户走「主题 → 导入主题包…」或即拖即用，
  **同名主题 = 更新**。解压用的是 Win10 自带 `tar -xf`，所以只保证 zip。
- 候选/未交付的主题放 `themes-candidate/`（不在打包范围），正好当导入包的原料目录。
- 这条的直接原因是体积：鲸鱼娘 `backgrounds/main.png` 已经 3.3MB → **7.4MB**
  （本轮用户明确**不压图**，安装包估算 38.7MB → 约 42MB）。素材随包线性涨，所以素材
  增量以后走导入，不再进包。
- 坑（改之前想清楚留谁）：卸载段有 `RMDir /r "$INSTDIR\themes"`，而
  `ThemeManager::themesRoot()` = exe 旁 `themes/`——**用户自己导入的主题会被卸载一起删掉**。

## Native 测试

- **跑 build.bat / package.bat 前先清掉代理变量**：大小写两份代理变量同时存在时，
  MSBuild 会炸在环境字典上，报
  `MSB6001: “CL.exe”的命令行开关无效 ... 关键字:“HTTPS_PROXY”所添加的关键字:“https_proxy”`
  ——这不是代码错，别去改 CMake。Git Bash 里 `unset https_proxy http_proxy` 起步，
  但**本机实测（2026-11-09）原始环境块里 `http_proxy`/`https_proxy`/`no_proxy`
  每个都有大小写两份**（`cmd /c set` 才看得到全量，PowerShell 的 Env: 视图只显示
  一份），PowerShell `Remove-Item` 和 cmd 单次 `set "var="` 都只删得掉一份，
  MSBuild 换个变量照样炸（这次炸 `NO_PROXY`/`no_proxy`）。可靠做法：在**同一个
  cmd 调用**里对每个变量连删两遍再跑构建/出包：
  `cmd /c 'set "no_proxy=" & set "no_proxy=" & set "http_proxy=" & set "http_proxy=" & set "https_proxy=" & set "https_proxy=" & set "all_proxy=" & set "all_proxy=" & native\tools\build.bat'`
  （`NODE_USE_ENV_PROXY` 无大小写冲突，留着无害）。
- 构建后在 `native\build\Release` 下跑相关测试（AgentRMCAppTest /
  AgentRMCStoreTest / AgentRMCThemeTest 等），改动涉及按键映射或应用启动时
  必须跑 AgentRMCAppTest。
- Git Bash 里没有 cmake；用 VS 自带的
  `"C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"`。
- **DSH 沙箱按「被启动程序的位置」限制子进程**（2026-11-13 实测）：从工作区内
  启动的 exe 写用户 temp 会「拒绝访问」——测试的 `QTemporaryDir` 建不出目录
  （一片 `FAIL temp dir`）、NSIS 安装器初始化即退（exit 1，什么都没装）。
  同一个 exe 拷到工作区外跑就正常；系统位置的 cmd/python 不受限。对策：
  ① 跑测试前把 `TEMP`/`TMP` 指到工作区内目录（如 `tmp_test`）；
  ② 静默安装先把 `dist\AgentRMC-Setup.exe` 拷到工作区外（如 `D:\apps`）再 `/S`。
  这不是代码错，别去改测试或安装脚本。
- **工作区上挂着 Low 完整性标签，沙箱进程写不进源码/构建目录**（2026-11-21 实测）：
  `icacls D:\githubrepos\Agentrmc` 会看到 `Mandatory Label\Low Mandatory Level:(OI)(CI)(NW)`。
  DSH 沙箱进程继承这个低完整性级别，于是 CMake 直接
  `Could not open file for write … Permission denied`、`native\build` 和 `native\src`
  一律写不进。**这不是 ACL 缺项**：用 `diagnose-windows-sandbox-acl` 修完 ACL 照样失败
  （问题在完整性级别，不在 DACL）。对策：**构建 / 出包 / 装机这类要写工作区的命令
  必须在「完全权限」下跑**；只在只读或受限模式下排查代码没问题。

## DSH 新建任务 / MCP / 技能通道

- 手机派发页的「＋ 新建任务」与底层 `hostTask` 通道（2026-12-20，参考 dsh-go）：
  `MainWindow::runHostTask` → `HostTasks` 队列 → `AgentBridge` `/task/pending` →
  `plugins/deepseek-harness` 进程内调宿主服务（`sessionController.create` /
  `skills.list` / `settings.mutate` 改 MCP / `directoryPickerController`）→
  `/task/ack`；插件推目录 `/task/catalog`（预设 / MCP / 工作区 / 能力表）。
  完整接口与边界见 `docs/dsh-new-task-channel.md`。
- **MCP 是主机级**（开关对所有会话立即生效），**技能没有启停**（`/名字` 写进消息），
  **模型用 `agent.model.select` 不碰默认**（不要换回 `sessionController.selectModel`）。
- 改了插件任务通道跑 `node plugins\deepseek-harness\test\plugin.test.js` +
  `AgentRMCBridgeTest` + `AgentRMCTranscriptTest` + `mobile_page_probe.mjs flow`。

## 版本号：Native 与插件同号同步升

- **升版必须等用户明确说「升版」**（用户 2026-11-02 强调）：无论改了什么，都**不要**
  自己动 `plugins/agentrmc-bridge/VERSION`、`native/CMakeLists.txt` 的
  `project(... VERSION ...)`、`installer.nsi` 或各清单里的版本号。改完照常编译、跑测试、
  出包、静默装——**出包不要求升版**，同一个版本号原地重装即可（安装器按注册表原地升级）。
  版本号只在用户点头后改一次，改完再出一次包。
- **插件跟随 Native 同号**（用户 2026-11-02 决定，取代原来的「两条独立版本线」）：
  一次升版里 `native/CMakeLists.txt` 与 `plugins/agentrmc-bridge/VERSION` 写同一个号，
  对外也只报一个版本号。别再出现「Native 0.3.9 / 插件 0.3.8」这种说法。
- **不要每次内部改动都升版本**：功能改完先留在工作区，攒到一个可交付批次
  （要出包/要给别人装）再升。纯文档、注释、构建脚本调整不升。
- **升 minor 还是 patch**：新增用户可见能力升 minor（如 0.3 → 0.4）；修 bug 升 patch；
  内部重构/试验不升。插件跟着同号，不再单独判断「插件该不该升」——但插件**确实改了**
  才跟着升，纯 native 改动不必为了对齐而空升插件。
- 出包前跑 `native\tools\check-version.ps1`（CMake / NSIS / exe 一致）和
  `native\tools\sync-plugin-version.ps1 -Check`（六处清单 == VERSION）。
- 当前批次：Native `0.4.1` / 插件 `0.4.1` **已发布完成**（2026-11-09：tag + GitHub
  release 三资产、官网 agentrmc-update.json 0.4.1、本机静默装机验活）。下一批改完
  照常编译测试出包装机，版本号等用户说「升版」再动。
- **插件版本只有一个来源**：`plugins/agentrmc-bridge/VERSION`。构建时
  `native/tools/sync-plugin-version.ps1` 把它同步进 3 个 `plugin.json`、
  `plugins/deepseek-harness/package.json`（DSH 版）和 2 个 `marketplace.json`；
  改插件版本只改 VERSION 文件，别逐个改清单。
- **两套宿主形态**：`plugins/agentrmc-bridge/` 是 ZCode / WorkBuddy / Qoder 用的
  hooks + MCP 包（打 zip 分发）；`plugins/deepseek-harness/` 是 DeepSeek Harness 用的
  Cordis bundle（Host 插件，**不用 zip**，装法是 `plugin_manager` 的 `install_bundle`
  指向这个目录）。改了 DSH 版要跑 `node plugins\deepseek-harness\test\plugin.test.js`。
- **别删旧版本号目录**：`~/.qoder(-cn)/plugins/cache/local/agentrmc-bridge/<ver>`
  里的旧那一层，宿主**已经开着的会话**还在按它的路径调 hook（会话启动时路径已烧进
  命令里）。删掉不会报错，只会让那个会话的提醒**静默消失**。Qoder 官方安装器自己会删，
  手工挪走前更要想清楚；App「系统」页的「等新版上报」就是给这种情况留的读数。
- **别删旧版本号目录**：`~/.qoder(-cn)/plugins/cache/local/agentrmc-bridge/<ver>`
  里的旧那一层，宿主**已经开着的会话**还在按它的路径调 hook（会话启动时路径已烧进
  命令里）。删掉不会报错，只会让那个会话的提醒**静默消失**。Qoder 官方安装器自己会删，
  手工挪走前更要想清楚；App「系统」页的「等新版上报」就是给这种情况留的读数。



## 手机下载契约（/m/file）

- 同类问题已反复多次（产物下载变成 `file.txt`、名字丢扩展名、中文乱码、某个
  Agent 的附件取不到），**不再按入口逐个救火**。完整契约与回归矩阵见
  `docs/download-contract.md`。
- 四条硬规矩：⓪ **认路径只在服务端一处**（2026-12-19 用户：「优化了一个 Agent 的
  附件下载，另一个 Agent 的就又不行了，架构有问题」）：产物清单由
  `FileRefs::chatFiles` / `mentionedPaths`（`native/src/core/FileRefs.cpp`）合成，
  挂在 `/m/session` 的 `messages[].files`（`{name,size,rel|abs}`）；**手机页不许
  拿正则从正文里认路径**（那份 JS 已删，别再加回来）。新宿主 / 新链接写法 =
  给 `mentionedPaths` 加规则 + 一份照真实日志抄的夹具（`file_refs_test.cpp`
  写法矩阵、`transcript_test.cpp` 宿主夹具），并把**所有宿主**的写法跑一遍——
  只验这次报的那个，就是「修好一个坏掉另一个」的来路——改了 `FileRefs` 的提取
  规则就跑 `python rc_probe/filerefs_sweep.py`（全宿主真实正文的新旧对比，
  回退必须为 0）；
  ① 页面链接一律 `fpUrl(...)` 生成，`rel` / `abs` 原样来自服务端清单；② 点击一律
  走 `saveFile(url, el)`（HEAD 探活 → ≤256MB 页面自己下、按字节报进度，更大的
  导航下载；404 只 toast 不下载）；③ 服务端只经 `serveDownload()` 出文件（文件名
  取解析后的真实文件，404 回 JSON 而不是空 body；zip 包壳的实体不宣传
  `Accept-Ranges`；`Content-Type` 一律 `FileRefs::contentTypeFor`——系统表里没有
  的扩展名（hwt 等）声明 `application/x-<ext>`，声明 octet-stream 会被安卓
  下载器改成 `.txt`）。
- 改下载必须跑：`AgentRMCFileRefsTest` + `AgentRMCTranscriptTest` + `AgentRMCLanWebTest`
  （HTTP 契约）+ `node rc_probe/mobile_page_probe.mjs flow`
  （真实 download 事件断言 + 不存在文件的 toast + 「下载进度」一组：单连接 / 并行 /
  取消 / 排队）。`flow` 里列表那 7 条（「初始 4 条待办」等）是夹具数量过期的旧账，
  与下载无关，别当成下载改坏了。
- **手机侧改名（`.hwt` 变 `.txt`、`file.txt`）本机验不了**——改名发生在手机系统
  的下载器里，探针的 Chromium 不做这件事。这类修复的依据只能是源码，装完要在
  真机上实下一次才算数，汇报时照实说「未真机验证」。
