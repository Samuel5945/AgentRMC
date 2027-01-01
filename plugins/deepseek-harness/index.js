/**
 * AgentRMC 桌宠联动 —— DeepSeek Harness 版（Host 插件）。
 *
 * 原版插件（plugins/agentrmc-bridge）靠宿主的 hooks 干活：宿主在「等授权 / 等选
 * 方案 / 一轮结束」时 fork 一个 node 脚本，脚本自己发 HTTP 给桌宠。DeepSeek
 * Harness 没有那种 hooks.json，事件是进程内的 Cordis Event，所以这里把同一套
 * 语义换成「Host 插件监听事件 + 注册原生工具」，走的还是同一个本机回环口
 * 127.0.0.1:45915，原生端一行不用改。
 *
 * 事件映射（与原版的对照见 README）：
 *   approval/request       ← PermissionRequest  等工具授权
 *   user-questions/request ← PreToolUse 选方案  等选方案
 *   agent/turn-stopping    ← Stop               一轮结束（念最终回复）
 *   agent/inbox/claimed    ← UserPromptSubmit   新对话开始（归档旧验收）
 *
 * 工具：pet_notify / pet_speak / pet_state / pet_work_update（原版走 MCP stdio，
 * 这里直接注册成 Host 原生工具，省掉一个子进程）。
 *
 * 零依赖：不 import 任何 @deepseek-ai 包，装进哪个 profile 都能加载。
 */

import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { randomUUID } from 'node:crypto';
import { fileURLToPath } from 'node:url';

import { createBridge, resolveSpoolDir } from './lib/bridge.js';
import { trimSentence, trailingQuestion } from './lib/text.js';

const PACKAGE_ROOT = path.dirname(fileURLToPath(import.meta.url));

// 缺省值就是「装在 DeepSeek Harness 里、别的什么都不配」时的正确行为。
// cordis.patch.yml 里的 config 是整块替换：写了哪个字段就用哪个，其余仍走这里。
const DEFAULTS = {
  // AgentBridge 端口，与原版 AGENTRMC_PORT 一致。
  port: 45915,
  // 气泡署名 / 念出来的宿主名。
  agentName: 'DeepSeek Harness',
  // 拉前台的进程映像名：原生端按这个名字精确找窗口。
  raiseExe: 'DeepSeek Harness.exe',
  // 单次 HTTP 超时；超时就落盘等补投，绝不让网络拖住宿主。
  requestTimeoutMs: 1500,
  // 离线补投目录；空 = %APPDATA%\LIG\AgentRMCNative（与原版同一个文件）。
  spoolDir: '',
  // 四类自动提醒的开关。
  notifyApproval: true,
  notifyQuestion: true,
  notifyTurnStart: true,
  notifyStop: true,
  // 回合内活动回声（progress）：长思考轮里把「思考中/调用工具/生成回复」刷进
  // 已有卡，RMC 不再只剩「静默 N 分」；无卡不动、永不出声。--/配置可关。
  notifyProgress: true,
  // 一轮结束时把最终回复念出来（取不到就退回通用文案）。
  speakFinalReply: true,
  // 注册 pet_* 工具与 agentrmc-pet skill。
  registerTools: true,
  registerSkill: true,
  // 定向派发通道：轮询原生端取件 → agent.followup() 注入 → ack 回执。
  dispatch: true,
  // 停止生成 / 插话通道（2026-11-20）：原生端下发 → 本插件取件 →
  // agent.cancel()（与 DSH 自己的停止同入口）/ agent.steer()（插进当前这轮）→
  // ack。与 dispatch 分开排：派发＝新的一轮，这两件＝动正在跑的这一轮。
  control: true,
  // 会话级模型切换（2026-11-21）：本插件把可切目录推给原生端（POST /models），
  // 原生端下发切换件（GET /model/pending）→ agent.model.select() → ack。
  // 走 agent.model.select 而不是 sessionController.selectModel：后者会顺手把
  // 「默认模型」也写进 profile patch，用户在 RMC 里切一次会改掉 DSH 新会话的
  // 默认（用户 2026-11-21 裁决：不碰默认）。
  modelSwitch: true,
  // 目录重推周期。目录本身由 llm/adapters-updated、llm/models-updated 等事件
  // 驱动即时重推，这个周期只是兜底（事件丢了/宿主版本没发）。
  modelReportMs: 60000,
  // 活会话/运行态上报：原生端据此把「宿主里没打开的会话」标出来、把聊天页的
  // 发送键切成「停止」。只报 id 与 running 状态，不碰会话内容。
  liveReport: true,
  liveReportMs: 5000,
  // 宿主任务通道（2026-12-20，参考 dsh-go 的做法）：原生端下发四类活——建会话
  // （目录 / 预设 / 模型 / 首条消息）、按目录列技能、开关 / 测试 / 重启 MCP、
  // 浏览目录；本插件在进程内调宿主服务后 ack。另把预设 / MCP / 工作区清单
  // 推给原生端（POST /task/catalog），页面据此画「新建任务」面板。
  newTask: true,
  taskReportMs: 30000,
  // B3 授权内联答（opt-in，默认关）：开启后插件成为 approval/request 瀑布的
  // 独占应答者——授权改由 RMC 聊天页允许/拒绝，桌面 Web UI 的授权卡不再弹。
  // 默认关保持安全只读（进程内无按 id 应答口，硬抢瀑布会卡住授权）。
  approvalInline: false,
  // 提问内联答·独占模式（opt-in，默认关）：开启后插件用 **prepend** 抢在桌面 GUI
  // 的转发器之前 hold 住 user-questions/request 瀑布，提问改由 RMC 聊天页/桌宠卡
  // 作答，答案**当轮**回给工具调用（真同步），桌面 Web UI 提问卡不再弹。
  // 默认关：不做应答者，答案只能走 steer 旁路（那条路对 legacy 提问救不了——
  // 工具调用正卡在瀑布上，steer 的用户消息要等下一步边界才被认领）。
  // 两道安全门见 questionHoldTimeoutMs 与 nativeAlive()。
  questionInline: false,
  // hold 提问的兜底时长：到点还没等到 RMC 的答案就 next() 放行给桌面 GUI 的
  // 转发器（这时 GUI 提问卡才弹），绝不把工具调用挂死。RMC 之后再答会落到
  // steer 旁路（变成一条普通用户消息，不会重复扣卡）。
  questionHoldTimeoutMs: 180000,
  // hold 授权的兜底时长：同理——到点放行给桌面 GUI（授权卡这时才弹），
  // 绝不把工具调用挂死。
  approvalHoldTimeoutMs: 180000,
  // 只打印将要发送的 payload，不真发（排查用；与 AGENTRMC_DRY_RUN=1 等价）。
  dryRun: false,
};

function readPackageVersion() {
  try {
    const text = fs.readFileSync(path.join(PACKAGE_ROOT, 'package.json'), 'utf8');
    return String(JSON.parse(text).version || '').trim();
  } catch {
    // 版本读数缺失绝不能拖垮提醒本身。
    return '';
  }
}

const PLUGIN_VERSION = readPackageVersion();

function asBool(value, fallback) {
  if (typeof value === 'boolean') return value;
  if (value === undefined || value === null || value === '') return fallback;
  const text = String(value).trim().toLowerCase();
  if (text === 'false' || text === '0' || text === 'no' || text === 'off') return false;
  if (text === 'true' || text === '1' || text === 'yes' || text === 'on') return true;
  return fallback;
}

function asText(value, fallback) {
  const text = value === undefined || value === null ? '' : String(value).trim();
  return text || fallback;
}

function asPort(value, fallback) {
  const port = Number(value);
  return Number.isInteger(port) && port > 0 && port < 65536 ? port : fallback;
}

function asDuration(value, fallback) {
  const ms = Number(value);
  return Number.isFinite(ms) && ms > 0 ? ms : fallback;
}

/** config 没有 schema 校验（本插件不导出 schemastery 的 Config），所以在这里兜底。 */
function normalizeConfig(raw) {
  const input = raw && typeof raw === 'object' ? raw : {};
  const dryRun =
    process.env.AGENTRMC_DRY_RUN === '1' || asBool(input.dryRun, DEFAULTS.dryRun);
  return {
    port: asPort(input.port, asPort(process.env.AGENTRMC_PORT, DEFAULTS.port)),
    agentName: asText(input.agentName, DEFAULTS.agentName),
    raiseExe: asText(input.raiseExe, DEFAULTS.raiseExe),
    requestTimeoutMs: asDuration(input.requestTimeoutMs, DEFAULTS.requestTimeoutMs),
    spoolDir: resolveSpoolDir(asText(input.spoolDir, process.env.AGENTRMC_SPOOL_DIR || '')),
    notifyApproval: asBool(input.notifyApproval, DEFAULTS.notifyApproval),
    notifyQuestion: asBool(input.notifyQuestion, DEFAULTS.notifyQuestion),
    notifyTurnStart: asBool(input.notifyTurnStart, DEFAULTS.notifyTurnStart),
    notifyStop: asBool(input.notifyStop, DEFAULTS.notifyStop),
    notifyProgress: asBool(input.notifyProgress, DEFAULTS.notifyProgress),
    speakFinalReply: asBool(input.speakFinalReply, DEFAULTS.speakFinalReply),
    registerTools: asBool(input.registerTools, DEFAULTS.registerTools),
    registerSkill: asBool(input.registerSkill, DEFAULTS.registerSkill),
    dispatch: asBool(input.dispatch, DEFAULTS.dispatch),
    control: asBool(input.control, DEFAULTS.control),
    modelSwitch: asBool(input.modelSwitch, DEFAULTS.modelSwitch),
    modelReportMs: asDuration(input.modelReportMs, DEFAULTS.modelReportMs),
    liveReport: asBool(input.liveReport, DEFAULTS.liveReport),
    liveReportMs: asDuration(input.liveReportMs, DEFAULTS.liveReportMs),
    newTask: asBool(input.newTask, DEFAULTS.newTask),
    taskReportMs: asDuration(input.taskReportMs, DEFAULTS.taskReportMs),
    approvalInline: asBool(input.approvalInline, DEFAULTS.approvalInline),
    questionInline: asBool(input.questionInline, DEFAULTS.questionInline),
    questionHoldTimeoutMs: asDuration(
      input.questionHoldTimeoutMs,
      DEFAULTS.questionHoldTimeoutMs,
    ),
    approvalHoldTimeoutMs: asDuration(
      input.approvalHoldTimeoutMs,
      DEFAULTS.approvalHoldTimeoutMs,
    ),
    dryRun,
  };
}

function warn(message) {
  console.error('[agentrmc-bridge] ' + message);
}

/** 工具输出统一渲染成一段文本；schema 用空表（不受约束的 JSON），由注册处校验。 */
function renderText(_args, value) {
  return [{ type: 'text', text: typeof value === 'string' ? value : JSON.stringify(value) }];
}

function makeTool(spec) {
  const required = Array.isArray(spec.required) ? spec.required : [];
  return {
    name: spec.name,
    description: spec.description,
    parameters: {
      type: 'object',
      properties: spec.properties || {},
      ...(required.length ? { required } : {}),
      additionalProperties: false,
    },
    output: { schema: {}, render: renderText },
    // 四个工具都是互不依赖的 HTTP 调用，可以和别的工具并行。
    isConcurrencySafe: () => true,
    timeoutMs: 5000,
    // exec 里有调用它的 Agent：session_id 要从这里拿——hook 的 payload 天生带
    // session_id，工具调用没有，只能靠 exec 补，否则工具建的工单没有会话归属，
    // 宿主下一轮新对话时「归档旧验收」就找不到它。
    async execute(args, exec) {
      return spec.execute(args && typeof args === 'object' ? args : {}, exec || {});
    },
  };
}

const SKILL_NAME = 'agentrmc-pet';
const SKILL_DESCRIPTION =
  '与 AgentRMC 桌宠交互：汇报任务阶段进度、让桌宠出声说一句话、查询桌宠状态。' +
  '当用户要求「告诉桌宠 / 让桌宠说 / 汇报进度 / 桌宠在不在」，' +
  '或长任务想在桌宠上留非阻塞提示时使用。注意：等授权、等选方案、等你回话' +
  '（回复以问句收尾）、一轮结束四类提醒' +
  '由插件自动完成，不要用工具重复发。';

// 第二个技能：Agent 专用指针（指给用户看 / 真点一下，不动系统鼠标）。
// 和 pet 技能分开注册：它是另一件事，描述里不该混进「桌宠」的触发词。
const CURSOR_SKILL_NAME = 'agent-cursor';
const CURSOR_SKILL_DESCRIPTION =
  '用 AgentRMC 的「Agent 专用指针」把要操作的位置指给用户看、并真点击，' +
  '全程不移动用户的系统鼠标。当需要指着屏幕上某处说明、演示 GUI 操作、' +
  '点按钮/菜单/列表项，或用户抱怨「Agent 一动手我就用不了鼠标」时使用。' +
  '工具是 cursor_point（坐标用物理像素）。';

/** 读 skill 正文：去掉 SKILL.md 的 YAML frontmatter（元数据已经在 description 里）。 */
function readSkillBody(name = SKILL_NAME) {
  try {
    const text = fs.readFileSync(
      path.join(PACKAGE_ROOT, 'skills', name, 'SKILL.md'),
      'utf8',
    );
    return text.replace(/^---\r?\n[\s\S]*?\r?\n---\r?\n/, '').trim();
  } catch {
    return '';
  }
}

/**
 * Host 插件入口。
 * @param {object} ctx Cordis 上下文。
 * @param {object} [rawConfig] cordis.patch.yml 里那一行的 config。
 */
