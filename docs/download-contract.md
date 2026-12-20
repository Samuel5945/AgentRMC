# 手机下载契约（/m/file）

> 起因：2026-11-19 ~ 11-20 同一类 bug 反复出现三次——产物卡片点了下载，
> Chrome 存出来叫 `file.txt`（或没扩展名、名字乱码）。每次都是不同的小坑：
> ① 相对路径少拼了扩展名；② `rel` 里带了斜杠/整句中文；③ `scope=abs` 的参数
> 被 `queryMeta` 白名单静默丢掉 → 404 空响应 → Chrome 当空文件存成 `file.txt`。
>
> 结论：**不要再靠"看住每个入口"防它**。下载链路收成一条契约，三层各管一段，
> 每层都有可执行断言；新入口只准接进这条契约。

## 契约（三层，缺一不可）

### 1) 页面生成链接：只用 `fpUrl(...)`

- 三种形态，三选一，互斥：
  - `fpUrl(name)`   → inbox 里的 basename（`?name=`）
  - `fpUrl(null, rel)` → 会话工作区相对路径（`?scope=project&rel=`）
  - `fpUrl(null, null, abs)` → 项目外绝对路径（`?scope=abs&abs=`）
- 只要给了 `name/rel/abs` 任一，路由必须是 `/m/file`（列表是 `/m/files`）。
  `abs` 曾漏在这个判断外，项目外产物被拼成 `/m/files?...&scope=abs` → 404，
  页面报「文件不在」但文件就在桌面上（2026-11-20 用户实测）。
- 不允许在别处手拼 `/m/file?…` 字符串。
- **页面不解析正文里的路径**：产物清单由服务端放在 `m.files` 里（见「产物清单只有
  一个提取器」）。`rel` / `abs` 原样交给 `fpUrl`，不要在页面里再加工。

### 2) 点击下载：只走 `saveFile(url, el)`

`<a href>` 可以直接给人长按复制，但 `onclick` 必须走统一入口（第二个参数是
触发下载的那个文件行，取消后焦点还给它）：

```js
a.onclick = (e) => { e.preventDefault(); saveFile(a.href, a); };
```

`saveFile()` 先 `HEAD` 探活，再按文件大小分流：

- 200 且 `Content-Length` ≤ 256MB、拿得到文件名 → **页面自己下**，进度按字节报
  （见下文「下载进度浮层」）。文件名从 HEAD 的 `Content-Disposition` 取——
  Blob 落盘没法再让服务端给名字；
- 200 但超过 256MB（或没有可用的文件名）→ 交给浏览器：建一个 `<a download>`
  点击，按服务端给的 `Content-Disposition` 落盘（流式，不占手机内存）；
- 404 → 只 toast，**不发起下载**——404 的 body 一旦进了下载器，就会变成
  `file.txt`；
- 网络失败 → `toast('下载失败：网络不通')`。

**下到一半才失败的退路要分清**：断流 / 长度对不上 → 交给浏览器重下一次
（不让用户白等）；GET 回 4xx（探活时还在、真下时没了）→ 只 toast，**不许**退回
浏览器——那正是把 404 存成 `file.txt` 的路。

### 3) 服务端：`/m/file` 唯一出口 `serveDownload()`

- GET 与 HEAD 同路由；HEAD 只回头（同 `Content-Length`/同 disposition），不返 body。
- 文件名只取**解析后的真实文件**（`Download.name`），不信页面传的 rel/name。
- 头：`Content-Disposition: attachment; filename="<ascii 兜底>"; filename*=UTF-8''<percent>`
  + `Content-Type`（由 `FileRefs::contentTypeFor(下载名)` 定，规则见「扩展名在
  系统表里查不到的文件」——**不许**随手声明 `application/octet-stream`）
  + `X-Content-Type-Options: nosniff` + `Content-Length` + `Cache-Control: no-store`。
- 失败：`404` + `application/json` + `{"ok":false,"error":"file_missing"}`。
  **不允许**空 body 的 404（那正是 `file.txt` 的来源）。
  原因码还有 `file_refused`（文件在、类型不许下，见下文「没有扩展名的产物」），
  同时放应答头 `X-AgentRMC-Error` 供页面的 HEAD 探活读取。
- **连接的回收要等处理链退完**：`/m/*` 的 provider（主窗派发、弹框）里会跑嵌套
  事件循环，它会把 `disconnected → deleteLater` 就地执行；此时 Qt 自己的 socket
  读路径还在 `readyRead` 发射里没退完，连接被析构后 Qt 接着发下一个信号就是
  释放后使用（`lanweb_test` 约 1/5 概率段错误，落在 `QMetaObject::activate`）。
  所以 LanWebServer 在 `onReadable` 在途时只把断开的连接记进 `retired_`，
  最外层处理链退完再 `deleteLater`。**新增会跑嵌套循环的 provider 不需要额外
  处理**（入口统一在 `onReadable`），但别在别的信号里直接起嵌套循环。
- `.exe/.msi/.apk` 仍在 provider 里包一层 zip（Chrome 明文 HTTP 拦可执行文件）。
- **zip 包壳的实体不宣传 `Accept-Ranges`**：带 `Range` 进来时包壳不生效，发出去的
  是**原始文件**的那一段，长度与 HEAD 声明的包壳长度对不上。以前照样宣传，页面
  4 路并行拼出一份偏短的文件，只能整个退回浏览器从头再下一遍（进度冲到 75% 归零）。
  所以包壳的 GET / HEAD 都不带这个头，页面走单连接。

## 回归防线（改下载必须跑这三层）

| 层 | 位置 | 断言什么 |
|---|---|---|
| HTTP 契约 | `native/tests/lanweb_test.cpp`（9j/9j2/9k/9k2/9k3、9k4–9k8b、9k9~9k11） | status、Content-Type、`filename*` 中文编码、`Content-Length`、HEAD 无 body、404 是 JSON、404 的原因码（missing / refused）、流式 / Range / **包壳实体不宣传 Range** |
| 路径识别 + 清单合成 | `native/tests/file_refs_test.cpp`（`AgentRMCFileRefsTest`） | **所有宿主的链接写法矩阵**（裸路径 / `file:///` URI / percent 编码 / CommonMark 尖括号目标 / 工作区相对路径 / 中文句读 / 全角括号 / 长扩展名优先 / 去重）；`chatFiles` 的合成（宿主清单在前、逐个核实磁盘、rel / abs 作用域、8 条上限）；`contentTypeFor`；无后缀文件的文件头识别矩阵 |
| 会话投影 | `native/tests/transcript_test.cpp`（`AgentRMCTranscriptTest`） | 宿主「摆出来的文件」挂到下一条 assistant、`project` 取会话头 cwd（DSH 夹具 `dsh_present.zstd`，照真实日志的形状） |
| 真浏览器下载 | `rc_probe/mobile_page_probe.mjs flow` | 服务端清单渲染成文件条（rel / abs 两种作用域）；`page.waitForEvent('download')` 拿到的 **suggestedFilename** 与字节；不存在文件 → 只 toast、不触发下载；**下载进度**一组（单连接 / 探活 / 并行 / 不宣传 Range / 交给浏览器 / 中途断流 / GET 才 404 / 取消 / 排队 / 层级 / 无障碍） |
| 手测冒烟 | 手机 `192.168.x.x:45916/m/` | inbox 文件、工作区产物（含中文名/子目录）、项目外绝对路径、已删除文件、**没有扩展名的产物（如图标包）**、**系统表里没有的扩展名（如 .hwt）** |

`lanweb_test` 的用例是**矩阵式**的：换一种来源（inbox / project / abs）、
换一种名字（中文、空格、带 1.4.7 这种点号）都加一条，而不是只补眼前那一例。

## 图片是「看」不是「下」（用户 2026-11-22）

对话里的图片（`.bubatt.img`）点一下**只弹查看浮层**（`#imgView`），不再直接落盘：
手机上点图的本意几乎总是「放大看看」，直接下载既没看到内容、又多出一个文件。

- 图片气泡**不带** `download` 属性，`onclick` 走 `openImgView(url, name)`——
  长按/中键也不会绕过查看直接下载。