export function apply(ctx, rawConfig) {
  const config = normalizeConfig(rawConfig);
  const bridge = createBridge({
    port: config.port,
    spoolDir: config.spoolDir,
    timeoutMs: config.requestTimeoutMs,
    dryRun: config.dryRun,
    log: warn,
  });

  // 只有 debug 场景才需要每条的判定来源；正常运行时闭嘴。
  if (config.dryRun) {
    warn(
      'dry run | bridge 127.0.0.1:' +
        config.port +
        ' | host ' +
        config.agentName +
        ' | raise ' +
        (config.raiseExe || '(空)') +
        ' | spool ' +
        config.spoolDir,
    );
  }

  /** 拼一条 /notify 的 payload（字段名与原生端 AgentBridge.h 对齐）。 */
  function payloadFor(entry) {
    const payload = { event: entry.event, title: config.agentName, message: entry.message || '' };
    if (entry.speech) payload.speech = entry.speech;
    if (config.raiseExe) payload.raise = config.raiseExe;
    if (entry.sessionId) payload.session_id = String(entry.sessionId);
    if (entry.project) payload.project = String(entry.project);
    if (entry.eventId) payload.event_id = String(entry.eventId);
    // 推了请求卡的事件带 bubble:false：气泡收敛进卡里，不弹第二个浮层。
    if (entry.bubble === false) payload.bubble = false;
    if (PLUGIN_VERSION) payload.plugin_version = PLUGIN_VERSION;
    return payload;
  }

  function send(entry) {
    try {
      bridge.notify(payloadFor(entry));
    } catch (error) {
      // 通知是锦上添花，绝不能挡住会话。
      warn('notify failed: ' + (error && error.message));
    }
  }

  /** 会话 id：工具调用没有 hook 那样的 payload，只能从 exec.agent 取。 */
  function sessionOf(agent) {
    return agent && agent.id ? String(agent.id) : '';
  }

  /** 会话 id（从 Session 对象取；不同版本字段名不一样，两个都试）。 */
  function sessionIdOf(session) {
    if (!session) return '';
    const id = session.id || (session.header && session.header.id) || '';
    return id ? String(id) : '';
  }

  /** 会话工作目录：给原生端的「待我处理」分组用，取不到就空着。 */
  function projectFor(session) {
    try {
      if (!session) return '';
      const workingDirectory =
        typeof ctx.get === 'function' ? ctx.get('workingDirectory') : undefined;
      const directory =
        workingDirectory && typeof workingDirectory.get === 'function'
          ? workingDirectory.get(session)
          : '';
      return typeof directory === 'string' ? directory : '';
    } catch {
      return '';
    }
  }

  // B3 授权内联答的 waiter 表。声明放在 trackRequest 之前：后者（会话事件
  // 监听）要用它把 approval/asked 的 UUID 关联到瀑布按 callId 挂的 waiter 上。
  // `${sid}|${callId}` -> { finish }
  const approvalWaiters = new Map();
  // `${sid}|${approvalUuid}` -> waiter entry（两个 id 不同源，见下方注释）
  const approvalAlias = new Map();

  function projectOf(agent) {
    return projectFor(agent && agent.session);
  }

  // —— 助手流：攒「这一轮最后说了什么」 ——
  // 原版从宿主 transcript 文件里捞最后一条 assistant；DSH 的等价物是
  // agent/assistant-stream。只认 committed 的 assistant/message（即最后一条不带
  // 工具调用的回复），中间的阶段性输出不会被念出来。
  const liveStreams = new Map(); // agentId -> { attemptId, parts: Map<index, text> }
  const lastReply = new Map(); // agentId -> 本轮最后一段正文
  const lastTurnStarted = new Map(); // agentId -> 已上报过的 turn

  // —— 回合内活动回声（2026-11-19，与 OpenSquilla 桥同款）——
  // 长思考轮里 DSH 界面有流，RMC 只剩「静默 N 分」。进行中的活动翻译成
  // progress：有卡刷文案 + 重置静默计时，无卡原生端静默丢（裁决 2 延伸），
  // 永不出声。换文案最少 8s，没新动静每 45s 续一次命（带已运行时长）。
  const PROGRESS_LABEL_MS = 8000;
  const PROGRESS_REFRESH_MS = 45000;
  // 长轮补卡门槛：跑过这个时长还查不到该会话的活卡（直接在 DSH 里开聊的
  // 长思考轮），用主动上报口径长一张 working 卡；短对话碰不到，裁决 2 不变。
  const PROGRESS_CREATE_AFTER_MS = 120000;
  const turnActivity = new Map(); // agentId -> {label, startedAt, lastSentAt, dirty, project}
  function activityDur(ms) {
    const s = Math.max(0, Math.round(ms / 1000));
    if (s < 60) return s + ' 秒';
    const m = Math.floor(s / 60);
    if (m < 60) return m + ' 分 ' + (s % 60) + ' 秒';
    return Math.floor(m / 60) + ' 小时 ' + (m % 60) + ' 分';
  }
  function maybeSendProgress(id) {
    const a = turnActivity.get(id);
    if (!a) return;
    // 先对账再续命：回合已经死了就收摊，哪怕 sweep 还在按时敲门。
    if (!turnStillRunning(id)) {
      turnActivity.delete(id);
      return;
    }
    if (!config.notifyProgress) return;
    const now = Date.now();
    const gap = a.dirty ? PROGRESS_LABEL_MS : PROGRESS_REFRESH_MS;
    if (now - a.lastSentAt < gap) return;
    a.dirty = false;
    a.lastSentAt = now;
    const text = config.agentName + '：' + a.label + ' · 已 ' + activityDur(now - a.startedAt);
    // progress 是瞬时态：bridge.notify 失败内部自会落盘/告警，不挡会话。
    send({ event: 'progress', message: text, sessionId: id, project: a.project || '' });
    if (now - a.startedAt >= PROGRESS_CREATE_AFTER_MS && now - (a.checkedAt || 0) > 60000) {
      // 长轮补卡前先查账（bridge 侧判，原生零改动）：有活卡就不插——回声会
      // 刷它自己那条链；确实什么都没有才用 /work-items/update 建一张 working。
      a.checkedAt = now;
      (async () => {
        try {
          const res = await callBridge('/work-items');
          const j = JSON.parse((res && res.body) || '{}');
          if ((j.items || []).some((x) => x.session_id === id && !x.done)) return;
          await callBridge('/work-items/update', {
            stage: 'progress', title: config.agentName, agent_exe: config.raiseExe || '',
            raise: config.raiseExe || '', session_id: id, project: a.project || '', message: text,
          });
        } catch { /* 查不到账就不补，别拿猜测刷库 */ }
      })();
    }
  }
  // 回合真身对账（2026-11-21）：模型出错 / 用户停止 / 会话被删的收尾都不发
  // turn-stopping（宿主只在正常完成的步边界发它），status 已经翻回 idle，
  // 账本却还挂着——sweep 会把「生成回复中 · 已 N 分」永远续下去，原生端那张
  // working 卡就永远不会静默/收口（用户报的「模型出错后一直显示进行中」）。
  // agents.list() 是「这一轮还活着吗」的唯一权威：人没了（会话删除）或不在
  // 跑的回合直接收摊。服务缺位 / 列失败（老宿主、测试假 ctx）没有真身可对，
  // 返回 true 保持旧行为，绝不因为对不了账就误杀真回合。
  function turnStillRunning(id) {
    let agents = null;
    try {
      agents = ctx.get('agents');
    } catch {
      return true;
    }
    if (!agents || typeof agents.list !== 'function') return true;
    let list = null;
    try {
      list = agents.list() || [];
    } catch {
      return true;
    }
    for (const agent of list) {
      if (agent && String(agent.id) === id) {
        return agent.status === 'running';
      }
    }
    return false;  // 人没了 = 会话已删除 / 已销毁
  }
  function setActivity(id, label, project) {
    if (!id) return;
    const now = Date.now();
    const a = turnActivity.get(id);
    if (a && a.label === label) return; // 重复 delta：续命交给 sweep
    if (a) {
      a.label = label;
      a.dirty = true;
      if (project) a.project = project;
    } else {
      turnActivity.set(id, { label, startedAt: now, lastSentAt: now, dirty: true, project: project || '' });
    }
    maybeSendProgress(id);
  }

  // —— B1：待答请求跟踪（只读展示用）——
  // 授权（approval/asked→decided）与提问（ask_user_question→tool/result/reply）的
  // 当前待答集，按会话攒，变化即推给原生端 /requests，聊天页据此渲染卡片。
  // 这里只「看」不「答」（应答是 B2/B3），不碰 waterfall，零风险。
  const pendingRequests = new Map(); // sessionId -> Map(requestId -> request)
  function pushRequests(session) {
    const sid = sessionIdOf(session);
    if (!sid) return;
    const byId = pendingRequests.get(sid);
    bridge.post('/requests', {
      exe: config.raiseExe || '',
      session_id: sid,
      project: projectFor(session),
      requests: byId ? [...byId.values()] : [],
    }).catch(() => {});  // 原生没开就静默；变化/定时再推
  }
  // 「等你选方案」带上题干：气泡只有一句泛话时，人得切回窗口才知道要拍什么板。
  // 题干就在 ask_user_question 的 arguments.questions[0].question 里，截 40 字；
  // 解析不出（形状变了 / arguments 不是合法 JSON）退回泛化文案。
  const QUESTION_STEM_CAP = 40;
  function questionStemOf(data) {
    let args = data && data.arguments;
    if (typeof args === 'string') {
      try { args = JSON.parse(args); } catch { return ''; }
    }
    const qs = args && Array.isArray(args.questions) ? args.questions : [];
    const text = String((qs[0] && (qs[0].question || qs[0].header)) || '')
      .replace(/\s+/g, ' ').trim();
    if (!text) return '';
    return text.length > QUESTION_STEM_CAP
      ? text.slice(0, QUESTION_STEM_CAP - 1) + '…'
      : text;
  }
  function trackRequest(session, type, data) {
    const sid = sessionIdOf(session);
    if (!sid) return;
    let byId = pendingRequests.get(sid);
    const ensure = () => {
      if (!byId) { byId = new Map(); pendingRequests.set(sid, byId); }
      return byId;
    };
    let changed = false;
    if (type === 'approval/asked' && data.id) {
      ensure().set(data.id, { kind: 'approval', id: data.id,
        toolName: String(data.toolName || ''), reason: String(data.reason || ''),
        answerable: !!config.approvalInline });
      changed = true;
      // 把瀑布挂的 waiter（按 callId）关联到这个 approval UUID：RMC 应答带的是
      // UUID，瀑布只给 callId，两个 id 不同源（2026-11-16 真机实测）。
      const askCallId = data.callId || data.subCallId;
      if (askCallId) {
        const entry = approvalWaiters.get(sid + '|' + askCallId);
        if (entry) approvalAlias.set(sid + '|' + data.id, entry);
      }
    } else if (type === 'approval/decided' && data.id) {
      if (byId && byId.delete(data.id)) changed = true;
      const decided = approvalAlias.get(sid + '|' + data.id);
      if (decided) approvalAlias.delete(sid + '|' + data.id);
      approvalWaiters.delete(sid + '|' + data.id);
      if (data.callId) approvalWaiters.delete(sid + '|' + data.callId);
    } else if ((type === 'tool/call' || type === 'tool/ptc-dispatch') &&
               data.name === 'ask_user_question') {
      const callId = data.callId || data.subCallId;
      let questions = [];
      try {
        const args = typeof data.arguments === 'string'
          ? JSON.parse(data.arguments) : (data.arguments || {});
        questions = (args.questions || []).map((q) => ({
          id: q.id, question: q.question || '', header: q.header || '',
          options: (q.options || []).map((o) => ({
            label: o.label || '', description: o.description || '' })),
          multi_select: !!q.multi_select,
        }));
      } catch (e) { /*  arguments 解析失败仍记一个空提问卡 */ }
      if (callId) {
        ensure().set(callId, { kind: 'question', id: callId, questions, answerable: true });
        changed = true;
      }
    } else if (type === 'tool/result') {
      const callId = data.message && data.message.toolCallId;
      if (callId && byId && byId.get(callId) &&
          byId.get(callId).kind === 'question') {
        byId.delete(callId);
        changed = true;
      }
      questionWaiters.delete(sid);  // 题已结（别处答/取消），独占 waiter 清账
    } else if (type === 'user/message' && data.source &&
               data.source.kind === 'user-question-reply') {
      const callId = data.source.callId;
      questionWaiters.delete(sid);
      if (callId && byId && byId.delete(callId)) changed = true;
    }
    if (changed) pushRequests(session);
  }
  // 会话 id → session：应答落账后重推该会话请求集要拿原始 session（同对象）。
  // session/event 是 global 监听、所有 (session, event) 都路过，顺手建索引；
  // agent/disposed 清账（无事件可挂）。
  const sessionsById = new Map();

  // B2：内联应答。
  //
  // 谁在 user-questions/request 瀑布链上靠前，谁就能独占这道提问：桌面 GUI 的
  // 转发器（dsh-api-remotes 把这条瀑布转发给浏览器）是普通 ctx.on，一旦轮到它
  // 就把请求塞进远程队列、**不再 next()**（GUI 提问卡因此弹出，答案在浏览器里给）。
  // 插件要抢在它前面，靠的是 `{ prepend: true }`——cordis register() 里
  // `options.prepend ? unshift : push`，与注册先后无关（2026-11-16 读包核实：
  // cordis/lib/types/events.js 的 register、dsh-scope 的 scopeTarget——未打
  // scope 标签的监听器一定放行，所以 questionInline 抢不到不是 scope 问题，是顺序）。
  //
  // 直答路（2026-11-14 读包核实官方 answer 的落点）：一条
  // source.kind="user-question-reply" 的用户消息 steer 进 agent——Web UI 卡片
  // 经投影监听同一事件收卡，agent 认领 reply 当作 ask_user_question 的答复。
  // 官方 uq.answer() 只认 continued 态（timed 提问超时后才有），legacy 提问的
  // fold 不跟踪 → 自己 steer 同形消息；重复答案先查 inbox（官方 REPLY_QUEUED 同款判据）。
  //
  // 旧版这里还有一条「① 有 timed wait 就 wait.completion.resolve(batch)」——
  // 2026-11-16 读包核实那是**无效**的：TimedQuestionWait.completion 只是 wait
  // 自己的结束信号（close() 里 resolve，`done` 给 NO_PROVIDER 分支 await），
  // 答案通道只有 ask() 派发的 waterfall。留着它会把答案吞掉还回 ok:true
  // （原生端显示已答、会话其实还在等），所以整条删掉，改走下面的官方 answer。
  //
  /** ctx.userQuestions：宿主 compose 期把服务实例挂到 ctx 上；兼容多种拿法。 */
  function userQuestionsOf() {
    return ctx.userQuestions ||
      (ctx.get ? ctx.get('userQuestions') : undefined) ||
      (ctx.services ? ctx.services.userQuestions : undefined);
  }
  // —— 原生端活性：决定要不要 hold 提问 ——
  // 提问一旦 hold 住，只有 RMC 能答（GUI 卡被我们挡在后面），所以「桌宠在不在」
  // 必须先确认，否则提问会永久挂住。活性信号只取**轮询成功**记账（应答轮询 1.2s
  // 一发、派发轮询 1.5s 一发），不做现场探测：hold 的注册必须是同步的，一旦在
  // 瀑布里等一次网络往返，原生端抢在那几毫秒里送回来的答案就会因为「还没有
  // waiter」被当成旁路答案丢掉。桌宠不在线时轮询不会成功，缓存自然过期 → 不 hold。
  const NATIVE_ALIVE_MS = 15000;
  let nativeAliveAt = 0;
  function markNativeAlive() { nativeAliveAt = Date.now(); }
  function nativeAlive() { return Date.now() - nativeAliveAt < NATIVE_ALIVE_MS; }
  // 提问·独占模式（questionInline）：插件 hold 住 user-questions/request 瀑布，
  // 桌面 GUI 拿不到请求→提问卡不弹→RMC 的答案当轮回给工具调用（真同步、无残留）。
  // 按会话攒 waiter（legacy 提问的 waterfall request 不带 callId，只能用问题 id
  // 配）。同一会话可能同时 hold 多道题（桌宠现在是待答队列，多张卡都能答），
  // 所以这里是**列表**：答复批里 answers[].id 就是提问的 question id，用它配对，
  // 配不上才退回「只有一条就用它」的老行为。
  const questionWaiters = new Map(); // sid -> [{ finish, ids:Set }]
  function pickQuestionWaiter(sessionId, answers) {
    const list = questionWaiters.get(sessionId);
    if (!list || !list.length) return null;
    const ids = (answers || []).map((answer) => answer && answer.id).filter(Boolean);
    if (ids.length) {
      const exact = list.find((entry) => ids.every((id) => entry.ids.has(id)));
      if (exact) return exact;
    }
    return list.length === 1 ? list[0] : null;
  }
  if (config.questionInline && typeof ctx.on === 'function') {
    ctx.on('user-questions/request', (request, next) => {
      const sid = request && request.agent && request.agent.id;
      if (!sid) return next();
      if (!nativeAlive()) return next();  // 桌宠不在线：让给 GUI 转发器（同步判断）
      return new Promise((resolve) => {
        let settled = false;
        let timer;
        const entry = {
          finish: null,
          ids: new Set((request.questions || []).map((q) => q && q.id).filter(Boolean)),
        };
        const release = () => {
          // 只删自己的那条：同一会话多题并存时别把别人的 waiter 误删。
          const list = questionWaiters.get(sid);
          if (list) {
            const at = list.indexOf(entry);
            if (at >= 0) list.splice(at, 1);
            if (!list.length) questionWaiters.delete(sid);
          }
          clearTimeout(timer);
          if (request.signal) request.signal.removeEventListener('abort', onAbort);
        };
        // 三种收场都只走一次：RMC 答案 / 取消 / 兜底超时（后两者 next() 放行给 GUI）。
        const finish = (value) => {
          if (settled) return;
          settled = true;
          release();
          resolve(value);
        };
        entry.finish = finish;
        const onAbort = () => finish(next());
        timer = setTimeout(() => finish(next()), config.questionHoldTimeoutMs);
        const list = questionWaiters.get(sid) || [];
        list.push(entry);
        questionWaiters.set(sid, list);
        if (request.signal) {
          if (request.signal.aborted) return onAbort();
          request.signal.addEventListener('abort', onAbort, { once: true });
        }
      });
    }, { prepend: true });
  }
  async function answerQuestion(sessionId, callId, answers) {
    const batch = { answers: answers || [] };
    // ⓪ 独占模式：直接 resolve 插件 hold 住的瀑布——答案当轮回给工具调用，
    // GUI 提问卡根本没弹（无「旁路答完 GUI 卡残留」）。同会话多道题并存时按
    // 问题 id 配对，别把 A 的答案塞给 B。
    if (config.questionInline) {
      const w = pickQuestionWaiter(sessionId, batch.answers);
      if (w) {
        w.finish(batch);
        return { ok: true };
      }
      // 没 hold 住（活性门没过 / 已超时放行 / 注册时序）→ 落回下面旁路。
    }
    // ① 主路：steer user-question-reply（与官方 answer 同形同落点）。
    try {
      const agents = ctx.get('agents');
      const agent = agents && agents.get(sessionId);
      if (!agent) {
        return { ok: false, error: '会话不在活表里（未打开？），未应答' };
      }
      if (typeof agent.steer !== 'function' || !agent.inbox) {
        return { ok: false, error: 'Agent 接口不认识（DSH 版本变了？），未应答' };
      }
      // ①-a timed 提问超时后处于 continued 态：官方 answer 是正路（它自己 steer
      // 一条同形消息并记账 REPLY_QUEUED）。legacy 提问 fold 不跟踪 → 返回 false，
      // 落到 ①-b 手搓的同一形态。
      const uq = userQuestionsOf();
      if (uq && typeof uq.answer === 'function') {
        try {
          if (uq.answer(agent, callId, batch)) return { ok: true };
        } catch (e) {
          const code = e && e.code;
          if (code === 'REPLY_QUEUED') {
            return { ok: false, error: '这条回答已经在路上了（别重复提交）' };
          }
          if (code === 'BAD_ANSWER') {
            return { ok: false, error: '答案条目和提问对不上：' + ((e && e.message) || e) };
          }
          // 其它（版本不符等）→ 落回 ①-b。
        }
      }
      // ①-b 手搓直答：重复答案先查 inbox（官方 REPLY_QUEUED 同款判据）。
      const queued = (m) => m && m.source && m.source.kind === 'user-question-reply' &&
        m.source.callId === callId;
      const inTurn = agent.inbox.nextTurn && agent.inbox.nextTurn.some(queued);
      const inStep = agent.inbox.nextStep && agent.inbox.nextStep.some(queued);
      if (inTurn || inStep) {
        return { ok: false, error: '这条回答已经在路上了（别重复提交）' };
      }
      const payload = {
        kind: 'answer_to_pending_question',
        tool: 'ask_user_question',
        callId,
        answers: batch.answers,
      };
      // 带上问题原文（照 Web UI 的 reply 内容形）；拿不到也照送，答案里有 id。
      try {
        const continued = uq && typeof uq.continued === 'function'
          ? uq.continued(agent) : undefined;
        const entry = Array.isArray(continued)
          ? continued.find((q) => q.callId === callId) : undefined;
        if (entry && entry.questions) payload.questions = entry.questions;
      } catch (e) { /* 问题原文可选 */ }
      agent.steer({
        id: randomUUID(),
        role: 'user',
        content: [{ type: 'text', text: JSON.stringify(payload) }],
        source: { kind: 'user-question-reply', callId, outcome: 'answered' },
      });
      return { ok: true };
    } catch (e) {
      return { ok: false, error: '应答失败：' + ((e && e.message) || e) };
    }
  }
  // B3 授权内联答（opt-in 独占）：进程内 Cordis approval 服务只有 request()、
  // 无按 id 应答口；桌面 GUI 自己是 approval/request 瀑布的转发者/应答者。开启
  // approvalInline 后插件用 **prepend** 抢在转发器前面 hold 住请求，等 RMC
  // 聊天页的允许/拒绝（pull 模型成立——我们是应答者，答案何时到都能 resolve），
  // 桌面 GUI 授权卡不再弹。默认关＝不注册，保持安全只读。
  //
  // 2026-11-16：这里原来也是普通 ctx.on，跟 questionInline 同一个病——排在 GUI
  // 转发器后面就永远轮不到，卡片照样弹（那是 approval/asked 会话事件推的），
  // 点「允许」却因为插件没 hold 而找不到 waiter → 看着就是「点了没反应」。
  // 现在与提问同构：prepend + 活性门 + 兜底超时。
  //
  // 另一个更硬的坑（同日真机实测）：瀑布 request 的字段只有
  // agent/toolName/callId/reason/displayReason/signal，**根本没有 id**；而
  // approval/asked 事件与 RMC 应答用的是另一个 approval UUID。以前直接读
  // request.id 拿到空串 → 一路 return next() 放行 → waiter 永远建不起来。
  // 现在按 callId 挂 waiter，再用 approval/asked 的 callId 把 UUID 关联过来。
  if (config.approvalInline && typeof ctx.on === 'function') {
    ctx.on('approval/request', (request, next) => {
      const sid = request && request.agent && request.agent.id;
      const callId = request && request.callId;
      const id = (request && request.id) || callId;
      if (!sid || !id) return next();
      if (!nativeAlive()) return next();  // 桌宠不在线：让给 GUI 转发器（同步判断）
      return new Promise((resolve) => {
        let settled = false;
        let timer;
        const key = sid + '|' + id;
        const entry = { finish: null, callId: callId || '', sid };
        const release = () => {
          if (approvalWaiters.get(key) === entry) approvalWaiters.delete(key);
          for (const [ak, av] of approvalAlias) {
            if (av === entry) approvalAlias.delete(ak);
          }
          clearTimeout(timer);
          if (request.signal) request.signal.removeEventListener('abort', onAbort);
        };
        // 三种收场都只走一次：RMC 裁决 / 取消 / 兜底超时（超时 next() 放行给 GUI）。
        const finish = (value) => {
          if (settled) return;
          settled = true;
          release();
          resolve(value);
        };
        entry.finish = finish;
        const onAbort = () => finish('cancelled');
        timer = setTimeout(() => finish(next()), config.approvalHoldTimeoutMs);
        approvalWaiters.set(key, entry);
        if (request.signal) {
          if (request.signal.aborted) return onAbort();
          request.signal.addEventListener('abort', onAbort, { once: true });
        }
      });
    }, { prepend: true });
  }
  async function answerApproval(sessionId, approvalId, outcome) {
    if (!config.approvalInline) {
      return { ok: false, error: '授权内联答未开启（approvalInline=false），请回电脑应答' };
    }    // 三种取法，覆盖两个 id 空间：
    //   ① 直接命中 callId（approval/asked 的 callId 与瀑布 request.callId 同源）
    //   ② 命中 approval/asked 的 UUID 别名（trackRequest 关联过）
    //   ③ 同会话只有一个在等的授权 → 就是它（兜底，避免关联失败就永久失联）
    let waiter = approvalWaiters.get(sessionId + '|' + approvalId);
    if (!waiter) {
      waiter = approvalAlias.get(sessionId + '|' + approvalId);
    }
    if (!waiter) {
      const sameSession = [];
      for (const entry of approvalWaiters.values()) {
        if (entry.sid === sessionId) sameSession.push(entry);
      }
      if (sameSession.length === 1) waiter = sameSession[0];
    }
    if (!waiter) {
      return {
        ok: false,
        error: '这条授权已不在等待（已应答 / 超时放行到桌面 GUI / 桌宠当时不在线），未生效',
      };
    }
    waiter.finish(outcome === 'allowed-once' ? 'allowed-once' : 'rejected');
    return { ok: true };
  }
  async function handleAnswerMessage(item) {
    // 桥 JSON 是 snake_case（session_id），与派发通道取件同口径。
    const sessionId = String((item && (item.session_id || item.sessionId)) || '');
    const res = item.kind === 'approval'
      ? await answerApproval(sessionId, item.id, item.outcome || 'rejected')
      : await answerQuestion(sessionId, item.id, item.answers || []);
    const sid = sessionId;
    const byId = pendingRequests.get(sid);
    if (res.ok && byId) {
      byId.delete(item.id);
      const session = sessionsById.get(sid);
      if (session) pushRequests(session);
    }
    return res;
  }

  if (typeof ctx.on === 'function') {
    // 等授权 / 等选方案：挂**持久会话事件**，不挂那两个瀑布。
    //
    //   approval/asked   授权服务在问人之前先落这条审计事件
    //   tool/call        ask_user_question 被调用时落这条
    //
    // 为什么不监听 approval/request 与 user-questions/request：Web UI 的应答者
    // 本身就是这两个瀑布的监听器，它一旦作答就不再调 next()，排在它后面的监听器
    // 永远轮不到（实测：桌面端点完选方案，桌宠一声没响，/notify 一条没到）。
    // session/event 是 emit，所有监听器都会跑，顺序无关。
    ctx.on(
      'session/event',
      (session, event) => {
        try {
          const type = event && event.type;
          const data = (event && event.data) || {};
          // 会话索引：global session/event 所有事件都路过，顺手记住 session 对象，
          // 应答落账后重推该会话请求集要用它（agent/disposed 清账）。
          {
            const sIdx = sessionIdOf(session);
            if (sIdx) sessionsById.set(sIdx, session);
          }
          // 可选事件追踪（默认关）：设 AGENTRMC_TRACE_EVENTS=<文件路径> 后，把每条
          // session/event 追加进去，用于排查「选方案/等授权偶发不发声」——监听器
          // 偶尔停收事件时，对照日志即可区分是事件没发还是通知没送。不开则零开销。
          if (process.env.AGENTRMC_TRACE_EVENTS) {
            try {
              fs.appendFileSync(process.env.AGENTRMC_TRACE_EVENTS,
                JSON.stringify({ t: Date.now(), type, name: data && data.name,
                  callId: data && data.callId, sid: sessionIdOf(session) }) + '\n');
            } catch (e) {}
          }
          // B1：先跟踪待答请求（与通知开关无关，展示始终可用），再发通知。
          trackRequest(session, type, data);
          // 活动回声：每次工具调用翻一页；ask_user_question 走提问提醒不刷它。
          if ((type === 'tool/call' || type === 'tool/ptc-dispatch') &&
              data.name !== 'ask_user_question') {
            setActivity(sessionIdOf(session),
              '调用 ' + (data.name || '工具') + '…', projectFor(session));
          } else if (type === 'approval/asked') {
            // 等确认期间活动收摊；确认后的下一个工具事件会重建。
            const sid = sessionIdOf(session);
            if (sid) turnActivity.delete(sid);
          }
          if (type === 'approval/asked') {
            if (!config.notifyApproval) return;
            const toolName = String(data.toolName || '').trim();
            send({
              event: 'permission',
              // 气泡带工具名（"等你确认 Bash"看着有用），语音只带宿主名——
              // 「等你确认 Bash 冒号 D 冒号反斜杠…」念出来没人听得懂。
              // 卡能代答（提问恒可答、授权随 approvalInline）：气泡收敛进卡里。
              bubble: false,
              message: toolName ? '等你确认 ' + toolName : '等你确认工具授权',
              speech: config.agentName + ' 在等你点确认',
              sessionId: sessionIdOf(session),
              project: projectFor(session),
              eventId: data.id,
            });
            return;
          }
          if (!config.notifyQuestion) return;
          const isQuestionCall =
            (type === 'tool/call' || type === 'tool/ptc-dispatch') &&
            data.name === 'ask_user_question';
          if (!isQuestionCall) return;
          const stem = questionStemOf(data);
          send({
            event: 'question',
            // 气泡带题干（截 40 字）让人不用切窗口就知道要拍什么板；语音仍只带
            // 宿主名。前缀「等你选方案」保持不动：原生端按它认「选方案」语义
            // （180s 迟到去重也认它），冒号后的题干不影响判定。
            bubble: false,
            message: stem ? '等你选方案：' + stem : '等你选方案',
            speech: config.agentName + ' 在等你选方案',
            sessionId: sessionIdOf(session),
            project: projectFor(session),
            eventId: data.callId || data.subCallId,
          });
        } catch (error) {
          warn('session event notify failed: ' + (error && error.message));
        }
      },
      { global: true },
    );

    // 新一轮对话开始：原生端把同一 session 旧的「待验收」归档，不出声。
    ctx.on(
      'agent/inbox/claimed',
      (payload) => {
        try {
          const agent = payload && payload.agent;
          const turn = Number(payload && payload.turn);
          if (!agent || !agent.id) return;
          if (lastTurnStarted.get(agent.id) === turn) return; // 同一轮多条消息只报一次
          lastTurnStarted.set(agent.id, turn);
          // 新一轮开工：活动账本重置（不依提醒开关，progress 自己的账）。
          turnActivity.set(agent.id, { label: '已开工', startedAt: Date.now(),
            lastSentAt: Date.now(), dirty: false, project: projectOf(agent) });
          if (!config.notifyTurnStart) return;
          send({
            event: 'turn-start',
            message: '',
            sessionId: agent.id,
            project: projectOf(agent),
          });
        } catch (error) {
          warn('turn-start notify failed: ' + (error && error.message));
        }
      },
      { global: true },
    );

    // 攒正文。
    ctx.on(
      'agent/assistant-stream',
      (payload) => {
        try {
          const agent = payload && payload.agent;
          const frame = payload && payload.frame;
          if (!agent || !agent.id || !frame) return;
          if (frame.type === 'start') {
            liveStreams.set(agent.id, { attemptId: frame.attemptId, parts: new Map() });
            setActivity(String(agent.id), '生成回复中', projectOf(agent));
            return;
          }
          const live = liveStreams.get(agent.id);
          if (!live || live.attemptId !== frame.attemptId) return;
          if (frame.type === 'chunk') {
            const chunk = frame.chunk || {};
            if (chunk.type === 'text-delta') {
              live.parts.set(chunk.index, (live.parts.get(chunk.index) || '') + chunk.text);
            } else if (
              chunk.type === 'block-end' &&
              chunk.block &&
              chunk.block.type === 'text' &&
              typeof chunk.block.text === 'string'
            ) {
              // block-end 带的是完整正文，比拼 delta 可靠，覆盖掉同一 index 的累计值。
              live.parts.set(chunk.index, chunk.block.text);
            }
            return;
          }
          if (frame.type === 'end') {
            const outcome = frame.outcome || {};
            if (outcome.kind === 'committed' && outcome.eventType === 'assistant/message') {
              const text = [...live.parts.entries()]
                .sort((a, b) => a[0] - b[0])
                .map(([, part]) => part)
                .join(' ');
              if (text.trim()) lastReply.set(agent.id, text);
            }
            liveStreams.delete(agent.id);
          }
        } catch (error) {
          warn('assistant-stream failed: ' + (error && error.message));
        }
      },
      { global: true },
    );

    // 一轮结束：念最终回复，并把气泡留着（原生端 stop 分支不抢前台，气泡可点）。
    // 例外：回复以问句收尾 = 这轮没结束，球在人这边 → 改发「等你回话」走 permission
    // （出声 + 抢前台 + 待我处理卡）。正文提问没有选项卡片，宿主不会为它派发任何
    // 等待事件，只能从攒下来的回复文字判——和 bridge 版 Stop 分支同一套规则。
    ctx.on(
      'agent/turn-stopping',
      (payload) => {
        try {
          const agent = payload && payload.agent;
          if (!agent || !agent.id) return;
          turnActivity.delete(agent.id); // 本轮结束，活动收摊
          if (!config.notifyStop) return;
          const raw = lastReply.get(agent.id) || '';
          lastReply.delete(agent.id);
          const ask = config.speakFinalReply ? trailingQuestion(raw) : '';
          if (ask) {
            send({
              event: 'permission',
              // 不能写「等你选方案」开头：原生端按这个前缀判是不是选方案，套 180s
              // 迟到去重，这里没有选项卡片，被吞掉就白喊了。
              message: '等你回话：' + ask,
              speech: config.agentName + ' 在等你回话',
              sessionId: agent.id,
              project: projectOf(agent),
            });
            return;
          }
          const said = config.speakFinalReply ? trimSentence(raw) : '';
          send({
            event: 'stop',
            message: said ? config.agentName + '：' + said : config.agentName + ' 做完了，等你回来看',
            // 回复第一句随 "reply" 给原生端：待办卡直接用，省掉它在主线程上
            // 全文读会话记录（大会话会卡住事件循环，桌宠卡弹不出来）。
            ...(said ? { reply: said } : {}),
            sessionId: agent.id,
            project: projectOf(agent),
          });
        } catch (error) {
          warn('stop notify failed: ' + (error && error.message));
        }
      },
      { global: true },
    );

    // 模型出错（2026-11-21）：出错的收尾宿主**不发** turn-stopping（那只挂在
    // 正常完成的步边界上，见 agent-loop/src/agent.ts——出错走 agent/error +
    // turn/end{kind:'error'}，停止走 abort 直接中断），旧监听一个都收不到，
    // 「生成回复中」就靠 sweep 永远续命。这里按 ZCode bridge 的 StopFailure
    // 同款语义补一声：permission 通道（出声 + 抢前台 + 待我处理卡），原生端
    // 对「模型出错」开头的文案有专用豁免（不拿回复正文顶掉它）。后台维护
    // （压缩等）也走 agent/error：没有 turn-start 的账就不喊，只收摊——那是
    // 宿主内部事务，喊出来是把无关故障当成会话失败。
    ctx.on(
      'agent/error',
      (payload) => {
        try {
          const agent = payload && payload.agent;
          if (!agent || !agent.id) return;
          const id = String(agent.id);
          const active = turnActivity.get(id);
          liveStreams.delete(id);
          lastReply.delete(id);
          turnActivity.delete(id);
          if (!active || !config.notifyStop) return;
          const raw =
            payload.error && typeof payload.error === 'object'
              ? String(payload.error.message || '')
              : String(payload.error || '');
          const detail = raw.replace(/\s+/g, ' ').trim();
          send({
            event: 'permission',
            message: detail
              ? '模型出错：' +
                (detail.length > 120 ? detail.slice(0, 119) + '…' : detail)
              : '模型出错了，回宿主里重试或换个模型',
            speech: config.agentName + ' 模型出错了',
            sessionId: id,
            project: projectOf(agent),
          });
        } catch (error) {
          warn('agent error notify failed: ' + (error && error.message));
        }
      },
      { global: true },
    );

    // 会话销毁：清掉按 agent 攒的状态，长时间运行不会越攒越多。
    ctx.on(
      'agent/disposed',
      (payload) => {
        const agent = payload && payload.agent;
        if (!agent || !agent.id) return;
        liveStreams.delete(agent.id);
        lastReply.delete(agent.id);
        lastTurnStarted.delete(agent.id);
        turnActivity.delete(agent.id);
        if (pendingRequests.delete(agent.id)) {
          sessionsById.delete(agent.id);
          bridge.post('/requests', { exe: config.raiseExe || '',
            session_id: agent.id, project: '', requests: [] }).catch(() => {});
        } else {
          sessionsById.delete(agent.id);
        }
      },
      { global: true },
    );

    // 长轮没新事件也要有人报「还在跑」：sweep 按 refresh 间隔续命；顺路收摊——
    // maybeSendProgress 开头会先对账真身，死回合的账到这里一并清掉。
    const activityTimer = setInterval(() => {
      for (const id of [...turnActivity.keys()]) maybeSendProgress(id);
    }, 10000);
    // 不撑住宿主/测试进程的事件循环（插件老坑：定时器忘 unref 测进程不退）。
    if (typeof activityTimer.unref === 'function') activityTimer.unref();
    if (typeof ctx.effect === 'function') {
      ctx.effect(() => () => clearInterval(activityTimer), 'agentrmc-bridge activity sweep');
    }
  }

  // —— 工具：与原版 MCP server 的四个工具一一对应 ——
  async function callBridge(route, payload) {
    try {
      const result = payload ? await bridge.post(route, payload) : await bridge.get(route);
      return result;
    } catch (error) {
      throw new Error(
        'AgentRMC 没连上（' +
          (error && error.message) +
          '）。请确认 AgentRMC 正在运行；没有它，桌宠交互工具不可用，' +
          '但自动提醒本来就只在它运行时才有意义。',
      );
    }
  }

  const tools = [
    makeTool({
      name: 'pet_notify',
      description:
        '在 AgentRMC 桌宠上冒一条气泡提示（不出声）。适合长任务的阶段进度、' +
        '中途发现的重要信息等非阻塞提醒；等授权、等选方案、等你回话、' +
        '任务完成的提醒由插件自动发，' +
        '不要用这个工具重复发。message 一句话以内，太长的信息用户来不及看。',
      properties: {
        message: { type: 'string', description: '气泡文案，一句话以内' },
        event: { type: 'string', description: '可选事件标记（如 progress），只影响事件流归类' },
      },
      required: ['message'],
      async execute(args, exec) {
        const message = String(args.message || '').trim();
        if (!message) throw new Error('message 不能为空');
        const sessionId = sessionOf(exec.agent);
        const project = projectOf(exec.agent);
        const res = await callBridge('/notify', {
          event: String(args.event || 'progress'),
          title: config.agentName,
          message,
          ...(config.raiseExe ? { raise: config.raiseExe } : {}),
          ...(sessionId ? { session_id: sessionId } : {}),
          ...(project ? { project } : {}),
          ...(PLUGIN_VERSION ? { plugin_version: PLUGIN_VERSION } : {}),
        });
        if (res.status >= 500) {
          throw new Error('AgentRMC 暂时出错（HTTP ' + res.status + '），气泡没发出去');
        }
        return '已发送（HTTP ' + res.status + '）';
      },
    }),
    makeTool({
      name: 'pet_speak',
      description:
        '让 AgentRMC 桌宠说一句话：冒气泡并用 TTS 念出来（用户开 TTS 时出声）。' +
        '适合把最终结论、需要用户立刻注意的事念给用户。一次一句，别连续调用刷屏。',
      properties: {
        message: { type: 'string', description: '要说的话，一句话以内' },
      },
      required: ['message'],
      async execute(args) {
        const message = String(args.message || '').trim();
        if (!message) throw new Error('message 不能为空');
        const res = await callBridge('/speak', { message });
        if (res.status >= 500) {
          throw new Error('AgentRMC 暂时出错（HTTP ' + res.status + '），这句话没说出去');
        }
        return '已让桌宠说（HTTP ' + res.status + '）';
      },
    }),
    makeTool({
      name: 'pet_state',
      description:
        '查询 AgentRMC 桌宠当前状态：pet_visible/pet_enabled（桌宠可见/开关）、' +
        'docked（贴边收纳）、listening/recording/transcribing（语音监听/录音/转写中）、' +
        'chat_mode（对话模式）、tts_ready（TTS 可用）。想在桌宠上提示前可先查一眼。',
      properties: {},
      async execute() {
        const res = await callBridge('/state', null);
        return res.body || '{}';
      },
    }),
    makeTool({
      name: 'pet_work_update',
      description:
        '把当前任务的阶段汇报给 AgentRMC 的「待我处理」列表：' +
        'progress（正在干）、blocked（卡住了，等人）、ready（做完了，等验收）。' +
        'progress 只更新工单不出声；blocked 和 ready 会冒气泡并用语音提醒用户' +
        '（要人动手的事必须喊到），所以别拿它们当进度条刷——阶段真的变了才报。' +
        '回合以问句收尾等用户回答时不用发 blocked——插件会按回复收尾的问句自动提醒。' +
        '想额外说一句话请用 pet_speak。',
      properties: {
        stage: {
          type: 'string',
          enum: ['progress', 'blocked', 'ready'],
          description: 'progress 正在干 / blocked 卡住等人 / ready 做完等验收',
        },
        message: {
          type: 'string',
          description: '一句话说明在做什么、卡在哪、做完了什么；省略时按阶段给默认文案',
        },
        project: {
          type: 'string',
          description: '可选，工作目录，用来区分同名的多个任务',
        },
      },
      required: ['stage'],
      async execute(args, exec) {
        const stage = String(args.stage || '').trim().toLowerCase();
        if (stage !== 'progress' && stage !== 'blocked' && stage !== 'ready') {
          throw new Error('stage 只支持 progress / blocked / ready');
        }
        const sessionId = sessionOf(exec.agent);
        const res = await callBridge('/work-items/update', {
          stage,
          message: String(args.message || '').trim(),
          title: config.agentName,
          // 进程映像名直接给：原生端按它把工单归到 Worker 行。
          agent_exe: config.raiseExe || '',
          raise: config.raiseExe || '',
          // 会话归属：宿主下一轮新对话（turn-start）靠它归档旧的「待验收」。
          ...(sessionId ? { session_id: sessionId } : {}),
          project: String(args.project || projectOf(exec.agent) || '').trim(),
          ...(PLUGIN_VERSION ? { plugin_version: PLUGIN_VERSION } : {}),
        });
        if (res.status >= 400) {
          throw new Error(
            'AgentRMC 拒绝了这次汇报（HTTP ' + res.status + '）：' + (res.body || ''),
          );
        }
        return '已汇报 stage=' + stage + '（HTTP ' + res.status + '）' + (res.body || '');
      },
    }),
    makeTool({
      name: 'cursor_point',
      description:
        '用 AgentRMC 的「Agent 专用指针」把要操作的位置指给用户看，可选真点一下——' +
        '全程不移动用户的系统鼠标（代码里没有 SetCursorPos/SendInput），' +
        '所以用户能同时用鼠标。坐标是物理像素（与截图同一套数）。' +
        '要跟用户说「我点的是这里」、演示操作、或用户抱怨「你一动手我就用不了鼠标」时用它；' +
        '目标程序有更好的接口（浏览器 CDP、Office COM、命令行）时优先走那些。' +
        '点击是异步的：调用立刻返回，真实结果在返回正文里（已替你回读回执）。',
      properties: {
        x: { type: 'number', description: '目标点横坐标（物理像素，与截图同一套数）' },
        y: { type: 'number', description: '目标点纵坐标（物理像素）' },
        click: {
          type: 'boolean',
          description: 'true = 移过去并点一下（默认）；false = 只指不点',
        },
        button: {
          type: 'string',
          enum: ['left', 'right', 'middle', 'double'],
          description: '点哪个键，默认 left',
        },
        hold_ms: {
          type: 'number',
          description: '这么久没有新动作就自动淡出（毫秒），默认 8000；0 = 一直留着',
        },
      },
      required: ['x', 'y'],
      async execute(args, exec) {
        const x = Number(args.x);
        const y = Number(args.y);
        if (!Number.isFinite(x) || !Number.isFinite(y)) {
          throw new Error('x / y 必须是数字（物理像素）');
        }
        const wantsClick = args.click !== false;
        const button = String(args.button || 'left');
        const holdMs = Number.isFinite(Number(args.hold_ms))
          ? Number(args.hold_ms)
          : 8000;
        const sessionId = sessionOf(exec.agent);
        const res = await callBridge(wantsClick ? '/cursor/click' : '/cursor/move', {
          x: Math.round(x),
          y: Math.round(y),
          agent: config.agentName,
          duration_ms: 240,
          hold_ms: holdMs,
          ...(wantsClick ? { button, backend: 'auto' } : {}),
          ...(sessionId ? { session_id: sessionId } : {}),
          ...(PLUGIN_VERSION ? { plugin_version: PLUGIN_VERSION } : {}),
        });
        if (res.status === 409) {
          throw new Error(
            'Agent 指针在 AgentRMC 里被用户关掉了（系统页 → Agent 指针）。' +
              '改用别的通道，或先请用户打开。',
          );
        }
        if (res.status >= 400) {
          throw new Error('AgentRMC 拒绝了这次指针动作（HTTP ' + res.status + '）：' + (res.body || ''));
        }
        // 点击是异步的：回读一次 last_click，把真实结局摊给模型——
        // 别让「clicked:true」被当成「真点到了」。先记基线 at_ms：上一次点击的
        // 回执会一直留在 state 里，不比基线就会把旧回执当本次结果。
        let receipt = '';
        if (wantsClick) {
          let baseline = 0;
          try {
            const before = await callBridge('/cursor/state', null);
            baseline =
              Number((JSON.parse(before.body || '{}').last_click || {}).at_ms) || 0;
          } catch {
            // 读不到基线按 0 处理：最多多等一轮，不会给出错回执。
          }
          for (let i = 0; i < 14; i += 1) {
            await new Promise((r) => setTimeout(r, 150));
            try {
              const st = await callBridge('/cursor/state', null);
              const last = JSON.parse(st.body || '{}').last_click;
              if (last && Number(last.at_ms) > baseline) {
                receipt =
                  ' backend=' + (last.backend || '?') +
                  ' verified=' + (last.verified ? 'true' : 'false') +
                  ' target=' + (last.target || '?') +
                  (last.ok ? '' : ' error=' + (last.error || '?'));
                break;
              }
            } catch {
              break;
            }
          }
          if (!receipt) {
            receipt = '（回执还没回来：稍后查 /cursor/state 的 last_click，别当成一定点到了）';
          }
        }
        return (
          (wantsClick ? '已让指针移过去并点击' : '已把指针移过去') +
          '（x=' + Math.round(x) + ', y=' + Math.round(y) + '，HTTP ' + res.status + '）' +
          receipt
        );
      },
    }),
  ];

  if (config.registerTools && typeof ctx.tools?.register === 'function') {
    ctx.effect(
      () => {
        const disposers = tools.map((tool) => ctx.tools.register(tool));
        return () => {
          for (const dispose of disposers) {
            try {
              dispose();
            } catch (error) {
              warn('tool dispose failed: ' + (error && error.message));
            }
          }
        };
      },
      'agentrmc-bridge tools',
    );
  }

  // —— skill：教模型什么时候该用这几个工具、怎么不刷屏 ——
  // 装了 skills 服务的 profile 才有；没有就跳过，不影响工具与提醒。
  // 两个技能各注册一次：pet（桌宠提醒）与 agent-cursor（专用指针）。
  if (config.registerSkill) {
    const registerOne = (name, description) => {
      try {
        const skills =
          typeof ctx.get === 'function' ? ctx.get('skills') : undefined;
        const body = readSkillBody(name);
        if (!skills || typeof skills.register !== 'function' || !body) {
          return;
        }
        ctx.effect(
          () =>
            skills.register({
              name,
              description,
              content: body,
              source: 'custom',
              provider: 'agentrmc-bridge',
              invocation: { modelInvocable: true, userInvocable: true },
              resourceBase: {
                kind: 'directory',
                path: path.join(PACKAGE_ROOT, 'skills', name),
              },
            }),
          'agentrmc-bridge skill ' + name,
        );
      } catch (error) {
        warn('skill registration skipped (' + name + '): ' + (error && error.message));
      }
    };
    registerOne(SKILL_NAME, SKILL_DESCRIPTION);
    registerOne(CURSOR_SKILL_NAME, CURSOR_SKILL_DESCRIPTION);
  }

  // —— 宿主服务读数（派发 / 控制 / 换模型三条通道共用）——
  // 三条通道都要「拿到活 Agent」和「不在活表时按需唤醒」，抽在这里各留一份，
  // 免得三处各写一遍、将来只改对一处。
  const readAgents = () => {
    try {
      const agents = ctx.get('agents');
      return agents && typeof agents === 'object' ? agents : null;
    } catch {
      return null;  // 没这个服务（版本不匹配）：三条通道都安静跳过
    }
  };

  // 按需唤醒会话：返回 { agent } 或 { error }。services 缺失时返回 null
  // （老版本 DSH 没有这个服务，退回原来的「只认活表」行为）。
  const wakeAgent = async (sessionId) => {
    let controller = null;
    try {
      controller = ctx.get('sessionController');
    } catch {
      controller = null;
    }
    if (!controller || typeof controller.resolveAgent !== 'function') {
      return null;
    }
    try {
      const found = await controller.resolveAgent(sessionId);
      if (found && found.agent) {
        return { agent: found.agent };
      }
      const why =
        (found && found.error && (found.error.message || found.error.code)) || '';
      return {
        error:
          '会话 ' +
          sessionId.slice(0, 13) +
          '… 唤醒失败' +
          (why ? '：' + why : '（会话可能已被删除）'),
      };
    } catch (e) {
      return {
        error: '唤醒会话 ' + sessionId.slice(0, 13) + '… 出错：' +
          ((e && e.message) || e),
      };
    }
  };

  // —— 模型切换（2026-11-21）：目录推送 + 取件切换 ——
  // DSH 的模型是**会话级**状态：agent.model.select() 往会话日志追加一条
  // model/selection，从下一个 step 生效（正在跑的 step 保留原模型）。
  // 这里刻意不用 sessionController.selectModel：那条路会顺手把「默认模型」
  // 也写进 profile patch（agentDefaultModel.saveSelection），在 RMC 里切一次
  // 就改掉 DSH 新会话的默认（用户 2026-11-21 裁决：不碰默认）。
  //
  // 目录反向推给原生端（POST /models）：原生端不连 DSH 的 Web 服务（那条口要
  // 进程内 token，直连 401），只有插件能读 ctx.llm。
  const llmOf = () => {
    try {
      return typeof ctx.get === 'function' ? ctx.get('llm') : ctx.llm;
    } catch {
      return undefined;
    }
  };

  /** 原生端下发的 override 形状（与 ZCode / OpenSquilla 同款）→ 内部选择。 */
  function modelOverrideOf(raw) {
    if (!raw || typeof raw !== 'object') return null;
    const provider = String(raw.providerId || raw.provider || '').trim();
    const model = String(raw.modelId || raw.model || '').trim();
    if (!provider || !model) return null;
    const options = raw.options && typeof raw.options === 'object' ? raw.options : {};
    const effort = String(
      options.reasoningLevel || raw.reasoningEffort || '',
    ).trim();
    return { provider, model, ...(effort ? { reasoningEffort: effort } : {}) };
  }

  /**
   * 校验 provider/model 在当前目录里。目录读不到（llm 服务缺失/适配器炸）时
   * 放行——DSH 自己的请求侧会兜底报错，这里不替它拦。
   */
  async function checkModelAvailable(provider, model) {
    const llm = llmOf();
    if (!llm || typeof llm.listProviders !== 'function') return { ok: true };
    let providers = [];
    try {
      providers = llm.listProviders() || [];
    } catch {
      return { ok: true };
    }
    if (!providers.some((p) => p && p.id === provider)) {
      return { ok: false, error: '提供方 ' + provider + ' 不在 DSH 的适配器清单里' };
    }
    if (typeof llm.listModels !== 'function') return { ok: true };
    let models = [];
    try {
      models = (await llm.listModels(provider)) || [];
    } catch (e) {
      return {
        ok: false,
        error: '读 ' + provider + ' 的模型目录失败：' + ((e && e.message) || e),
      };
    }
    if (!models.some((m) => m && m.id === model)) {
      return { ok: false, error: '模型 ' + model + ' 不在 ' + provider + ' 的目录里' };
    }
    return { ok: true };
  }

  /** 把一次选择落到 Agent 上；返回 {ok} 或 {ok:false,error}。 */
  async function applyModelSelection(agent, selection) {
    if (!agent || !agent.model || typeof agent.model.select !== 'function') {
      return {
        ok: false,
        error: '这个 DSH 版本的 Agent 没有 model.select（插件按旧版接口跑）',
      };
    }
    const check = await checkModelAvailable(selection.provider, selection.model);
    if (!check.ok) return check;
    try {
      agent.model.select({
        provider: selection.provider,
        model: selection.model,
        ...(selection.reasoningEffort
          ? { reasoningEffort: selection.reasoningEffort }
          : {}),
      });
    } catch (e) {
      return { ok: false, error: '模型切换被拒：' + ((e && e.message) || e) };
    }
    return { ok: true };
  }

  /** 拼一份可切目录：models 保持字符串数组（与 OpenSquilla 同形），
   *  显示名与思考强度档位放在 details 里（老页面不认识就忽略）。 */
  async function buildModelCatalog() {
    const llm = llmOf();
    if (!llm || typeof llm.listProviders !== 'function') return null;
    let providers = [];
    try {
      providers = llm.listProviders() || [];
    } catch {
      return null;
    }
    const out = [];
    for (const p of providers) {
      const providerId = String((p && p.id) || '').trim();
      if (!providerId) continue;
      let models = [];
      try {
        models = (await llm.listModels(providerId)) || [];
      } catch {
        continue;  // 这个提供方目录读不出来：整组跳过，别让一个坏适配器拖垮菜单
      }
      const ids = [];
      const details = {};
      for (const m of models) {
        const id = String((m && m.id) || '').trim();
        if (!id) continue;
        ids.push(id);
        let efforts = [];
        let defaultEffort = '';
        try {
          if (typeof llm.resolveModelInfo === 'function') {
            const info = await llm.resolveModelInfo(providerId, id);
            const reasoning = info && info.reasoning;
            if (reasoning && Array.isArray(reasoning.efforts)) {
              efforts = reasoning.efforts
                .map((e) => ({
                  id: String((e && e.id) || ''),
                  name: String((e && e.name) || (e && e.id) || ''),
                }))
                .filter((e) => e.id);
            }
            if (reasoning && reasoning.defaultEffort) {
              defaultEffort = String(reasoning.defaultEffort);
            }
          }
        } catch {
          // 强度元数据拿不到就不给滑杆（DSH 自己的界面这时也不显示 Effort）
        }
        details[id] = {
          name: String((m && m.name) || id),
          ...(efforts.length ? { efforts } : {}),
          ...(defaultEffort ? { defaultEffort } : {}),
        };
      }
      if (!ids.length) continue;
      out.push({
        providerId,
        name: String((p && p.name) || providerId),
        models: ids,
        details,
      });
    }
    return out.length ? out : null;
  }

  if (config.modelSwitch && typeof ctx.effect === 'function') {
    let modelBusy = false;
    let modelLogAt = 0;
    let catalogBusy = false;
    const pushCatalog = async () => {
      if (catalogBusy) return;
      catalogBusy = true;
      try {
        const providers = await buildModelCatalog();
        if (!providers) return;
        await bridge.post('/models', {
          exe: config.raiseExe || '',
          providers,
        });
      } catch (e) {
        const now = Date.now();
        if (now - modelLogAt > 60_000) {
          modelLogAt = now;
          warn('model catalog push failed: ' + ((e && e.message) || e));
        }
      } finally {
        catalogBusy = false;
      }
    };
    const pollModels = async () => {
      if (modelBusy) return;
      modelBusy = true;
      try {
        const res = await bridge.get(
          '/model/pending?exe=' + encodeURIComponent(config.raiseExe || ''),
        );
        if (res.status !== 200) return;  // 旧原生端没有这条路由：安静跳过
        markNativeAlive();
        let items;
        try {
          items = JSON.parse(res.body || '[]');
        } catch {
          return;
        }
        if (!Array.isArray(items) || items.length === 0) return;
        const agents = readAgents();
        for (const item of items) {
          const modelId = String((item && item.model_id) || '');
          const sessionId = String((item && item.session_id) || '');
          const selection = modelOverrideOf(item);
          let error = '';
          if (!agents || typeof agents.get !== 'function') {
            error = 'agents 服务不可达（ctx 拿不到，DSH 版本不匹配？）';
          } else if (!modelId || !sessionId || !selection) {
            error = '取件缺字段（model_id/session_id/provider/model）';
          } else {
            let agent = agents.get(sessionId);
            if (!agent) {
              // 只认活表（用户 2026-11-21 裁决 P1）：切模型要动 writer，
              // 不替用户悄悄唤醒一条没在窗口里打开的会话。
              error =
                '会话 ' + sessionId.slice(0, 13) + '… 没在 DSH 里打开，先在宿主里点开它再切';
            }
            if (!error) {
              const applied = await applyModelSelection(agent, selection);
              if (!applied.ok) error = applied.error;
            }
          }
          try {
            await bridge.post('/model/ack', {
              model_id: modelId,
              ok: error === '',
              ...(error ? { error } : {}),
            });
          } catch (e) {
            const now = Date.now();
            if (now - modelLogAt > 60_000) {
              modelLogAt = now;
              warn('model ack failed: ' + ((e && e.message) || e));
            }
          }
        }
      } catch (e) {
        const now = Date.now();
        if (now - modelLogAt > 60_000) {
          modelLogAt = now;
          warn('model poll failed: ' + ((e && e.message) || e));
        }
      } finally {
        modelBusy = false;
      }
    };
    // 目录变了要立刻重推：DSH 在适配器/模型/凭据/设置变化时发这些事件。
    for (const event of [
      'llm/adapters-updated',
      'llm/models-updated',
      'settings/document-updated',
      'credentials/record-updated',
    ]) {
      if (typeof ctx.on === 'function') {
        ctx.on(event, () => { void pushCatalog(); }, { global: true });
      }
    }
    ctx.effect(() => {
      const pollTimer = setInterval(() => { pollModels().catch(() => {}); }, 1500);
      const catalogTimer = setInterval(
        () => { pushCatalog().catch(() => {}); },
        config.modelReportMs,
      );
      for (const t of [pollTimer, catalogTimer]) {
        if (typeof t.unref === 'function') t.unref();
      }
      // 先推一次：宿主刚起来时菜单就该有目录，别等第一个周期。
      void pushCatalog();
      return () => {
        clearInterval(pollTimer);
        clearInterval(catalogTimer);
      };
    }, 'agentrmc-bridge model switch');
  }

  // —— 宿主任务通道（2026-12-20，参考 dsh-go「新建任务 / 选 MCP / 选技能」）——
  // 原生端下发四类活，本插件在进程内调宿主服务后 ack（GET /task/pending →
  // POST /task/ack），全程不碰 DSH 的窗口和前台焦点：
  //   create  建会话（目录 / 预设 / 模型 / 首条消息）。与 DSH 自己的「新建会话」
  //           同一条路（sessionController.create），发首条消息用 agent.followup。
  //   skills  按目录列技能。技能没有「启停」：项目技能取决于会话目录，用法是把
  //           /名字 写进消息（宿主看到就加载），所以只需在选目录后列一次。
  //   mcp     开关 / 测试 / 重启一台 MCP。MCP 是**主机级**的：开关对 DSH 里所有
  //           会话生效（dsh-go 也是如此）。管理器自己没有开关方法，写走 Settings
  //           服务改 mcp-manager 那一项的 servers.<名字>.enabled，立即生效。
  //   browse  列目录（宿主的目录选择器），给手机上的目录选择用。
  // 服务名与方法都照本机 DSH 0.2.2-rc.5 的包核过（@deepseek-ai/dsh-api-session-
  // controller / dsh-mcp-manager / dsh-settings / dsh-skill / dsh-agent-preset-
  // registry / dsh-api-workspace-controller）。服务缺失（版本不匹配）时逐项降级：
  // 目录的 capabilities 里标出来，页面把对应入口藏掉。
  if (config.newTask && typeof ctx.effect === 'function') {
    let taskBusy = false;
    let taskCatalogBusy = false;
    let taskLogAt = 0;
    const taskWarn = (what, e) => {
      const now = Date.now();
      if (now - taskLogAt > 60_000) {
        taskLogAt = now;
        warn(what + ': ' + ((e && e.message) || e));
      }
    };
    const serviceOf = (name) => {
      try {
        const found = ctx.get(name);
        return found && typeof found === 'object' ? found : null;
      } catch {
        return null;
      }
    };
    const has = (object, key) =>
      Object.prototype.hasOwnProperty.call(object || {}, key);
    const baseName = (p) =>
      String(p || '').replace(/[\\/]+$/, '').split(/[\\/]/).pop() || String(p || '');
    // 盘符根（Windows：C:\、D:\…；非 Windows 只有 /）。目录清单和「新建任务」的
    // 目录选择页都要用：只靠 crumbs 只能在一个盘里打转，选择页一打开就该能切盘。
    const listDrives = () => {
      if (process.platform !== 'win32') return ['/'];
      const out = [];
      for (let c = 65; c <= 90; c++) {
        const root = String.fromCharCode(c) + ':' + '\\';
        try {
          if (fs.existsSync(root)) out.push(root);
        } catch {
          /* 没权限的盘符跳过 */
        }
      }
      return out;
    };
    // 宿主的拒绝多半带稳定的错误码（agent-preset/not-found 这类），原样带回去。
    const errorText = (e) => {
      const message = (e && e.message) || String(e);
      return e && e.code ? String(e.code) + '：' + message : message;
    };

    // Settings 里 mcp-manager 那一项（没有 = 这个 profile 的 MCP 不可开关）。
    const mcpSettingsNs = () => {
      const settings = serviceOf('settings');
      if (!settings || typeof settings.describe !== 'function') return null;
      let described = [];
      try {
        described = settings.describe({ redactSecrets: true }) || [];
      } catch {
        return null;
      }
      return described.find(
        (d) =>
          d && d.ns === 'mcp-manager' && d.value && typeof d.value.servers === 'object' && d.value.servers,
      ) || null;
    };

    // 工作区的主目录：DSH 0.4 的 workspaceRegistry.list() 给的是 Workspace 实体
    //   { id, title, defaultEnvironmentId, sessionIds, ... } —— **没有 path**
    // （path 由 registry.environments.mainDirectory(defaultEnvironmentId) 给）。
    // 早先按 w.path 过滤/比对 → 新版整个 workspaces 清单被滤空，新建任务里
    // 「已有工作区」选项就没了（2027-01-01 用户报）。老形状/夹具的 w.path 也认。
    const workspacePathOf = (registry, w) => {
      if (!w) return '';
      if (w.path) return String(w.path);
      try {
        const envs = registry && registry.environments;
        if (envs && typeof envs.mainDirectory === 'function' && w.defaultEnvironmentId) {
          return String(envs.mainDirectory(w.defaultEnvironmentId) || '');
        }
      } catch (e) {
        taskWarn('workspace path lookup failed', e);
      }
      return '';
    };
    const workspaceIdOf = (w) => String((w && (w.id || w.workspaceId)) || '');

    async function buildTaskCatalog() {
      const controller = serviceOf('sessionController');
      const skillsSvc = serviceOf('skills');
      const mcp = serviceOf('mcpManager');
      const picker = serviceOf('directoryPickerController');
      let presets = [];
      const presetSvc = serviceOf('agentPresets');
      if (presetSvc && typeof presetSvc.remoteExportList === 'function') {
        try {
          const roster = await presetSvc.remoteExportList();
          presets = (roster && roster.presets ? roster.presets : [])
            .filter((p) => p && p.id)
            .map((p) => ({
              id: String(p.id),
              name: String(p.name || p.id),
              description: String(p.description || ''),
              isDefault: !!p.isDefault,
              broken: p.broken ? String(p.broken) : '',
            }));
        } catch (e) {
          taskWarn('preset roster unavailable', e);
        }
      }
      const ns = mcpSettingsNs();
      const servers = [];
      if (mcp && typeof mcp.list === 'function') {
        let views = [];
        try {
          views = mcp.list() || [];
        } catch (e) {
          taskWarn('mcp list failed', e);
        }
        for (const s of views) {
          if (!s || !s.name) continue;
          const status = s.status || {};
          servers.push({
            name: String(s.name),
            state: String(status.state || ''),
            toolCount: Number(status.toolCount) || 0,
            error: String(status.lastError || ''),
            toggleable: !!(ns && has(ns.value.servers, s.name)),
          });
        }
      }
      // 设置里有、管理器没列出来的（停着的 / 起不来的）：也要能看见、能开。
      if (ns) {
        for (const name of Object.keys(ns.value.servers)) {
          if (!servers.some((s) => s.name === name)) {
            servers.push({
              name,
              state: 'disabled',
              toolCount: 0,
              error: '',
              toggleable: true,
            });
          }
        }
      }
      let workspaces = [];
      const registry = serviceOf('workspaceRegistry');
      if (registry && typeof registry.list === 'function') {
        try {
          workspaces = (registry.list() || [])
            .map((w) => ({ w, path: workspacePathOf(registry, w) }))
            .filter(({ w, path }) => workspaceIdOf(w) && path)
            .map(({ w, path }) => ({
              id: workspaceIdOf(w),
              path,
              title: String(w.title || baseName(path)),
            }));
        } catch (e) {
          taskWarn('workspace list failed', e);
        }
      }
      return {
        exe: config.raiseExe || '',
        presets,
        mcp: servers,
        workspaces,
        // 打开「目录」第一屏（工作区快捷 + 浏览本机目录）也要列盘符：等一次
        // browse 回来才有 drives 的话，用户看到的仍是没有 D 盘的那一屏。
        drives: listDrives(),
        capabilities: {
          create: !!(controller && typeof controller.create === 'function'),
          mcpToggle: !!ns,
          mcpProbe: !!(mcp && typeof mcp.restart === 'function'),
          skills: !!(skillsSvc && typeof skillsSvc.list === 'function'),
          // 目录浏览：宿主选择器是 browse 后端时走它，否则插件用 fs 自己列
          // （桌面端实际组合的是 native 后端，见 browse 分支的说明）——所以
          // 这一项恒为 true，除非进程连 fs 都没有。
          browse: !!fs,
        },
      };
    }

    const pushTaskCatalog = async () => {
      if (taskCatalogBusy) return;
      taskCatalogBusy = true;
      try {
        await bridge.post('/task/catalog', await buildTaskCatalog());
      } catch (e) {
        taskWarn('task catalog push failed', e);
      } finally {
        taskCatalogBusy = false;
      }
    };

    // 新建任务选的是「目录」，但 DSH 的会话列表按**工作区成员**列：只带 cwd
    // 建出来的会话没有工作区归属（只会落在未分组 / 干脆看不见），用户就会说
    // 「这个新建任务的会话还没显示在 dsh 列表里」（2026-12-21）。所以先把这个
    // 目录对到一个工作区（有就复用，没有就登记），再用 workspaceId 建会话
    // —— DSH 会顺手 attachSession，会话回到所选目录那个组下面。
    const sameDir = (a, b) => String(a || '').replace(/\//g, '\\').replace(/\\+$/, '').toLowerCase()
      === String(b || '').replace(/\//g, '\\').replace(/\\+$/, '').toLowerCase();
    const workspaceFor = async (cwd) => {
      const registry = serviceOf('workspaceRegistry');
      if (!registry || !cwd) return '';
      try {
        const hit = typeof registry.list === 'function'
          ? (registry.list() || []).find((w) => workspaceIdOf(w) &&
              sameDir(workspacePathOf(registry, w), cwd))
          : null;
        if (hit) return workspaceIdOf(hit);
      } catch (e) {
        taskWarn('workspace lookup failed', e);
      }
      try {
        if (typeof registry.resolveByPath === 'function') {
          const hit = await registry.resolveByPath(cwd);
          if (workspaceIdOf(hit)) return workspaceIdOf(hit);
        }
      } catch (e) {
        taskWarn('workspace resolveByPath failed', e);
      }
      try {
        if (typeof registry.create === 'function') {
          const ws = await registry.create(cwd);
          if (workspaceIdOf(ws)) return workspaceIdOf(ws);
        }
      } catch (e) {
        taskWarn('workspace create failed', e);
      }
      return '';
    };

    async function runTask(item) {
      const kind = String((item && item.kind) || '');
      if (kind === 'skills') {
        // 技能目录要按「查看者作用域」取：DSH 0.4 把 skill-filesystem 挂在
        // 预设作用域里（全局层没有文件系统提供者），skills.list({cwd}) 不带
        // scope 只读全局层 → ~/.agents/skills、工作区 .agents/skills / .dsh/skills
        // 全部列不出来（2027-01-01 用户报「技能目录不对，.agents/skills 调用不了」）。
        const mapRows = (rows) => (Array.isArray(rows) ? rows : [])
          .filter((s) => s && s.name)
          .map((s) => ({
            name: String(s.name),
            description: String(s.description || ''),
            whenToUse: String(s.whenToUse || ''),
            // 缺 invocation（旧形状）就当两种调用方式都行。
            modelInvocable: !(
              s.modelInvocable === false ||
              (s.invocation && s.invocation.modelInvocable === false)
            ),
            userInvocable: !(
              s.userInvocable === false ||
              (s.invocation && s.invocation.userInvocable === false)
            ),
            source: String(s.source || ''),
          }));
        const cwd = String(item.cwd || '').trim();
        const sessionId = String(item.sessionId || '').trim();
        // 会话语境（手机聊天 `/` 菜单）：走宿主自己的会话技能目录服务，口径与
        // DSH 自己的 `/` 菜单完全一致（会话 cwd + 预设作用域，冷会话也能读）。
        if (sessionId) {
          const catalog = serviceOf('sessionSkillCatalog');
          if (catalog && typeof catalog.list === 'function') {
            try {
              const got = await catalog.list(
                { sessionId },
                new AbortController().signal,
              );
              return { skills: mapRows(got && got.skills) };
            } catch (e) {
              taskWarn('session skill catalog failed; falling back', e);
            }
          }
        }
        const skillsSvc = serviceOf('skills');
        if (!skillsSvc || typeof skillsSvc.list !== 'function') {
          throw new Error('这个 DSH 版本没有 skills.list 服务');
        }
        // 没有会话（新建任务面板）或会话目录服务不可用：按所选预设的 standing
        // 作用域列——与 SessionSkillCatalog 冷会话路径同一做法：
        // agentPresets.acquireScope(preset) → skills.list({cwd, scope})。
        // 老版本 DSH 没有 acquireScope 时才退回不带 scope 的老路径。
        const preset = String(item.agentPreset || '').trim();
        const presets = serviceOf('agentPresets');
        let lease = null;
        if (presets && typeof presets.acquireScope === 'function') {
          try {
            lease = await presets.acquireScope(preset || undefined);
          } catch (e) {
            taskWarn('skill preset scope unavailable', e);
          }
        }
        try {
          const lookup = { ...(cwd ? { cwd } : {}) };
          if (lease && lease.key) lookup.scope = lease.key;
          const list = await skillsSvc.list(lookup);
          return { skills: mapRows(list) };
        } finally {
          const dispose = lease && typeof lease[Symbol.asyncDispose] === 'function'
            ? lease[Symbol.asyncDispose]
            : null;
          if (dispose) {
            try {
              await dispose.call(lease);
            } catch (e) {
              taskWarn('skill scope dispose failed', e);
            }
          }
        }
      }
      if (kind === 'mcp') {
        const action = String(item.action || '');
        const name = String(item.name || '').trim();
        if (!name) throw new Error('缺 MCP 服务器名');
        if (action === 'enable' || action === 'disable') {
          const settings = serviceOf('settings');
          if (!settings || typeof settings.mutate !== 'function') {
            throw new Error('这个 DSH 版本没有 Settings 服务，开关不了 MCP');
          }
          const ns = mcpSettingsNs();
          if (!ns || !has(ns.value.servers, name)) {
            throw new Error(
              '「' + name + '」不是设置里配置的服务器（插件自带的改不了开关）',
            );
          }
          const enabled = action === 'enable';
          await settings.mutate(
            ns.ns,
            [{ op: 'set', path: ['servers', name, 'enabled'], value: enabled }],
            ns.revision,
          );
          return { name, enabled };
        }
        const mcp = serviceOf('mcpManager');
        if (action === 'restart') {
          if (!mcp || typeof mcp.restart !== 'function') {
            throw new Error('这个 DSH 版本的 mcpManager 没有 restart');
          }
          await mcp.restart(name);
          return { name, restarted: true };
        }
        if (action === 'probe') {
          if (!mcp || typeof mcp.probe !== 'function') {
            throw new Error('这个 DSH 版本的 mcpManager 没有 probe');
          }
          const result = await mcp.probe(name);
          return {
            name,
            probe: {
              ok: !!(result && result.ok),
              durationMs: Number(result && result.durationMs) || 0,
              toolNames: (result && Array.isArray(result.toolNames)
                ? result.toolNames
                : []
              ).map(String),
              message: String(
                (result && (result.message ||
                  (result.cleanup && result.cleanup.cleanupError))) ||
                  '',
              ),
            },
          };
        }
        throw new Error('不认识的 MCP 动作：' + action);
      }
      if (kind === 'browse') {
        // 宿主的目录选择器有两种后端：browse（可 list/createDirectory，给网页
        // 内嵌浏览器用）与 native（只弹系统选择框）。桌面端组合的是
        // directory-picker-auto，本机实际是 native——调 list 会报
        // directory-picker/unavailable（2026-12-20 手机截图实锤：
        // 「directoryPicker.list needs the browse capability; the composed
        // picker serves "native"」）。插件与宿主同进程、同用户、同文件系统，
        // 所以宿主选择器不可用时直接在这里用 fs 列目录 / 建目录，不再把
        // 宿主的能力缺口丢给手机端。
        const picker = serviceOf('directoryPickerController');
        const fsBrowse = () => {
          // 与宿主 dsh-host-directory-picker-browse 同一套口径：只列目录
          // （含指向目录的符号链接），按名排序，'.' 开头算隐藏，单层最多
          // 1000 条并在截断时标 truncated；crumbs 从盘符根/文件系统根到当前
          // 目录（含自身）。
          const MAX = 1000;
          // 盘符根（Windows）：C:\、D:\…。浏览时要能从任意盘根互相跳——
          // crumbs 只给当前路径的祖先链（2026-12-21 用户：没有 D 盘的选择吗）。
          // 非 Windows 返回 ['/']。
          const drives = () => listDrives();
          const crumbsOf = (target) => {
            const crumbs = [];
            let current = target;
            for (;;) {
              const parent = path.dirname(current);
              crumbs.unshift({
                name: parent === current ? current : path.basename(current),
                path: current,
                hidden: false,
              });
              if (parent === current) return crumbs;
              current = parent;
            }
          };
          const listing = (rawPath) => {
            const home = os.homedir();
            const given = String(rawPath || '').trim();
            const target = given
              ? path.resolve(given)
              : path.resolve(home);
            let stat;
            try {
              stat = fs.statSync(target);
            } catch (e) {
              throw new Error('打不开目录 ' + target + '：' + ((e && e.code) || e));
            }
            if (!stat.isDirectory()) throw new Error('不是目录：' + target);
            const entries = [];
            try {
              for (const d of fs.readdirSync(target, { withFileTypes: true })) {
                let ok = d.isDirectory();
                if (!ok && d.isSymbolicLink()) {
                  try {
                    ok = fs.statSync(path.join(target, d.name)).isDirectory();
                  } catch {
                    ok = false;  // 坏链 / 环：列不出，跳过
                  }
                }
                if (ok) entries.push({ name: d.name, path: path.join(target, d.name), hidden: d.name.startsWith('.') });
              }
            } catch (e) {
              throw new Error('读不了目录 ' + target + '：' + ((e && e.code) || e));
            }
            entries.sort((a, b) => (a.name < b.name ? -1 : a.name > b.name ? 1 : 0));
            const truncated = entries.length > MAX;
            const shown = truncated
              ? entries.slice(0, MAX)
              : entries;
            // 隐藏的行只保留 dot 前缀标记，由页面决定显示与否（目前页面过滤掉）。
            return { path: target, home, crumbs: crumbsOf(target), entries: shown, truncated };
          };
          const mkdir = (parent, name) => {
            const p = String(parent || '').trim();
            const n = String(name || '').trim();
            if (!p || !n) throw new Error('新建目录缺父目录或目录名');
            if (n === '.' || n === '..' || /[/\\]/.test(n)) {
              throw new Error('目录名只能是单独一段（不能带斜杠）');
            }
            const base = path.resolve(p);
            let st;
            try {
              st = fs.statSync(base);
            } catch (e) {
              throw new Error('父目录不存在：' + base);
            }
            if (!st.isDirectory()) throw new Error('父路径不是目录：' + base);
            const dest = path.join(base, n);
            try {
              fs.mkdirSync(dest);
            } catch (e) {
              if (e && e.code === 'EEXIST') throw new Error('目录已存在：' + dest);
              throw new Error('建目录失败：' + ((e && e.code) || e));
            }
            return dest;
          };
          return { listing, mkdir, drives };
        };
        const hostBrowse = (() => {
          if (!picker || typeof picker.list !== 'function') return null;
          // 宿主选择器是 native 后端时 list 直接抛 directory-picker/unavailable；
          // 这里先试一次，不行就走 fs 兜底（能力缺口不往手机端抛）。
          try {
            const cap = typeof picker.capability === 'function' ? picker.capability() : null;
            if (cap && cap.kind && cap.kind !== 'browse') return null;
          } catch {
            return null;
          }
          return picker;
        })();
        const isPickerUnavailable = (e) =>
          /unavailable|browse capability|composed picker serves\s+["']?native/i
            .test(String((e && e.code) || '') + ' ' +
                  String((e && e.message) || e || ''));
        if (item.action === 'mkdir') {
          const parent = String(item.parent || item.path || '').trim();
          const name = String(item.name || '').trim();
          if (!parent || !name) throw new Error('新建目录缺父目录或目录名');
          let created = '';
          if (hostBrowse && typeof hostBrowse.createDirectory === 'function') {
            try {
              created = String((await hostBrowse.createDirectory(parent, name)) || '');
            } catch (e) {
              // 宿主的 native 后端把 unavailable 放在 e.code，message 里只有
              // "needs the browse capability"；不能只匹配 message（2026-12-25 手机截图）。
              if (!isPickerUnavailable(e)) throw e;
              created = '';
            }
          }
          if (!created) created = fsBrowse().mkdir(parent, name);
          return { path: String(created || '') };
        }
        let listing = null;
        if (hostBrowse) {
          const abort = new AbortController();
          const timer = setTimeout(() => abort.abort(), 8000);
          if (typeof timer.unref === 'function') timer.unref();
          try {
            listing = await hostBrowse.list(
              item.path ? String(item.path) : undefined,
              abort.signal,
            );
          } catch (e) {
            listing = null;  // 宿主后端不可用：走下面的 fs 兜底
          } finally {
            clearTimeout(timer);
          }
        }
        if (!listing) listing = fsBrowse().listing(item.path);
        return {
          listing: {
            path: String((listing && listing.path) || ''),
            home: String((listing && listing.home) || ''),
            crumbs: (listing && Array.isArray(listing.crumbs)
              ? listing.crumbs
              : []
            ).map((c) => ({
              name: String((c && c.name) || ''),
              path: String((c && c.path) || ''),
            })),
            entries: (listing && Array.isArray(listing.entries)
              ? listing.entries
              : []
            )
              .filter((e) => e && e.path)
              .map((e) => ({
                name: String(e.name),
                path: String(e.path),
                hidden: !!e.hidden,
              })),
            truncated: !!(listing && listing.truncated),
            // 盘符根：页面在「选择目录」页顶部列出来，点一下切到那个盘。
            drives: fsBrowse().drives(),
          },
        };
      }
      if (kind === 'create') {
        const controller = serviceOf('sessionController');
        if (!controller || typeof controller.create !== 'function') {
          throw new Error('这个 DSH 版本的 sessionController 没有 create');
        }
        const cwd = String(item.cwd || '').trim();
        let workspaceId = String(item.workspaceId || '').trim();
        const preset = String(item.agentPreset || '').trim();
        if (!workspaceId && cwd) workspaceId = await workspaceFor(cwd);
        // 目录与工作区互斥；都不给 = 宿主用它自己的当前目录。
        const request = {};
        if (workspaceId) request.workspaceId = workspaceId;
        else if (cwd) request.cwd = cwd;
        if (preset) request.agentPreset = preset;
        const created = await controller.create(request);
        const sessionId = String((created && created.sessionId) || '').trim();
        if (!sessionId) throw new Error('DSH 没有返回会话 id');
        const out = {
          session_id: sessionId,
          agent_preset: String(
            (created && created.agentPreset) || preset || '',
          ),
          cwd,
          ...(workspaceId ? { workspace_id: workspaceId } : {}),
        };
        const text = String(item.text || '').trim();
        if (!text) return out;  // 只建会话、不发消息
        let agent = null;
        const agents = readAgents();
        if (agents && typeof agents.get === 'function') {
          agent = agents.get(sessionId);
        }
        if (!agent) {
          const woke = await wakeAgent(sessionId);
          if (woke && woke.agent) agent = woke.agent;
          else if (woke && woke.error) out.warning = woke.error;
        }
        if (agent && typeof agent.followup === 'function') {
          // 先切模型再发：DSH 的模型是会话级状态，切了之后这一轮就用它
          // （与派发分支同一口径；切换失败不吞正文，原因放进 warning）。
          const selection = modelOverrideOf(item.model);
          if (selection) {
            const applied = await applyModelSelection(agent, selection);
            if (!applied.ok) out.warning = applied.error;
          }
          try {
            agent.followup({
              id: randomUUID(),
              role: 'user',
              content: [{ type: 'text', text }],
              source: { kind: 'user' },
            });
          } catch (e) {
            out.warning =
              '会话已经建好，但首条消息没发出去：' + ((e && e.message) || e);
          }
          // 第一轮刚入队时 DSH 的会话文件可能还没落盘：列表读本机持久化，
          // 这一下 flush 保证回执之后页面/DSH 列表能马上看到这条新会话。
          try {
            const sessions = serviceOf('sessions');
            if (agent.session && sessions && typeof sessions.flush === 'function') {
              await sessions.flush(agent.session);
            }
          } catch (e) {
            taskWarn('flush new task session failed', e);
          }
        } else {
          out.warning =
            '会话已经建好，但没拿到它的 Agent，首条消息没发出去。到 DSH 里打开这条会话再发。';
        }
        return out;
      }
      // —— 手机聊天输入框的「/ 菜单」与「权限档位」——
      // commands: 列这条会话能用的斜杠命令（DSH 的 commands 注册表，含插件命令）。
      // command : 真正走 commands.execute（/compact 这类命令不是发给模型的正文）。
      // permission: 读 permissionPresets 目录 / 当前档位，或 setPreset 切档。
      if (kind === 'commands' || kind === 'command' || kind === 'permission' || kind === 'mentions') {
        const needAgent = async (sid, what) => {
          const id = String(sid || '').trim();
          if (!id) throw new Error(what + '缺会话 id');
          const agents = readAgents();
          let agent = agents && typeof agents.get === 'function' ? agents.get(id) : null;
          if (!agent) {
            const woke = await wakeAgent(id);
            if (woke && woke.agent) agent = woke.agent;
            else throw new Error((woke && woke.error) || ('会话 ' + id.slice(0, 13) + '… 不在活表里，' + what));
          }
          return agent;
        };
        if (kind === 'commands') {
          const cmds = serviceOf('commands');
          if (!cmds || typeof cmds.list !== 'function') {
            throw new Error('这个 DSH 版本没有 commands.list');
          }
          const agent = await needAgent(item.sessionId, '列命令');
          const rows = await cmds.list(agent);
          return {
            commands: (rows || []).filter((c) => c && c.name).map((c) => ({
              name: String(c.name),
              description: String(c.description || ''),
              hint: String((c.input && c.input.hint) || ''),
              attachments: !!(c.input && c.input.attachments),
            })),
          };
        }
        if (kind === 'command') {
          const line = String(item.line || '').trim();
          if (!line) throw new Error('执行命令缺命令行');
          const cmds = serviceOf('commands');
          if (!cmds || typeof cmds.execute !== 'function') {
            throw new Error('这个 DSH 版本没有 commands.execute');
          }
          const agent = await needAgent(item.sessionId, '执行命令');
          const exec = await cmds.execute(agent, line, [], new AbortController().signal);
          if (exec === undefined) return { executed: false };
          const result = exec && exec.result ? exec.result : {};
          return {
            executed: true,
            resultKind: String(result.kind || ''),
            text: String(result.text || ''),
            command_id: String((exec && exec.commandId) || ''),
          };
        }
        if (kind === 'mentions') {
          // @ 引用的候选：文件走 fileReferences.list（按会话 cwd 的相对路径），
          // 会话走 sessionReferenceResolver 的 Remote 面（带 canonical mention）。
          // 选完只是把 @路径 / mention 写进消息；真正把被引会话快照挂成上下文是
          // DSH 自己的 agent/pre-step 监听器做的，不用这里重复实现。
          const agent = await needAgent(item.sessionId, '列引用候选');
          const query = String(item.query || '');
          const signal = new AbortController().signal;
          const out = { files: [], sessions: [] };
          const filesSvc = serviceOf('fileReferences');
          if (filesSvc && typeof filesSvc.list === 'function') {
            try {
              const rows = await filesSvc.list(agent, query, signal);
              out.files = (Array.isArray(rows) ? rows : [])
                .filter((r) => r && r.path)
                .slice(0, 30)
                .map((r) => ({
                  path: String(r.path),
                  kind: r.kind === 'directory' ? 'directory' : 'file',
                }));
            } catch (e) {
              out.fileError = errorText(e);
            }
          }
          const refSvc = serviceOf('sessionReferenceResolver');
          if (refSvc && typeof refSvc.remoteExportCandidates === 'function') {
            try {
              const rows = await refSvc.remoteExportCandidates(agent, query, signal);
              out.sessions = (Array.isArray(rows) ? rows : [])
                .filter((r) => r && r.sessionId)
                .slice(0, 20)
                .map((r) => ({
                  sessionId: String(r.sessionId),
                  label: String(r.label || ''),
                  title: String(r.displayTitle || r.label || r.sessionId),
                  cwd: String(r.cwd || ''),
                  mention: String(r.mention || ''),
                  sameWorkspace: !!r.sameWorkspace,
                }));
            } catch (e) {
              out.sessionError = errorText(e);
            }
          } else if (refSvc && typeof refSvc.listCandidates === 'function') {
            try {
              const rows = await refSvc.listCandidates(agent, query, 20, signal);
              out.sessions = (Array.isArray(rows) ? rows : [])
                .filter((r) => r && r.sessionId)
                .slice(0, 20)
                .map((r) => {
                  const id = String(r.sessionId);
                  const title = String(r.displayTitle || r.label || id).replace(/\s+/g, ' ').trim();
                  const label = title.replace(/([\\\[\]])/g, '\\$1');
                  return {
                    sessionId: id,
                    label: String(r.label || ''),
                    title,
                    cwd: String(r.cwd || ''),
                    mention: '@[' + label + '](dsh-session:' + Buffer.from(id, 'utf8').toString('base64url') + ')',
                    sameWorkspace: !!r.sameWorkspace,
                  };
                });
            } catch (e) {
              out.sessionError = errorText(e);
            }
          }
          return out;
        }
        const presets = serviceOf('permissionPresets');
        if (!presets || typeof presets.catalog !== 'function') {
          throw new Error('这个 DSH 版本没有权限预设');
        }
        const cat = presets.catalog() || {};
        const options = (Array.isArray(cat.options) ? cat.options : [])
          .filter((o) => o && o.value)
          .map((o) => ({
            value: String(o.value),
            name: String(o.name || o.value),
            description: String(o.description || ''),
          }));
        const sid = String(item.sessionId || '').trim();
        if (String(item.action || 'get') === 'set') {
          const preset = String(item.preset || '').trim();
          if (!sid) throw new Error('切换权限缺会话 id');
          if (!preset) throw new Error('切换权限缺预设名');
          let current = '';
          if (typeof presets.setPreset === 'function') {
            const r = await presets.setPreset({ sessionId: sid, preset });
            current = String((r && r.currentValue) || preset);
          } else {
            const agent = await needAgent(sid, '切换权限');
            if (typeof presets.set !== 'function') throw new Error('这个 DSH 版本的权限预设不能切');
            presets.set(agent.session, preset);
            current = String(presets.current(agent.session) || preset);
          }
          return { options, current };
        }
        let current = '';
        if (sid) {
          const agent = await needAgent(sid, '读权限');
          try {
            current = String(presets.current(agent.session) || '');
          } catch {
            current = '';
          }
        }
        return { options, current, default_preset: String(cat.defaultPreset || '') };
      }
      throw new Error('不认识的宿主任务：' + kind);
    }

    const pollTasks = async () => {
      if (taskBusy) return;
      taskBusy = true;
      try {
        const res = await bridge.get(
          '/task/pending?exe=' + encodeURIComponent(config.raiseExe || ''),
        );
        if (res.status !== 200) return;  // 旧原生端没有这条路由：安静跳过
        markNativeAlive();
        let items;
        try {
          items = JSON.parse(res.body || '[]');
        } catch {
          return;
        }
        if (!Array.isArray(items)) return;
        for (const item of items) {
          const taskId = String((item && item.task_id) || '');
          let ack;
          try {
            ack = { task_id: taskId, ok: true, ...(await runTask(item)) };
          } catch (e) {
            ack = { task_id: taskId, ok: false, error: errorText(e) };
          }
          try {
            await bridge.post('/task/ack', ack);
          } catch (e) {
            // ack 发不回去：原生端等结果超时会自己收尾，这里节流记一笔。
            taskWarn('task ack failed', e);
          }
          // 动过 MCP：清单（连接状态 / 工具数）要跟着变，立刻重推一次。
          if (item && item.kind === 'mcp') void pushTaskCatalog();
        }
      } catch (e) {
        taskWarn('task poll failed', e);
      } finally {
        taskBusy = false;
      }
    };
    for (const event of ['mcp-manager/status', 'settings/document-updated']) {
      if (typeof ctx.on === 'function') {
        ctx.on(event, () => { void pushTaskCatalog(); }, { global: true });
      }
    }
    ctx.effect(() => {
      const pollTimer = setInterval(() => { pollTasks().catch(() => {}); }, 1500);
      const catalogTimer = setInterval(
        () => { pushTaskCatalog().catch(() => {}); },
        config.taskReportMs,
      );
      for (const t of [pollTimer, catalogTimer]) {
        if (typeof t.unref === 'function') t.unref();
      }
      // 先推一次：宿主刚起来时页面就该有清单。
      void pushTaskCatalog();
      return () => {
        clearInterval(pollTimer);
        clearInterval(catalogTimer);
      };
    }, 'agentrmc-bridge task channel');
  }


  //
  // 会话不在活表里怎么办（2026-11-21 修）：以前直接拒「未打开」。但手机端
  // 根本没法去点开宿主窗口，于是「从手机派回一条旧会话」永远失败——用户报的
  // 「还是不行」就是这个。DSH 自己提供了按需唤醒：sessionController
  // .resolveAgent(sessionId) 会 agents.resume() 把持久化会话重建成活 Agent
  // （桌面端点开会话走的就是这条路）。所以先尝试唤醒，唤醒成功再注入；
  // 唤醒失败才拒，并把 DSH 给的原因原样带回去。
  let dispatchBusy = false;
  let dispatchLogAt = 0;
  if (config.dispatch && typeof ctx.get === 'function') {
    const pollDispatches = async () => {
      if (dispatchBusy) return;
      dispatchBusy = true;
      try {
        const res = await bridge.get(
          '/dispatch/pending?exe=' + encodeURIComponent(config.raiseExe || ''),
        );
        if (res.status !== 200) return; // 旧原生端没有这条路由：安静跳过
        markNativeAlive(); // 有响应就算桌宠在线（questionInline 活性门的缓存）
        let items;
        try {
          items = JSON.parse(res.body || '[]');
        } catch {
          return;
        }
        if (!Array.isArray(items) || items.length === 0) return;
        const agents = readAgents();
        for (const item of items) {
          const dispatchId = String((item && item.dispatch_id) || '');
          const sessionId = String((item && item.session_id) || '');
          const text = String((item && item.text) || '');
          const override = modelOverrideOf(item && item.model);
          let error = '';
          let note = '';
          if (!agents || typeof agents.get !== 'function') {
            error = 'agents 服务不可达（ctx 拿不到，DSH 版本不匹配？）';
          } else if (!dispatchId || !sessionId || !text) {
            error = '取件缺字段（dispatch_id/session_id/text）';
          } else {
            let agent = agents.get(sessionId);
            if (!agent) {
              // 不在活表：先唤醒（桌面端点开会话走同一条路），再取一次。
              const woke = await wakeAgent(sessionId);
              if (woke && woke.agent) {
                agent = woke.agent;
              } else if (woke && woke.error) {
                error = woke.error;
              }
            }
            if (!error && (!agent || typeof agent.followup !== 'function')) {
              error =
                '会话 ' + sessionId.slice(0, 13) + '… 不在活表里（未打开），未注入';
            } else if (!error) {
              // 派发件带一次性 override：先切模型再注入（DSH 的模型是会话级
              // 状态，切了之后这一轮就用它）。切换失败不吞正文——照常注入，
              // 只把原因带进 ack 的 note，用户至少知道这次没换成。
              if (override) {
                const applied = await applyModelSelection(agent, override);
                if (!applied.ok) note = applied.error;
              }
              // 手搓 UserMessage，与 ACP 桥同形（kind:'user' 源 + 单 text 块），
              // 不 import 任何 @deepseek-ai 包。
              try {
                agent.followup({
                  id: randomUUID(),
                  role: 'user',
                  content: [{ type: 'text', text }],
                  source: { kind: 'user' },
                });
              } catch (e) {
                error = 'followup 被拒：' + ((e && e.message) || e);
              }
            }
          }
          try {
            await bridge.post('/dispatch/ack', {
              dispatch_id: dispatchId,
              ok: error === '',
              ...(error ? { error } : {}),
              ...(note ? { note } : {}),
            });
          } catch (e) {
            // ack 发不回去：原生端 60s 取件超时会兜底取消，这里节流记一笔。
            const now = Date.now();
            if (now - dispatchLogAt > 60_000) {
              dispatchLogAt = now;
              warn('dispatch ack failed: ' + ((e && e.message) || e));
            }
          }
        }
      } catch (e) {
        // 原生端没开：轮询失败保持安静，60s 记一次，别把 Host 日志刷满。
        const now = Date.now();
        if (now - dispatchLogAt > 60_000) {
          dispatchLogAt = now;
          warn('dispatch poll failed: ' + ((e && e.message) || e));
        }
      } finally {
        dispatchBusy = false;
      }
    };
    const dispatchTimer = setInterval(pollDispatches, 1500);
    // 别撑住宿主/测试进程的事件循环：通道纯靠原生端下发，不需要保活。
    if (typeof dispatchTimer.unref === 'function') dispatchTimer.unref();
    if (typeof ctx.effect === 'function') {
      ctx.effect(
        () => () => clearInterval(dispatchTimer),
        'agentrmc-bridge dispatch poll',
      );
    }
  }

  // —— 活会话上报 + 停止生成/插话（2026-11-20）——
  // 上报让页面知道「哪些会话在这个宿主里开着、哪些正在跑」；控制通道把页面上
  // 的「停止 / 插话」落到 agent.cancel() / agent.steer()。两者都只跟原生端说话。

  if (config.liveReport) {
    const reportLive = async () => {
      const agents = readAgents();
      if (!agents || typeof agents.list !== 'function') return;
      let list = [];
      try {
        list = agents.list() || [];
      } catch {
        return;
      }
      const open = [];
      const running = [];
      for (const agent of list) {
        const id = String((agent && agent.id) || '');
        if (!id) continue;
        open.push(id);
        // status 只有 idle / running（DSH 的 AgentStatus）；「等授权/等回答」也
        // 算 running——那正是最该让人能按「停止」的时刻。
        if (agent.status === 'running') running.push(id);
      }
      try {
        await bridge.post('/live/sessions', {
          exe: config.raiseExe || '',
          open,
          running,
        });
      } catch {
        // 原生端没开：不落盘（这是心跳，下一次会重新报，补投没意义）。
      }
    };
    const liveTimer = setInterval(reportLive, config.liveReportMs);
    if (typeof liveTimer.unref === 'function') liveTimer.unref();
    // 先报一次：宿主刚起来时页面就该知道「哪条会话开着、谁在跑」，别等第一个周期。
    void reportLive();
    if (typeof ctx.effect === 'function') {
      ctx.effect(
        () => () => clearInterval(liveTimer),
        'agentrmc-bridge live report',
      );
    }
  }

  if (config.control) {
    let controlBusy = false;
    let controlLogAt = 0;
    const ackControl = async (item, error) => {
      try {
        await bridge.post('/control/ack', {
          control_id: item.control_id,
          ok: error === '',
          ...(error ? { error } : {}),
        });
      } catch (e) {
        const now = Date.now();
        if (now - controlLogAt > 60_000) {
          controlLogAt = now;
          warn('control ack failed: ' + ((e && e.message) || e));
        }
      }
    };
    const runControl = async (item) => {
      const action = String((item && item.action) || '');
      const sessionId = String((item && item.session_id) || '');
      const text = String((item && item.text) || '');
      const agents = readAgents();
      let error = '';
      if (!agents || typeof agents.get !== 'function') {
        error = 'agents 服务不可达（ctx 拿不到，DSH 版本不匹配？）';
      } else {
        let agent = agents.get(sessionId);
        if (!agent && action === 'stop') {
          // 停止：会话不在活表＝它本来就没在跑，没什么可停的。这时唤醒它反而
          // 会平白拉起一个 Agent（占 writer、影响下次打开），所以直接当成功。
          await ackControl(item, '');
          return;
        }
        if (!agent && action === 'steer') {
          error = '会话 ' + sessionId.slice(0, 13) + '… 不在活表里（未打开）';
        } else if (action === 'stop') {
          // 与 DSH 自己的停止同一入口：不带 keepInbox（排队里没开跑的一起收），
          // 这样「点了停止却还在跑旧活」不会发生。
          try {
            agent.cancel({ kind: 'user' });
          } catch (e) {
            error = '停止被拒：' + ((e && e.message) || e);
          }
        } else if (action === 'steer') {
          // 插话只在 running 时成立（DSH 自己的 steer 前置条件）；跑完了就明说，
          // 别把正文吞了——原生端会把正文回填成草稿。
          if (agent.status !== 'running') {
            error = '这一轮已经跑完了（插话只对运行中的回合生效），直接发送就行';
          } else if (!text) {
            error = '插话内容为空';
          } else {
            try {
              agent.steer({
                id: randomUUID(),
                role: 'user',
                content: [{ type: 'text', text }],
                source: { kind: 'user' },
              });
            } catch (e) {
              error = '插话被拒：' + ((e && e.message) || e);
            }
          }
        } else {
          error = '不认识的控制动作：' + action;
        }
      }
      await ackControl(item, error);
    };
    const pollControls = async () => {
      if (controlBusy) return;
      controlBusy = true;
      try {
        const res = await bridge.get(
          '/control/pending?exe=' + encodeURIComponent(config.raiseExe || ''),
        );
        if (res.status !== 200) return;  // 旧原生端没有这条路由：安静跳过
        let items;
        try {
          items = JSON.parse(res.body || '[]');
        } catch {
          return;
        }
        if (!Array.isArray(items)) return;
        for (const item of items) {
          if (!item || !item.control_id) continue;
          await runControl(item);
        }
      } catch (e) {
        const now = Date.now();
        if (now - controlLogAt > 60_000) {
          controlLogAt = now;
          warn('control poll failed: ' + ((e && e.message) || e));
        }
      } finally {
        controlBusy = false;
      }
    };
    const controlTimer = setInterval(pollControls, 1200);
    if (typeof controlTimer.unref === 'function') controlTimer.unref();
    if (typeof ctx.effect === 'function') {
      ctx.effect(
        () => () => clearInterval(controlTimer),
        'agentrmc-bridge control poll',
      );
    }
  }

  // B2/B3：待答请求重推（原生端重启后恢复展示）+ 应答收件轮询（手机/桌面下发的
  // choice → wait.settle → ack）。不依赖 dispatch 开关——交互应答与派发是两条事。
  if (typeof ctx.effect === 'function') {
    let answerBusy = false;
    const pollAnswers = async () => {
      if (answerBusy) return;
      answerBusy = true;
      try {
        const res = await bridge.get(
          '/request-answer/pending?exe=' + encodeURIComponent(config.raiseExe || ''),
        );
        if (res.status !== 200) return; // 旧原生端：安静跳过
        markNativeAlive(); // 应答口在 → 提问可以放心 hold 给 RMC 答
        let items;
        try { items = JSON.parse(res.body || '[]'); } catch { return; }
        if (!Array.isArray(items) || items.length === 0) return;
        for (const item of items) {
          let r;
          try { r = await handleAnswerMessage(item); }
          catch (e) { r = { ok: false, error: ((e && e.message) || String(e)) }; }
          try {
            await bridge.post('/request-answer/ack', {
              answer_id: (item && item.answer_id) || '',
              ok: !!(r && r.ok),
              ...(r && r.error ? { error: r.error } : {}),
            });
          } catch (e) { /* 原生没开：60s 取件超时兜底 */ }
        }
      } catch (e) { /* 轮询失败安静 */ }
      finally { answerBusy = false; }
    };
    const rePush = () => {
      for (const [sid, byId] of pendingRequests) {
        bridge.post('/requests', { exe: config.raiseExe || '', session_id: sid,
          project: '', requests: [...byId.values()] }).catch(() => {});
      }
    };
    // 收件 1.2s、重推 10s。unref：不撑住宿主/测试进程的事件循环（DSH 常驻前台
    // 自有其它 ref _handle_保活；测试里 B2 用例自带 keep 计时器）。dispose 时清理。
    // 首拍也挂在 effect 里：假 ctx（测试）在 execute 返回后同步跑 disposer，
    // 裸写的提前 poll 会被随后的 clear 掐灭；effect 生命周期下 setup 必然先跑。
    ctx.effect(() => {
      const ansTimer = setInterval(() => { pollAnswers().catch(() => {}); }, 1200);
      const reqTimer = setInterval(rePush, 10000);
      for (const t of [ansTimer, reqTimer]) {
        if (typeof t.unref === 'function') t.unref();
      }
      pollAnswers().catch(() => {});
      return () => {
        clearInterval(ansTimer);
        clearInterval(reqTimer);
      };
    }, 'agentrmc-bridge answer poll / requests push');
  }
}

export const name = 'agentrmc-bridge';
// 没有 tools 服务的 profile 里不激活（而不是抛错）；skills 是可选的，用 ctx.get 取。
export const inject = ['tools'];

export const version = PLUGIN_VERSION;