- 浮层里给「保存到手机」，那才走 `saveFile(url)`；下载契约本身一字未改。
- 图片加载失败（文件已删/移走）会退化成文件条，此时点击回到 `saveFile`。
- 非图片附件不受影响：点击仍是下载，行尾照旧写「下载到手机」。

探针断言：`rc_probe/mobile_page_probe.mjs flow` 里的「点图片不会触发下载 /
弹出查看浮层 / 浮层里保存走同一下载契约 / 关闭后浮层隐藏」。

## 产物清单只有一个提取器：页面不许认路径（2026-12-19）

用户：「为何老是优化了一个 Agent 的附件下载，另一个 Agent 的附件就又不行了，
DSH 的附件下载取不到，Qoder 里的 hwt 下载又会自动加 txt 后缀，架构有问题」。

**起因（架构）**：「哪些文件是产物」这件事以前有三套规则各管一段——手机页气泡里
一套 JS 正则（`msgFiles` / `MSG_FILE_RE` / `dlExtOk`）、电脑文件面板另一套、宿主
`present_files` 的结果又各认各的。每个宿主写链接的习惯都不同，修好一种写法就砸中
另一种。这次砸中的是 DSH：它的目录名带全角括号（`孤峰系列（时钟居中）`），正文按
CommonMark 把链接目标写成 `[x](<D:/…（…）/x.mp4>)`；页面正则把 `（` 当边界、又
不认 `<`，切出半截路径 `时钟居中）/孤峰3D/…` → 卡片在、点了必 404（LAN trace
实锤）。另外 `readDsh` 根本没读 `deliverables/presented`，`project` 恒空，工作区
相对路径的产物连补全都补不了。

**现在的分工**（只有一处认路径）：

| 层 | 做什么 | 在哪 |
|---|---|---|
| 会话投影 | 把宿主「摆出来的文件」原样挂到下一条 assistant 消息的 `files`（字符串数组）：jsonl 宿主读 `present_files`，DSH 读 `deliverables/presented` 事件 + `present` 工具入参（相对路径按会话 `cwd` 补全）；DSH 的 `project` 取会话头 `cwd` | `core/SessionTranscript.cpp` |
| 清单合成 | `FileRefs::chatFiles(presented, text, root, scopeRoot)`：presented 在前、正文提到的补在后，**逐个到磁盘核实**（存在、类型可下、不在禁区），工作区内的出 `rel`、项目外的出 `abs`，按真实路径去重，最多 8 条 | `core/FileRefs.cpp`；`MainWindow.cpp` 的 `resolveChatFiles`（聊天页与 LAN `/m/session` 共用） |
| 正文提取 | `FileRefs::mentionedPaths(text, baseDir)`：`file:///` URI（percent 解码）、CommonMark 尖括号目标 `<…>`、裸绝对路径、工作区相对路径（**给了 baseDir 才认**）。中文句读是分隔符，全角括号是路径字符 | `core/FileRefs.cpp` |
| 手机页 | 只渲染 `m.files`（`{name,size,rel}` 或 `{name,size,abs}`）：`rel` 拼 `fpUrl(null, rel)`，`abs` 拼 `fpUrl(null, null, abs)`。**不碰正文** | `core/LanWebServer.cpp` 的 `bubble()` |

`/m/session` 下发的 `project` 就是合成清单时用的根目录——页面拼 `scope=project`
链接时原样带回，两边不会各算各的。解析不出来的文件（不存在 / 类型不许下 /
禁区）不进清单，所以气泡里没有「点了才知道取不到」的卡。

**规矩**：

1. **新宿主、新链接写法 = 给 `mentionedPaths` 加一条规则 + 一份照真实日志抄的
   夹具**（`file_refs_test.cpp` 的写法矩阵、`transcript_test.cpp` 的宿主夹具）。
   不许在页面 JS 里加正则，也不许在别处再写第二个提取器。
2. 夹具用**真实形状**（真机日志里的一段，含全角括号、percent 编码这类细节），
   不要手编一个「看起来像」的。DSH 的那份由 `rc_probe/gen_dsh_present_fixture.py`
   生成到 `native/tests/fixtures/dsh_present.zstd`。
3. 改了提取器要把**所有宿主**的写法跑一遍，不能只验这次报的那个。可执行形式：
   `python rc_probe/filerefs_sweep.py`——把本机 7 个宿主最近会话的 assistant 正文
   导出来（只读），用「改动前的 FileRefs」和「改动后的」各提一遍，逐条对比。
   **回退（旧认得、新不认）必须为 0**，否则退出码 1；新增的逐条看是不是真路径。
   （2026-12-19 那次：9707 条正文，回退 0、新增 13——新增的全是 DSH 的尖括号
   链接和带空格的路径。）
4. 单个会话核对：`AgentRMCTranscriptTest` 设 `AGENTRMC_REAL_DSH=<会话 id>`，读本机
   DSH 库里这个会话，把 project 与每条 assistant 解析后的产物清单打成 JSON
   （夹具是照真实日志抄的，抄得对不对只有真会话能回答）。

写法矩阵（谁在用哪种写法；`AgentRMCFileRefsTest` 每种都有断言）：

| 写法 | 例子 | 谁在用 |
|---|---|---|
| 宿主清单 | `present_files`（Qoder / WorkBuddy）、`deliverables/presented` + `present` 入参（DSH） | 最可靠：排在清单最前 |
| 裸绝对路径 | `D:/ld-bili/out/x.mp4` | 早期回复、正文顺口提到 |
| `file:///` URI | `[成片](file:///D:/ld-bili/out/x.mp4)`，中文常是 percent 编码（`%E5%BF%AB…`），要先解码 | Qoder / WorkBuddy 的绝大多数产物（2026-11-25 扫全库：Qoder 国际版 1005 处、Qoder CN 1289 处、WorkBuddy AI 218 处、WorkBuddy 667 处） |
| CommonMark 尖括号目标 | `[x](<D:/…（时钟居中）/x.mp4>)`——路径含空格或括号时渲染器这么写 | **DSH** |
| 工作区相对路径 | `` `产物/OS8成品/凝蓝_OS8.hwt` `` | WorkBuddy AI（要会话 cwd 才认） |

- 扩展名白名单仍然只放产物类：`.json` 这类配置/数据文件**故意不下**，
  别为了「看起来能下」放宽它。

回归：`AgentRMCFileRefsTest`（写法矩阵 + 清单合成）、`AgentRMCTranscriptTest`
（DSH 夹具：deliverables 挂到下一条 assistant、末尾没正文的挂到最近一条、
`project` 取会话头 cwd）、`mobile_page_probe.mjs flow` 里的「产物文件条 /
项目外产物走 scope=abs / 同一产物只出一张卡」——探针的假服务直接给合成后的
`files` 对象，所以它验的是渲染与链接，**不是**路径识别。

## 没有扩展名的产物：按文件头认（2026-12-12）

用户报「WorkBuddy AI 文件取不到」：点「下载到手机」只弹「取不到这个文件
（可能已移动或删除）」，而文件就在磁盘上。

- **起因**：agent 交付的图标包叫 `icons-OS11边缘折射`——**没有后缀**，内容是 zip
  （30MB）。本机 WorkBuddy AI 库里 6 条 `present_files` 产物全是这种。
  白名单只看扩展名 → 没后缀＝不许下 → 404 → 页面把它报成「已移动或删除」。
- 同一批 `present_files` 里还带着 `.py` / `.csv` / `.html`（本机两套 WorkBuddy
  共 63 条）：页面照样画成「下载到手机」卡，点了也是同一句误导提示。

口径（三层各改一处，**白名单本身没放宽**）：

| 层 | 规则 |
|---|---|
| 类型识别 | `FileRefs::sniffedExt`：**名字不带点**的文件才读前 12 字节认类型（zip / png / jpg / gif / webp / pdf / mp4·mov·m4a / mp3 / wav / ico / 7z / rar）。名字带点的一律不看内容——`x.py` 塞个 zip 照样不许下，`.env` 这类点文件也不走文件头 |
| 服务端 | 磁盘上真实文件的闸门用 `FileRefs::shareableFile`（白名单扩展名 **或** 文件头认得出），`/m/file` 的 project / abs 两个作用域、`/m/file/resolve`、产物面板扫描同一口径。下发名用 `FileRefs::downloadName`：`icons-OS11边缘折射` → `icons-OS11边缘折射.zip`，MIME 也按补上的扩展名给 |
| 手机页 | 不判断类型（`dlExtOk` 已删，2026-12-19）：服务端清单里有的就出卡；`.py`、认不出类型的无后缀文件在合成清单时就被挡在外面，根本不出卡 |

- **文本一律不认**：无后缀的文本里有私钥（`id_rsa`）、配置、源码。bmp / exe
  也不认（`BM`、`MZ` 只有两个字节，太容易撞）。认不出就当「不许下」。
- **拒绝要说真话**：`/m/file` 的 404 分两种——`file_missing`（找不到）与
  `file_refused`（文件在、但类型不许下）。HEAD 探活没有 body，原因放在应答头
  `X-AgentRMC-Error` 里带回页面；页面见到 `file_refused` 直接提示
  「这个文件在电脑上，但不是能下载到手机的类型」，不再走 resolve、不再报
  「已移动或删除」。

回归：`AgentRMCFileRefsTest`（文件头矩阵 + 命名/点文件/文本的拒绝面）、
`lanweb_test` 9k9~9k11（404 原因码与应答头）、`mobile_page_probe.mjs flow`
里的「无后缀产物出卡 / 不可下类型服务端不列 / 下载名补 .zip / 类型不许下时
提示准确且不触发下载」。

## 扩展名在系统表里查不到的文件：类型要自洽（2026-12-19）

用户报「Qoder 里的 hwt 下载又会自动加 txt 后缀」。服务端这边名字、长度、字节
一直是对的（`Content-Disposition` 里就是 `x.hwt`），改名发生在**手机的下载器**里：

- Chromium 内核（桌面 / `net/base/filename_util_internal.cc`）不动已有的扩展名。
- 安卓的下载管理器（AOSP `DownloadProvider` 的 `Helpers`）会把「系统 MIME 表里
  查不到的扩展名」换成**声明的 MIME 类型**对应的扩展名；Chrome 安卓版还会先把
  `text/plain`、`application/octet-stream`、空类型当「通用类型」改写一遍
  （`ChromeDownloadDelegate.remapGenericMimeType`，crbug 40215158）。`.hwt` 在
  系统表里没有登记，服务端声明的又是通用的 `application/octet-stream` → 落盘成
  `x.txt`（或 `.bin`）。
- **只有声明的类型在系统表里查不到对应扩展名时，下载器才留着原扩展名。**

所以 `Content-Type` 由 `FileRefs::contentTypeFor(下载名)` 定，三条规则：

| 情况 | 类型 |
|---|---|
| 表里有的（png / mp4 / zip / docx …） | 与安卓 libcore `mime.types` **登记名一致**的真实类型 |
| 表里没有的扩展名（hwt / hap / hsp / 各种主题包 …） | `application/x-<ext>`（私有类型，系统表查不到扩展名 → 不改名） |
| 没有扩展名 | `application/octet-stream`（这类文件的下载名已按文件头补过扩展名，基本走不到） |

- 表里的登记名不能随手写：`.wav` 是 `audio/x-wav`、`.ico` 是 `image/x-icon`
  这样「系统表里互相认得」才不会被改名；加新类型时对着 libcore 的 `mime.types` 抄。
- **页面自己下的那份也要带同一个类型**：Blob 的类型就是浏览器看到的响应类型。
  4 路并行拼出来的 `new Blob(bufs)` 默认是空类型（＝通用类型），所以 `dlRun`
  把 HEAD 的 `Content-Type` 记在 `job.mime` 上，单连接（XHR 的 blob 自带）和并行
  （显式传）两条路都带上。
- zip 包壳（exe / msi / apk）照旧声明 `application/zip`。
- **改名发生在手机系统的下载器里，本机没法自动验证**：改这块时必须在真机上拿
  `.hwt`（或别的系统表里没有的扩展名）实下一次，看落盘名。

回归：`AgentRMCFileRefsTest` 的 `contentTypeFor` 矩阵（表内类型 / 私有类型 /
无扩展名）。调用点在 `MainWindow::downloadFromDisk`，而 `lanweb_test` 用的是假
provider、**覆盖不到**这条映射——装机后用真服务对一份 `.hwt` 发 HEAD，看
`Content-Type` 是不是 `application/x-hwt`。

## 下载进度浮层（2026-12-13）

用户：「优化局域网附件下载时的进度显示」。改之前：32–256MB 的文件走 4 路并行，
某一路**整段下完**才 `toast('下载中 25%')`——只有 0/25/50/75 四个台阶，中间
toast 还会超时消失；没有速度、剩余时间，也不能取消；32MB 以下和 256MB 以上
页面里干脆没有进度。

现在：页签上方一条浮层（`#dlHud`），一行放完——文件名、`45% · 8.4MB/s · 剩余 8 秒`、
取消，下面一根细进度条。

| 文件 | 怎么下 | 进度 |
|---|---|---|
| ≤ 32MB | 页面单连接 | 按字节报 |
| 32MB–256MB，服务端宣传 `Accept-Ranges` | 页面 4 路并行 Range | 按字节报（四路累加） |
| 32MB–256MB，不宣传 Range（zip 包壳的 exe 等） | 页面单连接 | 按字节报 |
| > 256MB | 交给浏览器下载 | 浮层说一句「文件较大，已交给浏览器下载」，进度看浏览器的 |

- **进度按字节报**：XHR 的 `onprogress`（`responseType='blob'`）。不用 fetch 流：
  字节由网络栈直接写进 Blob，不经 JS 手搬一遍——256MB 的文件手搬等于内存里同时
  放两份。百分比向下取整、封顶 99，没拼完不显示 100%。
- **速度 / 剩余时间**：速度取最近 ~2.5s 的滑动窗口（只看相邻两次进度的瞬时值会
  乱跳）；断流时窗口起点停在断流前，速度自然衰减到 0。剩余时间等采样满 1 秒再报。
- **一次只下一个，其余排队**：4 路已经吃满带宽，几个文件同时下只会让每个都像
  卡住。浮层仍显示当前这个，行尾标「还有 N 个」；同一个文件重复点不排两次队。
- **能取消**：掐断连接（服务端看到客户端断开），不落盘；焦点还给触发的文件行。
  交给浏览器之后没有「取消」——页面掐不断浏览器的下载。
- **250ms 内下完的不亮浮层**：小文件一点就好，闪一下反而像出错。
- **层级**：浮层压在页签上方、盖住输入框上半截；亮着时 toast 自动让到它上方。
  浮层和 toast 的 `z-index` 都要压过图片查看器——以前在查看器里点「保存到手机」，
  文件已删时那句 toast 被黑底整个盖住，等于没报。
- **老内核**：荣耀 / 百度浏览器的内核是 Chrome 97。不定长进度条的滑动段用
  `transform: translateX(%)`，不用 `cqi` / `translate` 属性（97 认不得）；JS 不写
  `?.` / `??`。
- **主题色**：浮层底用 `--panel`（实色面板色）。`rgbaOf()` 以前把十六进制通道的
  下标写成了字符位置（`#171d26` → `23,113,29`），dark 主题下浮层和上浮面板会发绿；
  手机页与桌面页 `WorkWebView.cpp` 各有一份，**同错同改**。

回归：`mobile_page_probe.mjs flow` 的「下载进度」一组（单连接 / 探活 / 并行 /
不宣传 Range / 交给浏览器 / 中途断流 / GET 才 404 / 取消 / 排队 / 层级 / 无障碍），
`lanweb_test` 9k8 / 9k8b（包壳实体不宣传 Range）。截图：`shots dlProgress dlConnecting`。

## 新增下载入口 checklist

1. 链接由 `fpUrl` 生成，`onclick` 接 `saveFile(a.href, a)`（带上文件行，取消后焦点有处可还）。
2. 服务端不需要新路由；若确需新路由，必须复用 `serveDownload`。新路由若另有一套
   「声明的长度」和「Range 切出来的字节」，**不要**宣传 `Accept-Ranges`。
3. 在 `lanweb_test` 加一条对应的 HTTP 契约断言；`mobile_page_probe` 若涉及新入口，
   加一条真实 `download` 事件断言。
4. 手测四种来源各点一次（见上表）。
