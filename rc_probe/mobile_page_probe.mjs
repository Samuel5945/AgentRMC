// 手机页（LAN /m/）离线验收：不装机、不连真机，就能跑交互断言和逐场景截图。
//
// 页面正文直接从 native/src/core/LanWebServer.cpp 的 R"HTML( ... )HTML" 段里抽，
// 不另存一份 HTML —— 只有一处真源，改完页面这里自动跟上。
//
// 用法：
//   node rc_probe/mobile_page_probe.mjs serve          # 只起假服务（127.0.0.1:4600/m/）
//   node rc_probe/mobile_page_probe.mjs flow           # 多选/长按/左滑销账/右滑启动/下载进度的断言
//   node rc_probe/mobile_page_probe.mjs shots [场景…]  # 截图到 rc_probe/mobile_shots/
//                                                         （dlProgress / dlConnecting = 下载进度浮层）
//
// 依赖 playwright-core（Chromium 用本机 ms-playwright 里那份）：
//   npm i -g playwright-core
// 也可以直接装在 rc_probe/node_modules（该目录被 gitignore 掉，不脏仓库）：
//   cd rc_probe && npm i playwright-core
import http from 'node:http';
import fs from 'node:fs';
import path from 'node:path';
import crypto from 'node:crypto';
import { createRequire } from 'node:module';
import { fileURLToPath } from 'node:url';
import { execSync } from 'node:child_process';

const HERE = path.dirname(fileURLToPath(import.meta.url));
const ROOT = path.join(HERE, '..');
const CPP = path.join(ROOT, 'native', 'src', 'core', 'LanWebServer.cpp');
const SHOTS = path.join(HERE, 'mobile_shots');
// Chromium 用本机 ms-playwright 里那份（版本号会变，按目录名倒序取第一个能用的）。
function chromePath() {
  if (process.env.CHROME_PATH) return process.env.CHROME_PATH;
  const root = path.join(process.env.LOCALAPPDATA || '', 'ms-playwright');
  let names = [];
  try { names = fs.readdirSync(root).filter((n) => n.startsWith('chromium-')).sort().reverse(); } catch { /* 没装 */ }
  for (const n of names) {
    const exe = path.join(root, n, 'chrome-win64', 'chrome.exe');
    if (fs.existsSync(exe)) return exe;
  }
  return '';
}
const CHROME = chromePath();
const require = createRequire(import.meta.url);

function mobileHtml() {
  const src = fs.readFileSync(CPP, 'utf8');
  const chunks = [...src.matchAll(/R"HTML\(([\s\S]*?)\)HTML"/g)].map((m) => m[1]);
  if (!chunks.length) throw new Error('LanWebServer.cpp 里找不到 R"HTML( ... )HTML" 段');
  return chunks.join('');
}

function loadPlaywright() {
  const tries = ['playwright-core'];
  try {
    tries.push(path.join(execSync('npm root -g', { encoding: 'utf8', stdio: ['ignore', 'pipe', 'ignore'] }).trim(), 'playwright-core'));
  } catch { /* npm 不在 PATH 上就算了 */ }
  tries.push(path.join(ROOT, 'node_modules', 'playwright-core'));
  tries.push(path.join(HERE, 'node_modules', 'playwright-core'));
  for (const p of tries) {
    try { return require(p); } catch { /* 换下一个 */ }
  }
  console.error('找不到 playwright-core：先跑 npm i -g playwright-core');
  process.exit(2);
}

// —— 假数据：四条待办覆盖三种阶段 + 一条带派发通知 ——
const LIGHT = {
  bg: '#f3f5f8', 'card.bg': '#ffffff', 'card.bg2': '#eef1f5',
  text: '#171e2a', 'text.soft': '#1c2331', 'text.dim': '#2a323f',
  muted: '#48525f', 'muted.2': '#5a6472', ghost: '#4a5361', faint: '#8f98a3',
  line: '#c9d0d9', accent: '#4f8cff', 'accent.hover': '#6299ff',
  'on.accent': '#ffffff', danger: '#e5484d', warn: '#d29922', ok: '#3fb950',
  pending: '#f0883e', info: '#58a6ff',
  w6: 'rgba(15,23,42,.047)', w8: 'rgba(15,23,42,.063)', w10: 'rgba(15,23,42,.078)',
  w14: 'rgba(15,23,42,.110)', w18: 'rgba(15,23,42,.141)', w30: 'rgba(15,23,42,.235)',
  a26: 'rgba(79,140,255,.102)', a36: 'rgba(79,140,255,.141)', a64: 'rgba(79,140,255,.251)'
};
const DARK = {
  bg: '#0f1319', 'card.bg': '#171d26', 'card.bg2': '#1d2530',
  text: '#eef2f7', 'text.soft': '#dbe3ec', 'text.dim': '#c2ccd8',
  muted: '#93a0b0', 'muted.2': '#7d8a9a', ghost: '#9aa7b6', faint: '#5c6878',
  line: '#2c3644', accent: '#4f8cff', 'accent.hover': '#6299ff',
  'on.accent': '#ffffff', danger: '#f2555a', warn: '#e3b341', ok: '#3fb950',
  pending: '#f0883e', info: '#58a6ff',
  w6: 'rgba(255,255,255,.055)', w8: 'rgba(255,255,255,.075)', w10: 'rgba(255,255,255,.095)',
  w14: 'rgba(255,255,255,.13)', w18: 'rgba(255,255,255,.17)', w30: 'rgba(255,255,255,.30)',
  a26: 'rgba(79,140,255,.20)', a36: 'rgba(79,140,255,.28)', a64: 'rgba(79,140,255,.46)'
};
// 美术主题（鲸鱼娘）半透明卡片：与 theme.json / 桌面探针同一套值。
const ART_DARK = {
  ...DARK, bg: '#0b0e14',
  'card.bg': 'rgba(8,12,20,.216)', 'card.bg2': 'rgba(10,15,24,.188)',
  w18: 'rgba(255,255,255,.055)'
};
const ART_LIGHT = {
  ...LIGHT,
  'card.bg': 'rgba(255,255,255,.784)', 'card.bg2': 'rgba(255,255,255,.69)',
  w18: 'rgba(15,23,42,.141)'
};
function themeOf(name) {
  if (name === 'dark') return DARK;
  if (name === 'artDark') return ART_DARK;
  if (name === 'artLight') return ART_LIGHT;
  return LIGHT;
}

const NOW = Date.now();
const iso = (ms) => new Date(ms).toISOString();
// 底部实时行的文案（flow 里会改它，验证「原位更新、不堆叠」）。
let LIVE_TEXT = '思考：…把那条内容校验断言的写法改成直白写法 · 本轮已 13m41s';
const ITEMS = () => ([
  {
    id: 'a1', title: 'WorkBuddy AI', stage: 'needs-me',
    project: 'D:\\githubrepos\\Agentrmc', session_id: 'sess-8f31c2a9',
    session_title: '手机页多选与滑动优化', done: false,
    message: 'WorkBuddy AI：等你确认是否把 0.6.0 插件覆盖安装到本机。',
    updated_at: iso(NOW - 3 * 60e3), attention_since: iso(NOW - 22 * 60e3)
  },
  {
    id: 'a2', title: 'ZCode', stage: 'needs-me',
    project: 'D:\\githubrepos\\Agentrmc\\native', session_id: 'sess-2b91aa40',
    session_title: '打包链路排查', done: false,
    message: '要不要把 dist 里的旧安装包归档？',
    updated_at: iso(NOW - 9 * 60e3), attention_since: iso(NOW - 9 * 60e3)
  },
  {
    id: 'a3', title: 'Qoder CN', stage: 'review',
    project: 'D:\\githubrepos\\Agentrmc\\plugins', session_id: 'sess-77ce0193',
    session_title: '插件版本同步脚本', done: false,
    message: 'Qoder CN：六处清单已对齐 0.6.0，等你验收。',
    updated_at: iso(NOW - 41 * 60e3), attention_since: iso(NOW - 41 * 60e3)
  },
  {
    id: 'a4', title: 'DeepSeek Harness', stage: 'working',
    project: 'D:\\githubrepos\\Agentrmc', session_id: 'sess-4a02be77',
    session_title: '转写队列', done: false,
    message: '正在重跑语音转写的长音频用例，预计 3 分钟。',
    updated_at: iso(NOW - 2 * 60e3)
  },
  {
    id: 'a5', title: 'Qoder', stage: 'needs-me',
    project: 'D:\\githubrepos\\lig-site', session_id: 'sess-5c81de20',
    session_title: '官网预览图重做', done: false,
    message: '要不要把这一批官网改动一起提交并推送？',
    updated_at: iso(NOW - 5 * 60e3), attention_since: iso(NOW - 5 * 60e3)
  },
  {
    id: 'a6', title: 'WorkBuddy', stage: 'review',
    project: 'D:\\work\\weekly-report', session_id: 'sess-9d2f4b18',
    session_title: '设计周报', done: false,
    message: '本周设计周报已生成，等你验收。',
    updated_at: iso(NOW - 16 * 60e3), attention_since: iso(NOW - 16 * 60e3)
  },
  {
    id: 'a7', title: 'OpenSquilla', stage: 'working',
    project: 'D:\\work\\research', session_id: 'agent:main:webchat:aaaaaaa1',
    session_title: '竞品数据整理', done: false,
    message: '正在整理本周竞品数据，预计 10 分钟。',
    updated_at: iso(NOW - 7 * 60e3)
  }
]);

const SESSIONS = () => ([
  {
    exe: 'WorkBuddyAI.exe', name: 'WorkBuddy AI', alive: true, window: true,
    can_dispatch: true, count: 6,
    sessions: [
      {
        id: 'sess-8f31c2a9', title: '手机页多选与滑动优化',
        project: 'D:\\githubrepos\\Agentrmc', updated_at: iso(NOW - 2 * 60e3),
        work_id: 'a1', stage: 'needs-me', can_dispatch: true
      },
      {
        id: 'sess-71ab09f3', title: '语音派发回执排查',
        project: 'D:\\githubrepos\\Agentrmc\\native', updated_at: iso(NOW - 58 * 60e3),
        can_dispatch: true
      },
      {
        id: 'sess-a0c14d82', title: '主题灵感板配色整理',
        project: 'D:\\design\\LigSite', updated_at: iso(NOW - 26 * 3600e3),
        can_dispatch: true
      },
      {
        id: 'sess-tuwen-live', title: '图文编辑器排版联调',
        project: 'D:\\githubrepos\\tuwen-editor', updated_at: iso(NOW - 2 * 3600e3),
        can_dispatch: true
      },
      {
        id: 'sess-no-project', title: '临时排障记录',
        project: '', updated_at: iso(NOW - 3 * 3600e3),
        can_dispatch: true
      },
      {
        id: 'sess-archived', title: '旧图文编辑器备份',
        project: 'C:\\Users\\PC\\Desktop\\tuwen-editor',
        updated_at: iso(NOW - 20 * 86400e3),
        archived: true, can_dispatch: false
      }
    ]
  },
  {
    exe: 'Qoder CN.exe', name: 'Qoder CN', alive: true, window: true,
    can_dispatch: false, count: 1,
    sessions: [
      {
        id: 'sess-77ce0193', title: '插件版本同步脚本',
        project: 'D:\\githubrepos\\Agentrmc\\plugins', updated_at: iso(NOW - 41 * 60e3),
        can_dispatch: false
      }
    ]
  },
  {
    exe: 'OpenSquilla.exe', name: 'OpenSquilla', alive: true, window: true,
    can_dispatch: true, count: 2,
    sessions: [
      {
        id: 'agent:main:webchat:aaaaaaa1', title: '竞品数据整理',
        project: 'D:\\work\\research', updated_at: iso(NOW - 7 * 60e3),
        work_id: 'a7', stage: 'working', can_dispatch: true
      },
      {
        id: 'agent:main:cli:bbbbbbbb', title: '网关连接排查',
        project: 'D:\\work\\research', updated_at: iso(NOW - 3 * 3600e3),
        can_dispatch: true
      }
    ]
  },
  // 以下 4 个本机暂无可读会话：验证服务端/页面不再因 sessions 为空把它们吞掉（共 7 个）。
  { exe: 'Qoder.exe', name: 'Qoder', alive: true, window: true, can_dispatch: true, count: 0, sessions: [] },
  { exe: 'ZCode.exe', name: 'ZCode', alive: true, window: true, can_dispatch: true, count: 0, sessions: [] },
  { exe: 'WorkBuddy.exe', name: 'WorkBuddy', alive: true, window: true, can_dispatch: true, count: 0, sessions: [] },
  { exe: 'DeepSeek Harness.exe', name: 'DeepSeek Harness', alive: false, window: false, can_dispatch: true, count: 0, sessions: [] }
]);

function sessionTranscript(exe, session) {
  if (exe === 'DeepSeek Harness.exe' && session === 'session-new-1') {
    return { total: 1, supported: true, sessionTitle: '新任务', agentExe: exe,
      agentName: 'DeepSeek Harness', sessionId: session, project: 'D:/work/demo',
      messages: [{ id: 'n1', role: 'assistant', at: iso(NOW), text: '新会话已建好。' }],
      requests: [] };
  }
  const agent = SESSIONS().find((a) => a.exe === exe);
  const row = agent && agent.sessions.find((s) => s.id === session);
  if (!row) return null;
  return {
    total: 3, supported: true, sessionTitle: row.title, agentExe: exe,
    agentName: agent.name, sessionId: session,
    // 底部实时行（2026-11-20）：长轮跑着时 transcript 没有新行，native 把进行中
    // 卡片的活动回声 + 本轮时长塞进 live；这里给一条让页面断言得到。
    live: session === 'sess-8f31c2a9' ? { text: LIVE_TEXT, at: iso(NOW - 5e3) } : undefined,
    messages: [
      { id: 'sm0', role: 'user', at: iso(NOW - 760e3),
        text: '请查看文件：D:/githubrepos/Agentrmc/.agentrmc/inbox/sess-8f31c2a9/20261118-204924-965-shot.jpg' },
      { id: 'sm1', role: 'user', at: iso(NOW - 700e3), text: '这个会话现在做到哪一步了？' },
      { id: 'sm2', role: 'assistant', at: iso(NOW - 650e3),
        text: '卡片层级已经拆好了，现在在收滑动阈值和批量动效。产物：'
          + 'rc_probe/mobile_shots/chatAtt-light.png 和 dist/AgentRMC-Setup.exe',
        files: [
          { rel: 'rc_probe/mobile_shots/chatAtt-light.png', name: 'chatAtt-light.png', size: 40960 },
          { rel: 'dist/AgentRMC-Setup.exe', name: 'AgentRMC-Setup.exe', size: 36619313 }] },
      { id: 'sm3', role: 'user', at: iso(NOW - 480e3), text: '继续，把交互再收一下。' },
      // 系统信息行：工具耗时（不是对话气泡，灰色一行）
      { id: 'sm3b', role: 'system', at: iso(NOW - 460e3),
        text: '执行命令 5.7s · python build.py' },
      // 产物清单（messages[].files）由**服务端**合成（native FileRefs::chatFiles）：
      // 宿主摆出来的（present_files / DSH deliverables）在前、正文里提到的补在
      // 后面，每条都到磁盘上核实过，并带作用域——工作区内的给 rel（相对项目根），
      // 项目外的给 abs。页面只渲染，不再自己从正文里认路径（2026-12-19 用户：
      // 修好一个 Agent 的附件、另一个就坏——各宿主的链接写法不一样，页面那套
      // 正则永远认不全）。认路径的回归在 native/tests/file_refs_test.cpp。
      //
      // 这条：present_files 摆出来的产物 + 正文里的中文相对路径，同一份文件
      // 两个来源，合成后只出一张；卡片名带扩展名（2026-11-19 用户截图：卡片叫
      // 「凝蓝_OS8」，下载下来是 file.txt）。
      { id: 'sm4', role: 'assistant', at: iso(NOW - 400e3),
        text: '**已产出**：`产物/OS8成品/凝蓝_OS8.hwt`（43.25 MB）\n\n这个包只有 `.hwt`，没生成释放器 APK。',
        files: [
          { rel: '产物/OS8成品/凝蓝_OS8.hwt', name: '凝蓝_OS8.hwt', size: 45298463 },
          { rel: '产物/_hyperos4_inspect/os8_package_preview.jpg',
            name: 'os8_package_preview.jpg', size: 204800 }] },
      // Qoder / WorkBuddy 的产物是 file:/// URI、文件在项目外（2026-11-25 用户报
      // 「rmc 里 Qoder 会话不显示文件下载到手机」的真凶；中文还是 percent 编码）。
      // 服务端解 URI + 解码 + 核实磁盘后给 abs；.json 验收报告不是可下类型，
      // 服务端根本不列。
      { id: 'sm5', role: 'assistant', at: iso(NOW - 360e3),
        text: '已产出：\n'
          + '- [75 秒成片 · 4500 帧](file:///D:/ld-bili-v150/out/LiquidDesk-1.5.0-75s-4K60-r03.mp4)\n'
          + '- [r03 验收报告](file:///D:/ld-bili-v150/out/verification-r03.json)\n'
          + '- [快休封面](file:///C:/Users/PC/Desktop/%E5%BF%AB%E4%BC%91B%E7%AB%99%E5%B0%81%E9%9D%A2-1920x1080.jpg)',
        files: [
          { abs: 'D:/ld-bili-v150/out/LiquidDesk-1.5.0-75s-4K60-r03.mp4',
            name: 'LiquidDesk-1.5.0-75s-4K60-r03.mp4', size: 104857600 },
          { abs: 'C:/Users/PC/Desktop/快休B站封面-1920x1080.jpg',
            name: '快休B站封面-1920x1080.jpg', size: 807971 }] },
      // WorkBuddy AI 的真实交付形态（2026-12-12 用户实测「文件取不到」）：
      // present_files 给的图标包**没有扩展名**（内容其实是 zip，下载名由服务端
      // 按文件头补 .zip）；同批的 .py 与无后缀说明文本不是可下类型，服务端不列。
      { id: 'sm6', role: 'assistant', at: iso(NOW - 300e3),
        text: '白环已外移 3px 贴边，重出完成。',
        files: [
          { rel: 'assets/icons/icons-OS11边缘折射/预览_高光vs折射_大图.png',
            name: '预览_高光vs折射_大图.png', size: 204800 },
          { rel: 'assets/icons/icons-OS11边缘折射/icons-OS11边缘折射',
            name: 'icons-OS11边缘折射', size: 2048000 }] }
    ],
    requests: []
  };
}

// DSH「新建任务」目录（插件 POST /task/catalog 推来）：预设 / MCP / 工作区 /
// 能力表。新建任务面板的模拟数据。
function DSH_TASK() {
  return {
    exe: 'DeepSeek Harness.exe',
    presets: [
      { id: 'standard', name: '通用', description: '', isDefault: true },
      { id: 'cordis', name: '创造模式', description: '写并装插件/预设', isDefault: false },
    ],
    mcp: [
      { name: 'github', state: 'connected', toolCount: 12, error: '', toggleable: true },
      { name: 'local', state: 'disabled', toolCount: 0, error: '', toggleable: true },
      { name: 'broken', state: 'failed', toolCount: 0, error: 'stdio 起不来', toggleable: true },
    ],
    workspaces: [
      { id: 'w1', path: 'D:/work/demo', title: 'demo' },
      { id: 'w2', path: 'D:/work/other', title: 'other' },
    ],
    drives: ['C:\\', 'D:\\'],
    capabilities: { create: true, mcpToggle: true, mcpProbe: true, skills: true, browse: true },
  };
}

const AGENT_ICON_PNGS = {"W": "iVBORw0KGgoAAAANSUhEUgAAAIAAAACACAYAAADDPmHLAAADR0lEQVR4nO2dS25bMQxFnSDbKOddXbqUrK6ZayMpAqRAJjHs9yzy/s40P4o8oiLZT3769fr34xJseZ4OIMwSAcyJAOZEAHMigDkRwJwIYE4EMCcCmBMBzIkA5kQAcyKAORHAnAhgTgQwJwKYEwHMiQDmRABzIoA5EcCcCGDOy8WE9fb77p+pP+8XdZ5UHww5UnBHIaQE2FF0dRnoBegsuqIMtAIgFF5BBDoBEAvPLALVNpCh+Exx0nQApoSydQP4DsBcfIb4oQVAT57COCCXAOSEqS0JcB1AufiI44MSAC05DuOEEQApKU7jhREgGAuAMhscxz0uAEISnMf/7Dx4FCbzMN4BwixjAmT2Y+Rj5CRwsvi3nMQt8PgeicWbQu9Nan37fvVO1d4BWN+3t0jjtuwAOxJYX79TrSO0/hPYkbzds6caZmenZFLbwK7WWWAv6Z5BRoDuopSIBG0C7GxrU8WojX+3axmg7wDTM7HIOwG1ACjJL5A4YAVQ2zp10ZE32g6ANusKLB7rg6Cjs6tIi2jXAc4U6rPwP7XWdeVru+OSFQBp/b81lkUYs1UH6EjkApJgJ3QCHGmzR4u5DO4VohMgPBZ5Ac628iW+FMgLEK4TAcyJAOZEAHPkBTi7LSuybd29yAsQxAToPJypxkOnKegEmHg4RJntAiAl8tZYijBmqw5w9iXbn5JaV762O64pbN8QgjTLJ6HsAIizbYHFAyVAZhtu3mg7ANKsWyBx2AmAkPxFXPxWARQeo1J83I2+A0xJsMhnvpwAnUVZIsVvF0DhcoUlcMmF/EHQ/yKx3hHUicU1cUzHu5Vr4h7P9yKi3xNo85ExTklGPjEd2wXkeBgjH1LbwEAmQLrAfB7GO4C7BDU8/nEBEJLgPG4IAcIcMAIgzAbH8cIIgJQUp3FCCYCWHIfxQX54tOJpYYEVHrYDMCRNaRzQAqAnTyF+6CWAeUko8MLTdADGpBZJnHQdAL0bFFHh6QVAEqEICy8jgMNn++1ESoDdMpRI0S0EcLz39wg2AgSBbWB4PBHAnAhgTgQwJwKYEwHMiQDmRABzIoA5EcCcCGBOBDAnApgTAcyJAOZEAHMigDkRwJwIYE4EMCcCmBMBzPkH5vc3A7sD7NEAAAAASUVORK5CYII=", "Z": "iVBORw0KGgoAAAANSUhEUgAAAIAAAACACAYAAADDPmHLAAACcUlEQVR4nO3dsU0DYRAF4TOiEiJSCtiAhKJJCFwYaAMSpBO2OYv938xUgHjf+iyD5NPT88vnZtge/vsHsP9NAPAEAE8A8AQATwDwBABPAPAEAE8A8AQATwDwBABPADudP943QgIAj98JAJ4AwNffCQA8ficAeAIAX38nAHgC2LjX3+EBnMHjd3gAe9Xr20YIDeAMv340AMeHAzAwAK8fDMDx4QAMDMDrBwNwfDgAAwPw+uEADAzA6wcDcHw4AAMD8PrBABwfDsDAALx+MADHhwM4qoL8P2AUAK8fDMDx4QAMDMDrhwMwMACvHwzA8eEADAzA6z+u02rfGpY0fg34xHHJV4CEasD4ywFIuv4pLQMgafwacv1LAUipBo2/DICU669h4y8BIGX8qY0HkFINvP7xAFKuv4aOPx5AQjV4/NEAUq5/eiMBpIxfw69/LICEaoHxRwJIuP5aZPxxABLGX61RABKqha5/FICE66/Fxu8eN9gvLwFa5CvA6tWC148DcK/rr0XHxwG4R7Xw+J0A4AkAfP0oAEc//ytgfBSAI6uQ8TsBwBMA+Po7AYDHxwA44g1gBY6PAWD7CQB8/Z0AwOMjAPjnXziAv1Th198JADx+JwDw+PEAfP7DAdxSga6/EwB4/E4A4PE7AcCLBXDNG8CCXn80gEsr8PgbHUDBx9/oACwUwCXPf68/GMBvOT4cgIEBeP1gAI4PALD3BtDxIQDsuhAAvH4wAMcHAfj5/Hd8GAC7vlgAXj8YgOMDAXw//x0fCsBuKwqA1w/48mg7tqhXALs+AcATADwBwBMAPAHAEwA8AcATADwBwBMAPAHA+wLCgpVu7wexZgAAAABJRU5ErkJggg==", "Q": "iVBORw0KGgoAAAANSUhEUgAAAIAAAACACAYAAADDPmHLAAACc0lEQVR4nO3dgVHDMBAFUcdDLQwUFxWj5hhoBmqwiX3/tLsVcNKz7GSG+PH8+P7dDNte/QdYbQKAJwB4AoAnAHgCgCcAeAKAJwB4AoAnAHgCgCcAeAKAJwB4AoAnAHgCgCcAeAKAJwB4AoAnAHhvW8Pm1/uW2vj82Tr16PKPIcmb3hlDNICOm94NQySAlTY+HULcQ+DKm584XxSAtMUhzBlxC0haENotofwEIG9+wvw7efiUKtehDICbn7EeLb8JTLh3roK65CHwPwuVuPGd57sdwNnF6bDxHWe9FcCZBem48Z3mLv8YuPrmp8+xp14FyYt2pqPz3PVAGXkCrLb5yXNFArDFABw5zhKvkld2ZL47bgOeAPCiAKx+9SfOeTmAjl+PJnX1+sWcAElXBWneGABWkwDgCQCeAOAJAJ4A4AkAngDgCQCeAOAJAJ4A4AkAngDgCQCeAOAJAJ4A4AkAngDgCQCeAOAJAJ4A4AkAngDgCQCeAOAJAJ4A4AkAngDgCQCeAOAJAJ4A4MUAoP2a2AyZd6f8GlbXxsXrF3MCJF0VpDmjANiiANJ+ILmyGfbD2Z4A8CIBrHoKzMC5dvorU+ivzIk8AVZDMIPn8L2BF+Z7A1+8MF2+WJqN5it5dewrjsVECLPhTG1fHp18X+1U2UNg4hVcWdV6lH4KEEH9OpR/DKQjGMXzlz0E0u/rIwR++QmQuCikOaMApC0OYb6oW8DKt4QRtvEtAHTHMEI3vSWALhhGg01vD8AWfgi0exMAPAHAEwA8AcATADwBwBMAPAHAEwA8AcATADwBwBMAPAHAEwA8AcATADwBwBMAPAHAEwC8P7puv1Z+JpPdAAAAAElFTkSuQmCC", "QC": "iVBORw0KGgoAAAANSUhEUgAAAIAAAACACAYAAADDPmHLAAACtklEQVR4nO3da07cQBQF4SFS7l7Jgshe+0+iKEgEYjP24PH0PVW1AqT++jRP8fT95fnXxbB9e/QHYI9NAPAEAE8A8AQATwDwBABPAPAEAE8A8AQADw9gPL9cyOEB0EMDGK+3n7wCaAAmAHzYBfg4+wP6DGABGBjA2m0fwBVAArC3BAAPB+DazA/YM4ADYO8TADwUgK3zPkDPAAqAgQHsvdUDsgIYALacAOAhANw65wPwDCAA2HoCgBcP4KszPsKfgXgA9nkCgBcN4Kj5HsHPQDQAAwM4+taO0BWIBWDbEgC8SAD3musR+AxEArDtCQBeHIB7z/QIewbiABgYwFm3cwStQBQA258A4MUAOHuWR8gzEAPAbuup87+MmekW1s8fl461BDDTwXeH0AbAzIfeGcPUADoeejcM0wFIOvQOGKYBQDj4GSE8FADx0GfDcDoAD30uDKcB8ODnhHBXAB76/BgOB+Ch98JwCAAPvS+GLwHw4PtD2A3AQ8/C4AKEdNoCLOUqQD8HWEoMwK8C1hID8PsAa4kB+J3ApYQA/VnAUmIA/jRwLSKGov8+ABVCTXDw0wJIxVATHXobAN0x1KSH3hJAFwzV4NDbA5gRQjU7+AgAj8ZQTQ/93/zjUHgxAM6+jRVw+6MA2G0JAF4UgLNmuULmPw6A7S8OwL1vZwXd/kgAti8BwIsEcK+ZrrD5jwVg2xMAvFgAR891Bc5/NADbVjSAo25thd7+eAB2PQHAiwfw1fmu4PlHALDPEwA8BIBbZ7zC5x8DwNYTADwMgL1zXoD5RwGw5VAAtt7qgtx+HAD7PwHAwwG4Nu8Fmn8kAHufAOAhAazNfMHmHwvA3sIC+HjbC3j70QDsbwKAhwZQr7NPnf8LHYAJ4EK+/X9yAeAJAJ4A4AkAngDgCQCeAOAJAJ4A4AkA3m993uY7LsaWkwAAAABJRU5ErkJggg==", "DS": "iVBORw0KGgoAAAANSUhEUgAAAIAAAACACAYAAADDPmHLAAAD4ElEQVR4nO2d23FbMQxEZU86cA0pBZWkglTiglBSJjUk4w9/RBN5ZIsk9rUF2CD2EIQo3Kun7z9+/blEtnqeDiCaVQAwVwAwVwAwVwAwVwAwVwAwVwAwVwAwVwAwVwAwVwAwVwAwVwAwVwAwVwAwVwAwlz0A/fpycdaT60jY/4yvn78vbrID4J4dX0YgWB0B95b7NjoWLCrAI4aWeDWQBmDlTi5RECQB2FnCSwwEuR5g9/ndYv2BTAWYMKYEqgE9AAg7sohBoAUAwXgFECh7AETzkeOSqQBMCS6SakABAJPxbCBAA8BsPAsIkAAoGY8OAlwTqGw+4vpgKgBaYlyqwTgAjsYjgTAGQIzHAGGkB4j5OHk5WgFiPF41OAJAjMcFYSsAMR4fhG09QMznyOfyChDjuarBMgBiPCcIqQCEgqwA10pF4GgEn5XvuZVUm/KZewBwUd8DXCvHgulN4LUCAs7ROfJlUPoDnLxkHgBAlvMA13I8FgrgkxIMAE4gFIDxsEOhSMlxWB9cBVCtBgVmPAUACiAUqPFUADCCUODGUwLAAEKRGA/bBDInuUDjkqsAaNWgCI3fVgFOG/KW/CkDauB/r87vt8vGIE8m5/1/nQCwBoCjGAq9FST7LkFcy6o4jjSBCsdCCZR7iKlgtvJZwPGuiG1LD6DQHxSw8XAVgGmHIf5eQA/mb/wiCKk/KNFzfmsFYH8le7++0Jf7R+KHfDSM+WaNLU/Qj4YpgdCgeVneA6wMbvp8VDef6gURjNWgCdZP92gYAwhNtF7aR8MQQWjC9R2fB1h9riOA0MRrknhR5CQETb6O8Ykg1gQ2adxwALAltEnipAMA/Sxt4NhkZgJXfxmzyrRevOsfWeNqELdeBT9q5nS5baByvzKvdDOBp41oUONX/t2jAKwKeLcxDWT8iXxSzgTuMqmBzD85Ezg2D4AEwiqdXhMMAJMzbQgg1OAa7GcC2R8N68wE/ptQlmQWUKyZCdyYXFXjLWYCE8vQdwFIib/n83ST3188IpuZwI9u1FrkBvMrspsJvHWn3kLfYXxGtjOB108E9YInhJDWd68yE2g+K5CZwAfFuOuhJoJYE9ikccMBwJbQJomTDgD0s7SBY5MBAHWXNVg88gCgJL6FjacA4F3OM4G7RQGA60zgCY2/JAqlqWtD8+kqANIkDbvx9AAggVCExssAMAlCERtP2QMgmVEC5ktVAJaZQDRJAuDe2X9G0gCgzAQiS6YH+EhfNbHEzbepAKdnApl0/AcjpvXRj0eUkfG2FSAy7AGi2woA5goA5goA5goA5goA5goA5goA5goA5goA5voL0zfZq4YNIuAAAAAASUVORK5CYII=", "S": "iVBORw0KGgoAAAANSUhEUgAAAIAAAACACAYAAADDPmHLAAADNElEQVR4nO2dPY7bMBBGvUGQS6TnFdOkzCXDPudIsMC6CVysbIn8ft6rd+HhzOOIokzr7fePb39vUMuX3QHAXhCgHAQoBwHKQYByEKAcBCgHAcpBgHIQoBwEKAcBykGAchCgHAQoBwHKQYByEKAcBCgHAcpBgHIQoBwEKAcBykGAcr7eShi//hz+n/nz+y2dt9SjYc8UvFGIKAGuKHq6DBECrCx8mgjWAuwsfIoIlgIoFd5dBCsBlAvvKoLNPoBT8Z3itRDAJZmOcUtfAs5O4JG2PDZ+9kpkBTijAGcmfYjFEy3Aq8m+MtFDOLYIAZ5N8I7EDqNYLRaBbgmdT36u0uLQ+mmgwkyaHzEoFdWyAxxNoELxX4lHRRgJAdyL7yzBdgFSiu8qwXYBkorvFud2AY7Y75TU3buOcR3ArfhOcW8T4LPWOyTxjPh3dQGLDgBhArTMfocuINsBUoqvPp7lAuy+71VnLM6PbAeAYgFU22XiuJYKQPvXy5NcB1CcJcnjs/4+wB2OhgUK4HK5GObPM5Z9J9CloEqsEEZuDQBBHYBZr98NLhGAwvuIcKoAFN5PhNMEuKr4rw5U4UjXEM2N3G2g4m3SVeNS6ZZSAjxKSoIUQ6TYj2ANYIrcGsDFeHem8l3A/yBC6T7AI5DhOGwFQ86zgM/a/P53CSv/V8e2KgdSt4GOR6umuayyAjQVYSdyj4PTF4tDbHxLBWCm6uVJrgMozpLkcUkKAMECcBnQyo9sB1Bsl4nj2SKA8nHptuPwsh0AwgVo6QJDePbbdABXCYZB3FsFcNnvTz4yZtEB3CQYJnFKCOD206ppP327XYAkCYZZ8WUESJBgGBbf/vsA96TvTOYQE9G2Azi+gmWYveLG4qVR6m/mGsKxxQigcqhTOZ54Ad7hzaHlAiQstKbgrJddBLom0TluCwFckukYr8UlwOmSME0Kby2AogjTrPARAtzhaFi5ADtEmKYzPlqAq2WYIUWvEOAMIWZgwWsFAPN9ALgGBCgHAcpBgHIQoBwEKAcBykGAchCgHAQoBwHKQYByEKAcBCgHAcpBgHIQoBwEKAcBykGAchCgHAQoBwHKQYBy/gFx83BlDvuxZwAAAABJRU5ErkJggg=="};
function agentIconPngBuf(agent) {
  const a = String(agent || '');
  if (a.indexOf('WorkBuddy') >= 0 || a.indexOf('workbuddy') >= 0) return Buffer.from(AGENT_ICON_PNGS['W'], 'base64');
  if (a.indexOf('Qoder CN') >= 0 || a.indexOf('qoder') >= 0 && a.indexOf('cn') >= 0) return Buffer.from(AGENT_ICON_PNGS['QC'], 'base64');
  if (a.indexOf('Qoder') >= 0 || a.indexOf('qoder') >= 0) return Buffer.from(AGENT_ICON_PNGS['Q'], 'base64');
  if (a.indexOf('ZCode') >= 0 || a.indexOf('zcode') >= 0) return Buffer.from(AGENT_ICON_PNGS['Z'], 'base64');
  if (a.indexOf('DeepSeek') >= 0 || a.indexOf('harness') >= 0) return Buffer.from(AGENT_ICON_PNGS['DS'], 'base64');
  if (a.indexOf('Squilla') >= 0 || a.indexOf('squilla') >= 0) return Buffer.from(AGENT_ICON_PNGS['S'], 'base64');
  const keys = Object.keys(AGENT_ICON_PNGS);
  let h = 0; for (let i = 0; i < a.length; i++) h = (h * 31 + a.charCodeAt(i)) >>> 0;
  return Buffer.from(AGENT_ICON_PNGS[keys[h % keys.length]], 'base64');
}

function state(theme) {
  const witems = ITEMS().map((i) => ({
    ...i, done: i.done || ACK.has(i.id),
    // 模拟服务端 lanShellState 下发的头像 URL；a7 给 404 地址验证字母兜底。
    icon: i.id === 'a7' ? '/m/agenticon?agent=missing&v=1'
      : ('/m/agenticon?agent=' + encodeURIComponent(i.agent_exe || i.title) + '&v=1'),
  }));
  return {
    theme: themeOf(theme),
    work: { items: witems,
      // 与 lanShellState 新口径一致：attention_count 只数 needs-me（3 待处理 + 2 待验收 + 2 进行中）。
      attention_count: witems.filter((i) => i.stage === 'needs-me' && !i.done).length },
        dispatch: { noticeId: '', notice: '', noticeExe: '', draftId: '', draftText: '',
          dshTask: DSH_TASK(), dshModels: DSH_MODELS() },
    health: { bridge: true, uptime_seconds: 5400, workers: [{ alive: true }, { alive: true }], spool_pending: 0, problems: [] },
    meta: { version: '0.6.0', devices: 2, listening: true },
    // 第三个页签（应用页）：与 AppPage::webState() 同结构。图标用 1px PNG 占位，
    // 真机上这里下发的是一张张真实 exe 图标的 data URL。
    apps: {
      summary: '本机找到 5 / 8 个 · 语音启动要用本地识别（SenseVoice / Qwen3）；'
        + '转发热键时语音交给前台应用。想用手上的遥控器，'
        + '可以在「按键映射」里把「打开 xx」设成某个键的单击 / 双击 / 长按。',
      voiceLaunch: true,
      systemControl: true,
      rows: APPS().map((r) => ({ ...r }))
    }
  };
}

// DSH 模型目录（真机由插件 POST /models 推来）。放进默认 state：2.5s 轮询的
// load() 会把 page.evaluate 临时注入的 STATE 覆盖掉，否则用例会偶发丢模型行。
function DSH_MODELS() {
  return [{ providerId: 'tr', name: '基元律动', models: ['glm-5.3-flash'],
    details: { 'glm-5.3-flash': { name: 'GLM 5.3 Flash',
      efforts: [{ id: 'off', name: 'off' }, { id: 'high', name: 'high' }],
      defaultEffort: 'high' } } }];
}

// 应用页行：名称/状态/是否可点，覆盖「能启动 / 没装 / 自定义」三种。
// 应用页夹具图标：64px 圆角方块 + 首字母（真机由 AppPage 下发真实 exe 图标）。
function appIconFixture(label, bg) {
  const svg = `<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">`
    + `<rect width="64" height="64" rx="14" fill="${bg}"/>`
    + `<text x="32" y="42" font-family="Segoe UI, sans-serif" font-size="28" font-weight="700"`
    + ` fill="#fff" text-anchor="middle">${label}</text></svg>`;
  return 'data:image/svg+xml;base64,' + Buffer.from(svg).toString('base64');
}

// 与 AppPage::webState 的 appStateShort 同口径：只有「没装 / 网址」会带 state 文案，
// 装了的应用 state 为空（状态细节只在 tooltip）。
function APPS() {
  return [
    { id: 'browser', name: '浏览器', state: '', stateTip: '系统默认浏览器 · chrome.exe', found: true, custom: false, customPath: '', icon: appIconFixture('M', '#4f8cff') },
    { id: 'chrome', name: 'Chrome', state: '', stateTip: '开始菜单 · Chrome.lnk', found: true, custom: false, customPath: '', icon: appIconFixture('C', '#34a853') },
    { id: 'jianying', name: '剪映', state: '', stateTip: 'Windows 应用', found: true, custom: false, customPath: '', icon: appIconFixture('剪', '#111827') },
    { id: 'qoder', name: 'Qoder', state: '', stateTip: '开始菜单 · Qoder.lnk', found: true, custom: false, customPath: '', icon: appIconFixture('Q', '#111827') },
    { id: 'codex', name: 'Codex', state: '没装', stateTip: '开始菜单里没有这个应用的快捷方式', found: false, custom: false, customPath: '', icon: appIconFixture('X', '#6b7280') },
    { id: 'custom:opensquilla', name: 'OpenSquilla', state: '', stateTip: 'D:\\apps\\OpenSquilla\\OpenSquilla.exe', found: true, custom: true, customPath: 'D:\\apps\\OpenSquilla\\OpenSquilla.exe', icon: appIconFixture('OS', '#7c3aed') }
  ];
}

let CURRENT_THEME = 'light';
const ACK = new Set();
const HIDDEN_AG = [];
// 配对流程夹具（重复配对用例用；平时 on=false，/m/state 不鉴权，不影响其他场景）。
// 行为对齐 LanWebServer：有效设备 cookie 再配对复用原记录并轮换令牌，无 cookie
// 的新设备才新增一条。
const PAIR = { on: false, code: '测试配对码', devices: [], next: 1, calls: 0, reqs: [] };
function pairCookie(req, name = 'armc_dev') {
  const re = new RegExp('(?:^|;\\s*)' + name + '=([^;]+)');
  const m = re.exec(req.headers.cookie || '');
  return m ? m[1] : '';
}
const UPLOADS = [];  // /m/upload 收到的定位参数 + 文件名/字节数，附件断言用
const FILES = [];    // /m/files、/m/file 收到的 query，电脑文件面板断言用
const HOST_TASKS = [];  // hostTask 收到的请求（新建任务面板断言用）
const REFUSED = [];  // /m/file 回「类型不许下」的请求（方法 + query）
// 演示图：假服务给图片用。用一张真正能看清的 480x360 渐变，
// 否则图片查看器截图里只有一片黑，看不出「点图弹大图」。
function makeDemoPng(w, h) {
  // 手写一张不压缩（store）的 RGB PNG：尺寸小、无依赖、不用 zlib 参数。
  const crcTable = [];
  for (let n = 0; n < 256; n++) {
    let c = n;
    for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
    crcTable[n] = c >>> 0;
  }
  const crc32 = (buf) => {
    let c = 0xffffffff;
    for (const b of buf) c = crcTable[(c ^ b) & 0xff] ^ (c >>> 8);
    return (c ^ 0xffffffff) >>> 0;
  };
  const chunk = (type, data) => {
    const len = Buffer.alloc(4); len.writeUInt32BE(data.length);
    const td = Buffer.concat([Buffer.from(type, 'ascii'), data]);
    const crc = Buffer.alloc(4); crc.writeUInt32BE(crc32(td));
    return Buffer.concat([len, td, crc]);
  };
  const ihdr = Buffer.alloc(13);
  ihdr.writeUInt32BE(w, 0); ihdr.writeUInt32BE(h, 4);
  ihdr[8] = 8; ihdr[9] = 2;  // 8-bit RGB
  const raw = Buffer.alloc((w * 3 + 1) * h);
  for (let y = 0; y < h; y++) {
    const off = y * (w * 3 + 1);
    raw[off] = 0;  // filter none
    for (let x = 0; x < w; x++) {
      const p = off + 1 + x * 3;
      raw[p] = 40 + Math.round((x / w) * 150);            // R
      raw[p + 1] = 90 + Math.round((y / h) * 120);        // G
      raw[p + 2] = 200 - Math.round((x / w) * 110);       // B
    }
  }
  const idat = require('node:zlib').deflateSync(raw);
  return Buffer.concat([
    Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]),
    chunk('IHDR', ihdr), chunk('IDAT', idat), chunk('IEND', Buffer.alloc(0)),
  ]);
}
const PNG_1PX = makeDemoPng(480, 360);

// 下载进度夹具（2026-12-13）：页面自己下的文件（≤256MB）要按字节报进度，
// 这里给一个「按片慢慢发」的 slow.bin，行为由 DLFIX 的旋钮决定，每条用例自己拨：
//   size/chunk/every  总大小 / 每片字节 / 每片间隔（ms）
//   ranges            是否支持 Range 并在 HEAD 里宣传（zip 包壳的实体是 false）
//   headMs            HEAD 延迟——验「正在连接电脑…」的不定长态
//   huge              HEAD 谎报一个这么大的 Content-Length（>256MB → 交给浏览器）
//   get               GET 的状态码（404＝探活时还在、真下的时候没了）
//   cutAt             第几段（0~3）发到一半把连接掐断——验并行失败后的退路
// 链接名是 slow.bin，服务端给的名字却是「慢速成片-r03.mp4」：页面必须用后者。
const DLFIX = {};
const DLREQ = [];   // slow.bin 收到的每条请求：方法 / Range / 结果 / 时刻
let DLBUF = Buffer.alloc(0), DLSHA = '';
function dlFixReset(o) {
  Object.assign(DLFIX, { on: true, size: 300 * 1024, chunk: 100 * 1024, every: 100,
    ranges: true, headMs: 0, huge: 0, get: 200, cutAt: -1 }, o);
  DLREQ.length = 0;
  DLBUF = Buffer.alloc(DLFIX.size);
  crypto.randomFillSync(DLBUF);
  DLSHA = crypto.createHash('sha1').update(DLBUF).digest('hex');
}
function serveSlow(req, res) {
  const head = req.method === 'HEAD', size = DLBUF.length;
  const m = DLFIX.ranges ? /^bytes=(\d+)-(\d*)$/.exec(req.headers.range || '') : null;
  const from = m ? +m[1] : 0;
  const to = m ? Math.min(m[2] ? +m[2] : size - 1, size - 1) : size - 1;
  const rec = { method: req.method, range: req.headers.range || '', status: head ? 200 : (m ? 206 : DLFIX.get),
    at: Date.now(), endAt: 0, done: false, aborted: false, cut: false };
  DLREQ.push(rec);
  const headers = {
    'Content-Type': 'application/octet-stream',
    'Content-Disposition': 'attachment; filename="slow.bin"; filename*=UTF-8\'\'' +
      encodeURIComponent('慢速成片-r03.mp4'),
  };
  const finish = () => { rec.done = true; rec.endAt = Date.now(); };
  if (head) {
    setTimeout(() => {
      finish();
      res.writeHead(200, { ...headers, 'Content-Length': DLFIX.huge || size,
        ...(DLFIX.ranges ? { 'Accept-Ranges': 'bytes' } : {}) });
      res.end();
    }, DLFIX.headMs);
    return;
  }
  if (DLFIX.get !== 200) {
    finish();
    res.writeHead(DLFIX.get, { 'Content-Type': 'application/json' });
    return res.end('{"ok":false,"error":"file_missing"}');
  }
  res.writeHead(m ? 206 : 200, { ...headers, 'Content-Length': to - from + 1,
    ...(m ? { 'Content-Range': 'bytes ' + from + '-' + to + '/' + size } : {}),
    ...(DLFIX.ranges ? { 'Accept-Ranges': 'bytes' } : {}) });
  // 客户端先断（取消 / 并行失败后页面掐掉其余几路）：服务端这边看得到。
  res.on('close', () => { if (!rec.done && !rec.cut) rec.aborted = true; });
  let pos = from;
  const step = DLFIX.chunk || size;
  const part = Math.floor(from / Math.ceil(size / 4));
  const timer = setInterval(() => {
    if (DLFIX.cutAt === part && pos - from >= 2 * step) {
      clearInterval(timer); rec.cut = true; res.destroy(); return;
    }
    const end = Math.min(pos + step, to + 1);
    res.write(DLBUF.subarray(pos, end));
    pos = end;
    if (pos > to) { clearInterval(timer); finish(); res.end(); }
  }, DLFIX.every);
}

function startServer() {
  return new Promise((resolve) => {
    const server = http.createServer((req, res) => {
      const url = new URL(req.url, 'http://127.0.0.1');
      const theme = url.searchParams.get('theme') || CURRENT_THEME;
      if (url.pathname === '/m/agenticon') {
        const agent = url.searchParams.get('agent') || '';
        if (!agent || agent.startsWith('missing')) {
          res.writeHead(404, { 'Content-Type': 'application/json' });
          return res.end('{"ok":false}');
        }
        res.writeHead(200, { 'Content-Type': 'image/png', 'Cache-Control': 'private, max-age=86400' });
        return res.end(agentIconPngBuf(agent));
      }
      if (url.pathname === '/m/state') {
        if (PAIR.on) {
          const dev = PAIR.devices.find((d) => d.token === pairCookie(req));
          if (!dev) {
            res.writeHead(401, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' });
            return res.end('{"ok":false}');
          }
          dev.lastSeen = iso(Date.now());
        }
        res.writeHead(200, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' });
        return res.end(JSON.stringify(state(theme)));
      }
      if (url.pathname === '/m/pair') {
        let body = '';
        req.on('data', (c) => (body += c));
        req.on('end', () => {
          PAIR.calls++;
          let obj = {};
          try { obj = JSON.parse(body || '{}'); } catch { /* 坏请求按错码处理 */ }
          PAIR.reqs.push(obj);
          if (!PAIR.on || String(obj.code || '').trim() !== PAIR.code) {
            res.writeHead(401, { 'Content-Type': 'application/json' });
            return res.end('{"ok":false}');
          }
          const token = pairCookie(req);
          const deviceId = String(obj.deviceId || pairCookie(req, 'armc_did') || '').trim();
          let dev = PAIR.devices.find((d) => d.token === token);
          if (!dev && deviceId) dev = PAIR.devices.find((d) => d.deviceId === deviceId);
          if (dev) {
            const nm = String(obj.name || '').trim();
            if (nm) dev.name = nm;
            if (deviceId) dev.deviceId = deviceId;
            dev.lastSeen = iso(Date.now());
          } else {
            dev = {
              id: 'd' + (PAIR.next++),
              name: String(obj.name || '手机').trim() || '手机',
              deviceId,
              pairedAt: iso(Date.now()), lastSeen: iso(Date.now()),
              token: 'tok-' + (PAIR.next++),
            };
            PAIR.devices.push(dev);
          }
          if (dev.token === token) dev.token = 'tok-' + (PAIR.next++);
          res.writeHead(200, {
            'Content-Type': 'application/json',
            'Set-Cookie': 'armc_dev=' + dev.token + '; Path=/m; HttpOnly; SameSite=Strict; Max-Age=31536000',
          });
          res.end('{"ok":true}');
        });
        return;
      }
      if (url.pathname === '/m/sessions') {
        const all = SESSIONS().map((a) => ({ ...a, icon: '/m/agenticon?agent=' + encodeURIComponent(a.exe) + '&v=1' }));
        const agents = all.filter((a) => !HIDDEN_AG.includes(a.exe));
        const hidden_agents = HIDDEN_AG.map((exe) => {
          const a = all.find((x) => x.exe === exe);
          return { exe, name: a ? a.name : exe, icon: '/m/agenticon?agent=' + encodeURIComponent(exe) + '&v=1' };
        });
        res.writeHead(200, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' });
        return res.end(JSON.stringify({ agents, hidden_agents, generated_at: iso(Date.now()) }));
      }
      if (url.pathname === '/m/session') {
        const exe = url.searchParams.get('exe') || '';
        const session = url.searchParams.get('session') || '';
        const chat = sessionTranscript(exe, session);
        if (!chat) { res.writeHead(404); return res.end('no'); }
        res.writeHead(200, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' });
        return res.end(JSON.stringify(chat));
      }
      if (url.pathname === '/m/transcript') {
        res.writeHead(200, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' });
        return res.end(JSON.stringify({
          total: 3, supported: true, sessionTitle: '手机页多选与滑动优化',
          agentExe: 'WorkBuddyAI.exe',
          messages: [
            { id: 'm1', role: 'user', at: iso(NOW - 600e3), text: '把手机页的多选和滑动再打磨一下' },
            { id: 'm2', role: 'assistant', at: iso(NOW - 540e3),
              text: '好，我先把卡片拆成手势层和卡面层。安装包已出 dist/AgentRMC-Setup.exe，'
                + '截图在 rc_probe/mobile_shots/chatAtt-light.png 。' },
            { id: 'm3', role: 'user', at: iso(NOW - 300e3), text: '动效要轻，别挡着看内容' }
          ],
          requests: []
        }));
      }
      if (url.pathname === '/m/upload') {
        let body = '';
        req.on('data', (c) => (body += c));
        req.on('end', () => {
          const name = decodeURIComponent(req.headers['x-agentrmc-filename'] || 'f.bin');
          const rec = {
            id: url.searchParams.get('id') || '',
            session: url.searchParams.get('session') || '',
            project: url.searchParams.get('project') || '',
            name, size: Buffer.byteLength(body),
          };
          UPLOADS.push(rec);
          console.log('[upload]', JSON.stringify(rec));
          res.writeHead(200, { 'Content-Type': 'application/json' });
          res.end(JSON.stringify({
            ok: true, code: 200, name, size: rec.size,
            path: 'D:/githubrepos/Agentrmc/.agentrmc/inbox/sess-8f31c2a9/20261118-' + name,
          }));
        });
        return;
      }
      // 电脑文件（会话 inbox）：列表 + 下载。
      if (url.pathname === '/m/files') {
        FILES.length = 0;
        FILES.push({ req: url.search });
        res.writeHead(200, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' });
        return res.end(JSON.stringify({
          ok: true,
          files: [
            { name: '会议记录.md', size: 2048, mtime: iso(NOW) },
            { name: '截图一.png', size: 40960, mtime: iso(NOW - 60e3) },
            { name: 'missing.txt', size: 0, mtime: iso(NOW - 120e3) },
            { name: 'renamed.png', size: 1024, mtime: iso(NOW - 150e3) },
          ],
          artifacts: [
            { rel: 'dist/AgentRMC-Setup.exe', name: 'AgentRMC-Setup.exe',
              size: 36619313, mtime: iso(NOW - 30e3) },
          ],
          // 正文里提到的项目外产物（桌面）：面板要看得见、也要能下（abs 形态）。
          mentioned: [
            { abs: 'C:/Users/PC/Desktop/LiquidDesk-1.4.7-B站封面-4x3.jpg',
              name: 'LiquidDesk-1.4.7-B站封面-4x3.jpg', size: 807971,
              mtime: iso(NOW - 90e3), stale: false },
          ],
        }));
      }
      if (url.pathname === '/m/file/resolve') {
        // 失效链接兜底：原路径 404、同一目录里有同名文件时，这里 200。
        // 只有 renamed.png 能兜底找到；missing.txt 两级都失败。
        FILES.push({ resolve: url.search, method: req.method });
        if (url.searchParams.get('name') === 'missing.txt') {
          res.writeHead(404, { 'Content-Type': 'application/json' });
          return res.end('{"ok":false,"error":"file_missing"}');
        }
        const headers = {
          'Content-Type': 'application/octet-stream',
          'Content-Disposition': 'attachment; filename="a.txt"',
        };
        if (req.method === 'HEAD') { res.writeHead(200, headers); return res.end(); }
        res.writeHead(200, headers);
        return res.end('DOWNLOAD');
      }
      if (url.pathname === '/m/file') {
        if (DLFIX.on && url.searchParams.get('name') === 'slow.bin') return serveSlow(req, res);
        // 真实下载契约：文件名/类型由服务端 Content-Disposition 定；
        // 文件不在了回 404 JSON，页面先 HEAD 探活，不该把 404 存成 file.txt。
        // renamed.png 模拟「正文给的路径已失效」（原路径 404，resolve 兜底找到）。
        if (url.searchParams.get('name') === 'missing.txt' ||
            url.searchParams.get('name') === 'renamed.png') {
          res.writeHead(404, { 'Content-Type': 'application/json' });
          return res.end('{"ok":false,"error":"file_missing"}');
        }
        // 无后缀的文本产物：文件在电脑上，但扩展名白名单与文件头都认不出 →
        // 404 + X-AgentRMC-Error: file_refused。页面靠 HEAD 探活，HEAD 没有
        // body，「不在」和「不许下」只能靠这个应答头区分。
        if ((url.searchParams.get('rel') || url.searchParams.get('abs') || '')
            .endsWith('/说明')) {
          REFUSED.push({ file: url.search, method: req.method });
          res.writeHead(404, { 'Content-Type': 'application/json',
            'X-AgentRMC-Error': 'file_refused' });
          return res.end('{"ok":false,"error":"file_refused"}');
        }
        FILES.push({ file: url.search, method: req.method });
        // 图片给真 PNG：否则 <img> 解不出来、onerror 把缩略图退化成
        // 文件条，「点图查看」的断言就够不着了。下载字节断言用的是
        // 非图片名（a.txt），不受影响。
        // 图片可能走 name=（inbox）也可能走 rel=/abs=（对话里的图），
        // 所以看整个 query 里的扩展名，不能只看 name。
        // 真服务的名字取「解析后的真实文件」（name / rel / abs 的 basename），
        // disposition 一律 attachment（图片也是）；<img src> 是子资源，
        // 不受 disposition 影响，所以缩略图照样出得来。
        const qName = url.searchParams.get('name') || '';
        const qRel = url.searchParams.get('rel') || '';
        const qAbs = url.searchParams.get('abs') || '';
        const full = qName || qRel || qAbs || 'a.txt';
        const bare = full.split(/[\\/]/).pop() || 'a.txt';
        // 无后缀的产物（WorkBuddy AI 的图标包 icons-OS11边缘折射）：真服务端按
        // 文件头认出 zip，在 Content-Disposition 里补上 .zip
        // （native FileRefs::sniffedExt / downloadName）。页面猜不出类型，
        // 文件名只能由服务端给——下载契约本来就是这条。
        const fname = /\.[A-Za-z0-9]{1,8}$/.test(bare) ? bare : bare + '.zip';
        const isImg = /\.(png|jpe?g|gif|webp|bmp)$/i.test(fname);
        // 真服务不把中文直接写进 header（非法字符）：
        // ASCII 兜底 + filename*=UTF-8''percent（见 docs/download-contract.md）。
        const asciiFallback = fname.replace(/[^\x20-\x7e]/g, '_');
        const disp = 'attachment; filename="' + asciiFallback +
          "\"; filename*=UTF-8''" + encodeURIComponent(fname);
        const headers = {
          'Content-Type': isImg ? 'image/png' : 'application/octet-stream',
          'Content-Disposition': disp,
        };
        if (req.method === 'HEAD') { res.writeHead(200, headers); return res.end(); }
        res.writeHead(200, headers);
        return res.end(isImg ? PNG_1PX : 'DOWNLOAD');
      }
      if (url.pathname === '/m/action') {
        let body = '';
        req.on('data', (c) => (body += c));
        req.on('end', () => {
          console.log('[action]', body);
          let action = {};
          try { action = JSON.parse(body || '{}'); } catch { /* 页面断言会报坏请求 */ }
          if (action.cmd === 'ack' && action.id) ACK.add(action.id);
          if (action.cmd === 'setScheme' && (action.scheme === 'light' || action.scheme === 'dark')) {
            CURRENT_THEME = action.scheme;  // /m/state 的 theme 随它变（与真 native 同构）
          }
          if (action.cmd === 'hostTask') {
            HOST_TASKS.push(action);
            const okJson = (extra) => {
              res.writeHead(200, { 'Content-Type': 'application/json' });
              res.end(JSON.stringify({ ok: true, code: 200, ...extra }));
            };
            if (action.kind === 'mcp') {
              if (action.action === 'probe') {
                return okJson({ task_id: 't', probe: { ok: true, durationMs: 42,
                  toolNames: ['search', 'issue'], message: '' } });
              }
              return okJson({ task_id: 't', name: action.name,
                enabled: action.action === 'enable' });
            }
            if (action.kind === 'commands') {
              return okJson({ task_id: 't', commands: [
                { name: 'compact', description: '压缩这条会话的上下文', hint: '可选说明', attachments: false },
                { name: 'init', description: '创建或更新工作区 AGENTS.md', hint: '', attachments: false },
                { name: 'plan', description: '进入计划模式', hint: '', attachments: false },
                { name: 'goal', description: 'Show or set the current session goal.', hint: '', attachments: false },
              ] });
            }
            if (action.kind === 'command') {
              return okJson({ task_id: 't', executed: true, resultKind: 'success',
                text: '已压缩上下文', command_id: 'cmd-1' });
            }
            if (action.kind === 'permission') {
              const opts = [
                { value: 'standard', name: '标准', description: '按项目沙箱规则来' },
                { value: 'full', name: '完全访问', description: '不限制文件和命令' },
              ];
              if (action.action === 'set') {
                return okJson({ task_id: 't', options: opts, current: action.preset });
              }
              return okJson({ task_id: 't', options: opts, current: 'standard', default_preset: 'standard' });
            }
            if (action.kind === 'mentions') {
              const q = String(action.query || '').toLowerCase();
              const files = [
                { path: 'src/app.ts', kind: 'file' },
                { path: 'docs/指南 文档.md', kind: 'file' },
                { path: 'src', kind: 'directory' },
              ].filter((f) => !q || f.path.toLowerCase().includes(q));
              const sessions = q ? [] : [{
                sessionId: 'session-other-1', label: '另一条', title: '另一条会话',
                cwd: 'D:/work', sameWorkspace: true,
                mention: '@[另一条会话](dsh-session:c2Vzc2lvbi1vdGhlci0x)',
              }];
              return okJson({ task_id: 't', files, sessions });
            }
            if (action.kind === 'browse') {
              if (action.action === 'mkdir') {
                return okJson({ task_id: 't', path: action.parent + '/' + action.name });
              }
              if (!action.path) {
                return okJson({ task_id: 't', listing: { path: 'C:/Users/PC',
                  home: 'C:/Users/PC',
                  crumbs: [{ name: 'C:', path: 'C:/' }, { name: 'Users', path: 'C:/Users' },
                    { name: 'PC', path: 'C:/Users/PC' }],
                  entries: [{ name: 'work', path: 'C:/Users/PC/work', hidden: false },
                    { name: '.git', path: 'C:/Users/PC/.git', hidden: true }],
                  truncated: false, drives: ['C:\\', 'D:\\'] } });
              }
              const drivePaths = typeof action.path === 'string' && /^[A-Za-z]:[\\/]?$/.test(action.path);
              const normP = String(action.path).replace(/\\/g, '/');
              const parts = normP.split('/').filter(Boolean);
              let acc = parts[0] || '';
              const crumbs = [{ name: acc, path: acc + '/' }];
              for (let i = 1; i < parts.length; i++) {
                acc += '/' + parts[i];
                crumbs.push({ name: parts[i], path: acc });
              }
              return okJson({ task_id: 't', listing: { path: action.path,
                home: 'C:/Users/PC',
                crumbs,
                entries: drivePaths
                  ? [{ name: 'githubrepos', path: 'D:/githubrepos', hidden: false }]
                  : [{ name: 'demo', path: action.path + '/demo', hidden: false }],
                truncated: false, drives: ['C:\\', 'D:\\'] } });
            }
            if (action.kind === 'skills') {
              return okJson({ task_id: 't', skills: [
                { name: 'agentrmc-pet', description: '桌宠汇报：' + '这是一段很长的技能描述'.repeat(30), whenToUse: '',
                  modelInvocable: true, userInvocable: true, source: 'runtime' },
                { name: 'manual-only', description: '只能手动', whenToUse: '',
                  modelInvocable: false, userInvocable: true, source: 'project-dsh' },
              ] });
            }
            if (action.kind === 'create') {
              return okJson({ task_id: 't', session_id: 'session-new-1',
                agent_preset: action.agentPreset || 'standard', cwd: action.cwd });
            }
            return okJson({ task_id: 't' });
          }
          if (action.cmd === 'dispatchSession' && String(action.text || '').includes('拒绝')) {
            res.writeHead(409, { 'Content-Type': 'application/json' });
            return res.end(JSON.stringify({ ok: false, code: 409, error: '该会话已有派发在途，等回执后再派' }));
          }
          if (action.cmd === 'agentHide' && action.exe) {
            if (!HIDDEN_AG.includes(action.exe)) HIDDEN_AG.push(action.exe);
            res.writeHead(200, { 'Content-Type': 'application/json' });
            return res.end(JSON.stringify({ ok: true }));
          }
          if (action.cmd === 'agentRestore') {
            if (action.exe) {
              const i = HIDDEN_AG.indexOf(action.exe);
              if (i >= 0) HIDDEN_AG.splice(i, 1);
            } else HIDDEN_AG.length = 0;
            res.writeHead(200, { 'Content-Type': 'application/json' });
            return res.end(JSON.stringify({ ok: true }));
          }
          res.writeHead(200, { 'Content-Type': 'application/json' });
          res.end('{"ok":true}');
        });
        return;
      }
      if (url.pathname === '/m/' || url.pathname === '/m' || url.pathname === '/') {
        ACK.clear(); HIDDEN_AG.length = 0;  // 每个截图/测试场景都从同一份假数据开始
        HOST_TASKS.length = 0;
        // 没有 ?theme= 的重新打开保留当前主题（真机由 native 的 color_scheme 决定）。
        const th = url.searchParams.get('theme');
        if (th) CURRENT_THEME = th;
        res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8', 'Cache-Control': 'no-store' });
        return res.end(mobileHtml());
      }
      res.writeHead(404).end('no');
    });
    server.listen(4600, '127.0.0.1', () => {
      console.log('mock on http://127.0.0.1:4600/m/');
      resolve(server);
    });
  });
}

// 页面里只监听 touch 事件，鼠标点不动，所以手势用合成 TouchEvent 发。
const TOUCH = `
window.__touch=function(el,type,x,y){const mk=()=>new Touch({identifier:1,target:el,clientX:x,clientY:y});
 const done=type==='touchend'||type==='touchcancel';
 el.dispatchEvent(new TouchEvent(type,{bubbles:true,cancelable:true,
  touches:done?[]:[mk()],targetTouches:done?[]:[mk()],changedTouches:[mk()]}));};
window.__swipe=function(el,dx,dy,hold){const r=el.getBoundingClientRect();
 const x0=r.left+r.width*0.5,y0=r.top+r.height*0.5;
 window.__touch(el,'touchstart',x0,y0);
 for(let i=1;i<=6;i++)window.__touch(el,'touchmove',x0+dx*i/6,y0+dy*i/6);
 if(!hold)window.__touch(el,'touchend',x0+dx,y0+dy);};
window.__press=function(el,ms){const r=el.getBoundingClientRect();
 window.__touch(el,'touchstart',r.left+20,r.top+r.height/2);
 return new Promise(res=>setTimeout(()=>{
  window.__touch(el,'touchend',r.left+20,r.top+r.height/2);res(true);},ms));};`;

async function openPage(browser, theme) {
  const ctx = await browser.newContext({
    viewport: { width: 390, height: 844 }, deviceScaleFactor: 2, isMobile: true, hasTouch: true,
    userAgent: 'Mozilla/5.0 (iPhone; CPU iPhone OS 17_0 like Mac OS X) AppleWebKit/605.1.15 Mobile/15E148'
  });
  const page = await ctx.newPage();
  await page.goto(`http://127.0.0.1:4600/m/?theme=${theme}`, { waitUntil: 'networkidle' });
  await page.waitForSelector('#list .card');
  await page.addScriptTag({ content: TOUCH });
  await page.waitForTimeout(120);
  return { ctx, page };
}

const SCENES = {
  list: async () => {},
  multi: async (page) => {
    await page.click('#multiSw');
    await page.waitForTimeout(120);
    await page.locator('#list .card').nth(0).click();
    await page.locator('#list .card').nth(2).click();
    await page.waitForTimeout(260);
  },
  swipeR: async (page) => {
    await page.evaluate(() => window.__swipe(document.querySelectorAll('#list .card')[1], 78, 4, true));
    await page.waitForTimeout(80);
  },
  swipeL: async (page) => {
    await page.evaluate(() => window.__swipe(document.querySelectorAll('#list .card')[0], -78, 4, true));
    await page.waitForTimeout(80);
  },
  batch: async (page) => {
    await page.click('#multiSw');
    await page.locator('#list .card').nth(0).click();
    await page.locator('#list .card').nth(1).click();
    await page.click('#batchAck');
    await page.waitForTimeout(110);
  },
  dispatch: async (page) => {
    await page.click('#tabbar .tab[data-tab="1"]');
    await page.waitForSelector('#sessList .sescard');
    await page.waitForTimeout(160);
  },
  dispatchCollapsed: async (page) => {
    await page.click('#tabbar .tab[data-tab="1"]');
    await page.waitForSelector('#sessList .sescard');
    await page.locator('#sessList .projhead').first().click();
    await page.waitForTimeout(200);
  },
  dispatchEdit: async (page) => {
    await page.click('#tabbar .tab[data-tab="1"]');
    await page.waitForSelector('#agentChips .ag-item');
    await page.click('#agentEditBtn');
    await page.waitForTimeout(200);
  },
  dispatchUndo: async (page) => {
    await page.click('#tabbar .tab[data-tab="1"]');
    await page.waitForSelector('#agentChips .ag-item');
    await page.click('#agentEditBtn');
    await page.locator('#agentChips .ag-item[data-kind="active"]').nth(0).click();
    await page.waitForSelector('#agUndoBar:not([hidden])');
    await page.waitForTimeout(320);
  },
  // 应用页：四列网格，图标直接落在页面底上（常态 / 编辑态）。
  apps: async (page) => {
    await page.click('#tabbar .tab[data-tab="2"]');
    await page.waitForSelector('#papps:not([hidden]) .appcard');
    await page.waitForTimeout(160);
  },
  appsEdit: async (page) => {
    await page.click('#tabbar .tab[data-tab="2"]');
    await page.waitForSelector('#papps:not([hidden]) .appcard');
    await page.click('#appsEdit');
    await page.waitForTimeout(160);
  },
  // 新建任务 → 选择目录（工作区终选态：只有当前目录高亮，浏览入口收轻）。
  ntDir: async (page) => {
    await page.evaluate(() => {
      ntCwd = 'D:/work/demo';
      ntOpenSheet();
      ntView = 'browse'; ntBrowseStack = []; ntBrowseData = null;
      ntBrowsePath = ntCwd; ntBrowseLoading = false; ntRender();
    });
    await page.waitForTimeout(150);
  },
  // 新建任务 → 目录列表（面包屑 + 上一级 + 子目录 + 底部选择确认）。
  ntDirList: async (page) => {
    await page.evaluate(() => {
      ntCwd = 'D:/work/demo';
      ntOpenSheet();
      ntView = 'browse'; ntBrowseStack = []; ntBrowseData = null;
      ntBrowsePath = ntCwd; ntBrowseLoading = false; ntRender();
      ntBrowseTo('D:/work/other');
    });
    await page.waitForTimeout(400);
  },
  // 图片查看器：点对话里的图弹全屏查看（本版亮点）。
  imageView: async (page) => {
    await page.click('#tabbar .tab[data-tab="1"]');
    await page.waitForSelector('#sessList .sescard');
    await page.locator('#sessList .sescard').nth(0).click();
    await page.waitForSelector('#pchat:not([hidden]) .chatlist .bub');
    const img = page.locator('.bubatt.img').first();
    await img.waitFor({ timeout: 8000 });
    await img.click();
    await page.waitForSelector('#imgView:not([hidden])');
    await page.waitForTimeout(220);
  },
  sessionChat: async (page) => {
    await page.click('#tabbar .tab[data-tab="1"]');
    await page.waitForSelector('#sessList .sescard');
    await page.locator('#sessList .sescard').nth(0).click();
    await page.waitForSelector('#pchat:not([hidden]) .chatlist .bub');
    await page.waitForTimeout(160);
  },
  // 附件态：会话聊天页挂两个附件（图片带缩略图、文档走图标）。
  chatAtt: async (page) => {
    await page.click('#tabbar .tab[data-tab="1"]');
    await page.waitForSelector('#sessList .sescard');
    await page.locator('#sessList .sescard').nth(0).click();
    await page.waitForSelector('#pchat:not([hidden]) .chatlist .bub');
    await page.waitForFunction(() => chatMeta && chatMeta.sessionTitle);
    await page.setInputFiles('#chatFile', [
      { name: '截图一.png', mimeType: 'image/png', buffer: Buffer.from('PNG') },
      { name: '会议纪要.md', mimeType: 'text/markdown', buffer: Buffer.from('# 纪要') },
    ]);
    await page.waitForFunction(() => ATTS[''] && ATTS[''].length === 2);
    await page.waitForTimeout(200);
  },
  // 电脑文件面板：列会话 inbox。
  chatFiles: async (page) => {
    await page.click('#tabbar .tab[data-tab="1"]');
    await page.waitForSelector('#sessList .sescard');
    await page.locator('#sessList .sescard').nth(0).click();
    await page.waitForSelector('#pchat:not([hidden]) .chatlist .bub');
    await page.click('#chatFiles');
    await page.waitForSelector('#chatFilePanel:not([hidden]) .frow');
    await page.waitForTimeout(200);
  },
  // 下载进度浮层：停在下到一半，后面再排一个——一行里东西最多的样子。
  dlProgress: async (page) => {
    dlFixReset({ size: 40 * 1024 * 1024, chunk: 512 * 1024, every: 150 });   // 每段 20 片 ≈ 3s
    await page.click('#tabbar .tab[data-tab="1"]');
    await page.waitForSelector('#sessList .sescard');
    await page.locator('#sessList .sescard').nth(0).click();
    await page.waitForSelector('#pchat:not([hidden]) .chatlist .bub');
    await page.evaluate(() => {
      const a = document.querySelector('.bubfile');
      saveFile('/m/file?name=slow.bin', a);
      saveFile('/m/file?name=slow.bin&n=2');
    });
    await page.waitForFunction(
      () => DL.cur && DL.cur.phase === 'get' && DL.cur.got > 11 * 1024 * 1024, null,
      { timeout: 10000 });
  },
  // 探活慢：停在「正在连接电脑…」的不定长态。
  dlConnecting: async (page) => {
    dlFixReset({ size: 300 * 1024, headMs: 8000 });
    await page.click('#tabbar .tab[data-tab="1"]');
    await page.waitForSelector('#sessList .sescard');
    await page.locator('#sessList .sescard').nth(0).click();
    await page.waitForSelector('#pchat:not([hidden]) .chatlist .bub');
    await page.evaluate(() => saveFile('/m/file?name=slow.bin'));
    await page.waitForFunction(
      () => document.getElementById('dlHud').classList.contains('on'), null, { timeout: 5000 });
    await page.waitForTimeout(350);
  }
};

async function runShots(names) {
  const { chromium } = loadPlaywright();
  fs.mkdirSync(SHOTS, { recursive: true });
  const browser = await chromium.launch({ executablePath: CHROME });
  for (const theme of (process.env.MOBILE_SHOT_THEMES||'light,dark').split(',')) {
    for (const name of names) {
      if (!SCENES[name]) { console.log('skip', name); continue; }
      const { ctx, page } = await openPage(browser, theme);
      await SCENES[name](page);
      const file = path.join(SHOTS, `${name}-${theme}.png`);
      await page.screenshot({ path: file });
      console.log('shot', path.basename(file));
      await ctx.close();
    }
  }
  await browser.close();
}

async function runSelectShots() {
  const { chromium } = loadPlaywright();
  const dir = path.join(HERE, 'select_shots');
  fs.mkdirSync(dir, { recursive: true });
  const browser = await chromium.launch({ executablePath: CHROME });
  let fails = 0;
  for (const themeName of ['light', 'dark', 'artDark', 'artLight']) {
    const ctx = await browser.newContext({
      viewport: { width: 390, height: 844 }, deviceScaleFactor: 2,
      isMobile: true, hasTouch: true,
      userAgent: 'Mozilla/5.0 (Linux; Android 14; Pixel 8) AppleWebKit/537.36 Mobile Safari/537.36'
    });
    const page = await ctx.newPage();
    await page.goto(`http://127.0.0.1:4600/m/?theme=${themeName}`, { waitUntil: 'networkidle' });
    await page.waitForSelector('#list .card');
    await page.click('#workSortBtn');
    await page.waitForSelector('#workSortMenu:not([hidden])');
    await page.waitForTimeout(220);
    const file = path.join(dir, `mobile_work_sort_${themeName}.png`);
    await page.screenshot({ path: file });
    const st = await page.evaluate(() => {
      const pc = (s) => { const m = /rgba?\(([^)]+)\)/.exec(String(s || '')); if (!m) return null;
        const p = m[1].split(',').map(Number); return { r: p[0], g: p[1], b: p[2], a: p.length > 3 ? p[3] : 1 }; };
      const lum = (c) => { const f = (v) => { v /= 255; return v <= 0.03928 ? v / 12.92 : Math.pow((v + 0.055) / 1.055, 2.4); };
        return 0.2126 * f(c.r) + 0.7152 * f(c.g) + 0.0722 * f(c.b); };
      const menu = document.getElementById('workSortMenu');
      const bg = pc(getComputedStyle(menu).backgroundColor);
      const items = [...menu.querySelectorAll('.msel-item')];
      const rs = items.map((b) => {
        let ib = pc(getComputedStyle(b).backgroundColor);
        if (!ib || ib.a === 0) ib = bg;
        const fg = pc(getComputedStyle(b.querySelector('.itxt')).color);
        return ib && fg ? (Math.max(lum(ib), lum(fg)) + 0.05) / (Math.min(lum(ib), lum(fg)) + 0.05) : 0;
      });
      return { bg: bg && `${bg.r},${bg.g},${bg.b},a=${bg.a}`, minRatio: Math.min(...rs), alpha: bg ? bg.a : 0 };
    });
    const pass = st.alpha === 1 && st.minRatio >= 4.5;
    if (!pass) fails++;
    console.log((pass ? 'PASS ' : 'FAIL ') + `手机排序下拉 ${themeName} 实色底+对比度 | bg=${st.bg} minRatio=${st.minRatio.toFixed(2)} shot=${path.basename(file)}`);
    await ctx.close();
  }
  await browser.close();
  return fails;
}
async function runFlow() {
  const { chromium } = loadPlaywright();
  let fails = 0;
  const ok = (cond, what, extra = '') => {
    console.log((cond ? 'PASS ' : 'FAIL ') + what + (extra ? ' | ' + extra : ''));
    if (!cond) fails++;
  };
  const browser = await chromium.launch({ executablePath: CHROME });
  const { ctx, page } = await openPage(browser, 'light');
  const posts = [];
  page.on('request', (r) => { if (r.url().endsWith('/m/action')) posts.push(JSON.parse(r.postData() || '{}')); });
  page.on('pageerror', (e) => console.log('[pageerror]', e.message));
  const cards = () => page.locator('#list .card').count();
  const cardIds = () => page.locator('#list .card').evaluateAll((els) => els.map((e) => e.dataset.id));

  // —— 底部按钮化 + 阶段筛选/排序 + 多选只作用当前筛选（在销账用例前跑，保持 ACK 干净） ——
  const tabbarGeo = await page.evaluate(() => {
    const btns = [...document.querySelectorAll('#tabbar .tab')];
    return btns.map((b) => {
      const r = b.getBoundingClientRect(), cs = getComputedStyle(b);
      return { h: r.height, radius: parseFloat(cs.borderTopLeftRadius), bg: cs.backgroundColor,
        color: cs.color, hasIcon: !!b.querySelector('svg'), label: b.querySelector('.tlab')?.textContent || '',
        current: b.getAttribute('aria-current'), active: b.classList.contains('active') };
    });
  });
  ok(tabbarGeo.length === 3 && tabbarGeo.every((t) => t.h >= 48 && t.radius >= 8 && t.hasIcon && t.label)
     && tabbarGeo[0].active && tabbarGeo[0].color === 'rgb(79, 140, 255)'
     && tabbarGeo[0].current === 'page' && tabbarGeo[1].current === null
     && tabbarGeo[1].color !== tabbarGeo[0].color
     && (tabbarGeo[1].bg === 'rgba(0, 0, 0, 0)' || tabbarGeo[1].bg === 'transparent'),
    '底部为 QQ 式纯图标文字栏：选中项强调色、无底框胶囊，带 aria-current', JSON.stringify(tabbarGeo));

  const previewClean = await page.evaluate(() => ({
    md: plainPreview('## 这次修复的内容\n- **原因**：在局域网第三台机器上\n- 改动：`builder/core/video.cpp` 与 [文档](https://example.com)'),
    where: document.querySelector('#list .card .where')?.textContent || '',
    msgText: document.querySelector('#list .card .msg')?.textContent || '',
    subH: document.querySelector('#list .card .sub')?.getBoundingClientRect().height || 0,
    hasAva: !!document.querySelector('#list .card .ava'),
    msgWidth: (() => { const m = document.querySelector('#list .card .msg'); return m ? m.getBoundingClientRect().width : 0; })(),
    subWidth: (() => { const s = document.querySelector('#list .card .sub'); return s ? s.getBoundingClientRect().width : 0; })(),
  }));
  ok(previewClean.md === '这次修复的内容： 原因：在局域网第三台机器上 改动：builder/core/video.cpp 与 文档'
     && !/\*\*|##|`/.test(previewClean.msgText) && previewClean.subH <= 24
     && previewClean.hasAva && previewClean.msgWidth <= previewClean.subWidth + 1,
    '列表为 QQ 式头像+两行布局，正文摘要剥掉 Markdown 符号且单行收起', JSON.stringify(previewClean));

  // —— 待办头像：程序真实图标圆形裁剪，字母兜底与 404 自移除 ——
  await page.waitForFunction(() => {
    const imgs = [...document.querySelectorAll('#list .card .ava .ava-ic')];
    return imgs.length > 0 && imgs.every((im) => im.complete && im.naturalWidth > 0);
  }, { timeout: 3000 }).catch(() => {});
  const avaState = await page.evaluate(() => {
    const cards = [...document.querySelectorAll('#list .card')];
    const info = cards.map((c) => {
      const id = c.dataset.id;
      const ava = c.querySelector('.ava');
      const r = ava.getBoundingClientRect();
      const brCss = getComputedStyle(ava).borderTopLeftRadius;
      const br = brCss.trim().endsWith('%') ? (parseFloat(brCss) / 100) * r.width : parseFloat(brCss);
      const img = ava.querySelector('img.ava-ic');
      const noDot = !ava.querySelector('.bar');
      const ics = getComputedStyle(img || ava);
      const imgR = img ? img.getBoundingClientRect() : { width: 0 };
      return {
        id, round: Math.abs(br - r.width / 2) < 0.6 && r.width === r.height,
        hasImg: !!img,
        imgOk: img ? (img.complete && img.naturalWidth > 0) : false,
        imgCircle: img ? Math.abs((ics.borderTopLeftRadius.trim().endsWith('%')
          ? parseFloat(ics.borderTopLeftRadius) / 100 * imgR.width
          : parseFloat(ics.borderTopLeftRadius)) - imgR.width / 2) < 0.6 : true,
        imgCover: img ? ics.objectFit === 'cover' : true,
        noDot,
        letter: (ava.childNodes[0] && ava.childNodes[0].nodeType === 3) ? ava.childNodes[0].textContent.trim() : '',
      };
    });
    const byId = Object.fromEntries(info.map((x) => [x.id, x]));
    const realLoaded = info.filter((x) => x.hasImg && x.imgOk);
    const noIconCard = card({ id: 'probe_no_icon', title: 'Qoder', stage: 'review' });
    const noIconHasImg = !!noIconCard.querySelector('.ava-ic');
    return {
      total: info.length, allRound: info.every((x) => x.round),
      loadedCount: realLoaded.length, expectLoaded: cards.length - 1,
      allLoadedRoundCover: realLoaded.every((x) => x.imgCircle && x.imgCover),
      allNoDot: info.every((x) => x.noDot),
      a7Fallback: byId.a7 && !byId.a7.hasImg && byId.a7.letter.length > 0 && byId.a7.round,
      noIconFallback: !noIconHasImg && !!noIconCard.querySelector('.ava').textContent.trim(),
      info,
    };
  });
  ok(avaState.total >= 6 && avaState.allRound && avaState.loadedCount === avaState.expectLoaded
    && avaState.allLoadedRoundCover && avaState.allNoDot
    && avaState.a7Fallback && avaState.noIconFallback,
    '待办头像是圆形真实图标（border-radius 圆、cover、图标已解码）且无右下角圆点，404/无图标回退字母',
    JSON.stringify({ total: avaState.total, loaded: avaState.loadedCount, allRound: avaState.allRound, allNoDot: avaState.allNoDot, a7Fallback: avaState.a7Fallback }));

  // —— 底部「待我处理」红点只算 needs-me（3），不含待验收(2)和进行中(2)，0 时隐藏 ——
  const badgeInit = await page.evaluate(() => {
    const b = document.getElementById('tabCount');
    return { hidden: b.hidden, text: b.textContent,
      allCount: document.querySelector('#stageRow .wstage[data-stage="all"] .wn').textContent };
  });
  ok(!badgeInit.hidden && badgeInit.text === '3' && badgeInit.allCount === '7',
    '待我处理红点只显示待处理数量（3），不是全部待办(7)或待处理+待验收(5)', JSON.stringify(badgeInit));
  const badgeZero = await page.evaluate(() => {
    const old = STATE.work.attention_count;
    STATE.work.attention_count = 0; render();
    const h = document.getElementById('tabCount').hidden;
    STATE.work.attention_count = old; render();
    return h;
  });
  ok(badgeZero, '待处理为 0 时底部红点隐藏');
  ok(await page.evaluate(() => !document.getElementById('listenPill') &&
     !document.getElementById('top') && !/AgentRMC/.test(document.body.innerText)),
    '手机页去掉 AgentRMC 品牌顶栏（也去掉监听胶囊）');

  ok(await cards() === 7, '初始 7 条待办（夹具 ITEMS 全量）', String(await cards()));
  const prioOrder = await cardIds();
  ok(JSON.stringify(prioOrder) === JSON.stringify(['a1', 'a2', 'a5', 'a3', 'a6', 'a4', 'a7']),
    '默认优先级排序：待处理→待验收→进行中，同档等得越久越靠前', JSON.stringify(prioOrder));
  await page.click('.wstage[data-stage="review"]');
  await page.waitForTimeout(80);
  ok(JSON.stringify(await cardIds()) === JSON.stringify(['a3', 'a6']), '点「待验收」只显示待验收卡片', JSON.stringify(await cardIds()));
  ok(JSON.stringify(await page.locator('#stageRow .wn').allTextContents()) === JSON.stringify(['7', '3', '2', '2']),
    '筛选后各阶段数量不互吞', JSON.stringify(await page.locator('#stageRow .wn').allTextContents()));
  const stageFit = await page.evaluate(() => {
    const row = document.getElementById('stageRow'), rr = row.getBoundingClientRect();
    const sort = document.getElementById('workSortBtn'), sr = sort.getBoundingClientRect();
    return { noHScroll: row.scrollWidth <= row.clientWidth + 1,
      allInRow: [...row.children].every((b) => { const r = b.getBoundingClientRect(); return r.left >= rr.left - 1 && r.right <= rr.right + 1 && r.height >= 30 && r.height <= 40; }),
      rowH: +rr.height.toFixed(1), sortH: +sr.height.toFixed(1),
      sameRow: Math.abs((rr.top + rr.bottom) / 2 - (sr.top + sr.bottom) / 2) <= 4,
      compact: rr.height <= 46 && sr.height >= 36 && sr.height <= 44 };
  });
  ok(stageFit.noHScroll && stageFit.allInRow && stageFit.sameRow && stageFit.compact,
    '阶段分段与排序紧凑单行（触控热区靠伪元素保持 ≥44px）', JSON.stringify(stageFit));
  // —— 现代排序下拉：展开态样式/勾选/实色/对比度/触控尺寸 ——
  await page.click('#workSortBtn');
  await page.waitForSelector('#workSortMenu:not([hidden])');
  await page.waitForTimeout(200);
  const menuMeta = await page.evaluate(() => {
    const pc = (s) => { const m = /rgba?\(([^)]+)\)/.exec(String(s || '')); if (!m) return null;
      const p = m[1].split(',').map(Number); return { r: p[0], g: p[1], b: p[2], a: p.length > 3 ? p[3] : 1 }; };
    const lum = (c) => { const f = (v) => { v /= 255; return v <= 0.03928 ? v / 12.92 : Math.pow((v + 0.055) / 1.055, 2.4); };
      return 0.2126 * f(c.r) + 0.7152 * f(c.g) + 0.0722 * f(c.b); };
    const ratio = (a, b) => { const x = lum(a), y = lum(b); return (Math.max(x, y) + 0.05) / (Math.min(x, y) + 0.05); };
    const menu = document.getElementById('workSortMenu');
    const mr = menu.getBoundingClientRect();
    const mbg = pc(getComputedStyle(menu).backgroundColor);
    const items = [...menu.querySelectorAll('.msel-item')];
    const sel = items.find((b) => b.getAttribute('aria-selected') === 'true');
    const ratios = items.map((b) => {
      let bg = pc(getComputedStyle(b).backgroundColor);
      if (!bg || bg.a === 0) bg = mbg;
      const fg = pc(getComputedStyle(b.querySelector('.itxt')).color);
      return bg && fg ? ratio(bg, fg) : 0;
    });
    return {
      expanded: document.getElementById('workSortBtn').getAttribute('aria-expanded'),
      label: document.querySelector('#workSortBtn .msel-txt').textContent,
      count: items.length, selValue: sel ? sel.dataset.value : '',
      checkOpacity: sel ? getComputedStyle(sel.querySelector('.ick')).opacity : '0',
      chevTransform: getComputedStyle(document.querySelector('#workSortBtn .msel-chev')).transform,
      menuAlpha: mbg ? mbg.a : 0, minRatio: Math.min(...ratios),
      minItemH: Math.min(...items.map((b) => b.getBoundingClientRect().height)),
      inViewport: mr.left >= 0 && mr.right <= innerWidth && mr.top >= 0 && mr.bottom <= innerHeight,
      menuLeft: +mr.left.toFixed(1), menuRight: +mr.right.toFixed(1),
    };
  });
  ok(menuMeta.expanded === 'true' && menuMeta.label === '优先级' && menuMeta.count === 3
    && menuMeta.selValue === 'priority' && menuMeta.checkOpacity === '1'
    && menuMeta.chevTransform !== 'none' && menuMeta.menuAlpha === 1 && menuMeta.minRatio >= 4.5
    && menuMeta.minItemH >= 44 && menuMeta.inViewport,
  '现代排序下拉展开：勾选态/箭头旋转/实色底/对比度≥4.5/触控≥44px/不出屏', JSON.stringify(menuMeta));
  await page.click('#workSortMenu .msel-item[data-value="updated"]');
  await page.waitForTimeout(120);
  ok(JSON.stringify(await cardIds()) === JSON.stringify(['a6', 'a3']), '待验收按「最近活跃」排序', JSON.stringify(await cardIds()));
  const afterMenuPick = await page.evaluate(() => ({
    hidden: document.getElementById('workSortMenu').hidden,
    expanded: document.getElementById('workSortBtn').getAttribute('aria-expanded'),
    label: document.querySelector('#workSortBtn .msel-txt').textContent,
    value: document.getElementById('workSort').value,
    histState: history.state && history.state.v,
  }));
  ok(afterMenuPick.hidden && afterMenuPick.expanded === 'false' && afterMenuPick.label === '最近活跃'
    && afterMenuPick.value === 'updated' && afterMenuPick.histState !== 'msel-menu',
  '菜单选中后收起、按钮文案同步、历史栈无残留 msel-menu', JSON.stringify(afterMenuPick));
  // 手机侧滑/返回键收起：只关菜单不退页面，回到 list 状态。
  await page.click('#workSortBtn');
  await page.waitForSelector('#workSortMenu:not([hidden])');
  await page.goBack();
  await page.waitForTimeout(120);
  const afterBack = await page.evaluate(() => ({
    hidden: document.getElementById('workSortMenu').hidden,
    url: location.pathname, histState: history.state && history.state.v,
    workVisible: !document.getElementById('pwork').hidden,
  }));
  ok(afterBack.hidden && afterBack.url.includes('/m/') && afterBack.histState === 'list' && afterBack.workVisible,
    '侧滑返回只收起排序菜单、留在待办页', JSON.stringify(afterBack));
  // 再打开点回「优先级」。
  await page.click('#workSortBtn');
  await page.waitForSelector('#workSortMenu:not([hidden])');
  await page.click('#workSortMenu .msel-item[data-value="priority"]');
  await page.waitForTimeout(120);
  ok(await page.evaluate(() => document.getElementById('workSort').value === 'priority'
    && document.querySelector('#workSortBtn .msel-txt').textContent === '优先级'
    && document.getElementById('workSortMenu').hidden),
  '再点菜单切回「优先级」并收起');
  // 多选只全选当前筛选：待验收 2 条，不能把隐藏的待处理/进行中勾进来。
  await page.click('#multiSw');
  await page.click('#batchAll');
  await page.waitForTimeout(60);
  const scopedSel = await page.evaluate(() => [...MULTI.sel].sort());
  ok(JSON.stringify(scopedSel) === JSON.stringify(['a3', 'a6']), '多选「全选」只作用当前筛选（待验收 2 条）', JSON.stringify(scopedSel));
  await page.click('#batchCancel');
  await page.click('.wstage[data-stage="all"]');
  await page.waitForTimeout(60);

  await page.evaluate(() => { window.__stableCard = document.querySelector('#list .card'); });
  const multiHeight = await page.locator('#multiSw').evaluate((el) => el.getBoundingClientRect().height);
  ok(multiHeight >= 44, '多选按钮触控高度 ≥44px', String(multiHeight));

  await page.click('#multiSw');
  await page.waitForTimeout(150);
  ok(await page.isVisible('#batchBar'), '多选条出现');
  ok(await page.locator('#list .card.multi').count() === 7, '所有卡片进入多选态');
  ok(await page.evaluate(() => window.__stableCard === document.querySelector('#list .card')), '进入多选不重建卡片');
  ok(await page.locator('#multiSw').evaluate((el) => el.closest('#workHint') !== null), '多选入口在提示行而非顶栏');
  await page.locator('#list .card').nth(0).click();
  await page.waitForTimeout(120);
  ok((await page.textContent('#batchCount')).includes('1'), '点一条后计数=1', await page.textContent('#batchCount'));
  ok(await page.locator('#list .card.sel').count() === 1, '选中态只有一张');
  ok(await page.evaluate(() => window.__stableCard === document.querySelector('#list .card')), '勾选不重建卡片');
  ok(await page.locator('#list .card').nth(0).getAttribute('aria-checked') === 'true', '选中态同步 aria-checked');
  await page.waitForTimeout(2700);
  ok(await page.evaluate(() => window.__stableCard === document.querySelector('#list .card')), '相同轮询数据不重排列表');
  await page.click('#batchAll');
  await page.waitForTimeout(120);
  ok((await page.textContent('#batchCount')).includes('7'), '全选后计数=7', await page.textContent('#batchCount'));
  ok((await page.textContent('#batchAll')).includes('全不选'), '全选后按钮变「全不选」');
  await page.click('#batchCancel');
  await page.waitForTimeout(150);
  ok(!(await page.isVisible('#batchBar')), '取消后多选条收起');
  ok(await page.locator('#list .card.multi').count() === 0, '取消后卡片退出多选态');

  await page.evaluate(() => window.__press(document.querySelectorAll('#list .card')[1], 560));
  await page.waitForTimeout(200);
  ok(await page.isVisible('#batchBar'), '长按 560ms 进多选');
  ok(await page.locator('#list .card.sel').count() === 1, '长按那条被勾上');
  ok(!(await page.isVisible('#pchat')), '长按不误进聊天页');
  await page.click('#multiSw');
  await page.waitForTimeout(150);

  posts.length = 0;
  await page.evaluate(() => window.__swipe(document.querySelectorAll('#list .card')[0], -120, 6, false));
  await page.waitForTimeout(150);
  ok(await page.locator('#list .card.gone').count() >= 1 || await cards() === 6, '左滑后卡片开始收走');
  await page.waitForTimeout(700);
  ok(await cards() === 6, '左滑后列表少一条', String(await cards()));
  ok(posts.some((p) => p.cmd === 'ack'), '发出 ack 请求', JSON.stringify(posts));
  ok(await page.isVisible('#toast'), '销账后弹出提示');
  ok((await page.textContent('#toast')).includes('已标记'), '提示文案是「已标记」', await page.textContent('#toast'));

  posts.length = 0;
  await page.evaluate(() => window.__swipe(document.querySelectorAll('#list .card')[0], 110, 6, false));
  await page.waitForTimeout(400);
  ok(posts.some((p) => p.cmd === 'open'), '右滑发出 open 请求', JSON.stringify(posts));
  ok((await page.textContent('#toast')).includes('正在打开'), '右滑提示「正在打开」', await page.textContent('#toast'));
  ok(await cards() === 6, '右滑不删卡片', String(await cards()));
  ok(!(await page.isVisible('#pchat')), '右滑不附带误进聊天页');

  posts.length = 0;
  await page.evaluate(() => window.__swipe(document.querySelectorAll('#list .card')[0], -40, 4, false));
  await page.waitForTimeout(300);
  ok(posts.length === 0, '40px 小滑动不触发动作', JSON.stringify(posts));
  ok(await page.locator('#list .card').nth(0).evaluate((el) => Math.abs(new DOMMatrixReadOnly(getComputedStyle(el.querySelector('.face')).transform).m41) < 1), '小滑动后回弹归零');

  await page.evaluate(() => window.__swipe(document.querySelectorAll('#list .card')[0], 28, 64, false));
  await page.waitForTimeout(280);
  ok(posts.length === 0, '纵向手势不触发左右滑动作', JSON.stringify(posts));

  await page.evaluate(() => window.__swipe(document.querySelectorAll('#list .card')[0], 82, 3, true));
  ok((await page.textContent('#list .card .hint.l .label')).includes('松手'), '过阈值显示松手动作');
  await page.evaluate(() => window.__touch(document.querySelectorAll('#list .card')[0], 'touchcancel', 0, 0));
  await page.waitForTimeout(300);
  ok(posts.length === 0, 'touchcancel 不提交动作', JSON.stringify(posts));
  ok(await page.locator('#list .card').nth(0).evaluate((el) => Math.abs(new DOMMatrixReadOnly(getComputedStyle(el.querySelector('.face')).transform).m41) < 1), 'touchcancel 后回弹归零');

  await page.locator('#list .card').nth(0).click();
  await page.waitForTimeout(400);
  ok(await page.isVisible('#pchat'), '点卡片进入聊天页');
  ok(!(await page.isVisible('#tabbar')), '聊天页隐藏底部页签');
  await page.click('#chatBack');

  await page.setViewportSize({ width: 360, height: 800 });
  await page.waitForTimeout(150);
  posts.length = 0;
  await page.click('#multiSw');
  await page.locator('#list .card').nth(0).click();
  await page.locator('#list .card').nth(1).click();
  ok(await page.evaluate(() => {
    const bar = document.querySelector('#batchBar');
    const r = bar.getBoundingClientRect();
    const kids = [...bar.children].map((el) => el.getBoundingClientRect());
    return bar.scrollWidth <= bar.clientWidth + 1 && kids.every((k) => k.left >= r.left && k.right <= r.right + 1);
  }), '360px 小屏批量操作栏不溢出');
  await page.click('#batchAck');
  await page.waitForTimeout(120);
    // 轮询可能恰好在这 120ms 内把已 ACK 的两张收掉（列表已从 6 → 4）：两种都算收走成功。
    ok(await page.locator('#list .card.gone').count() >= 1 || await cards() <= 4, '批量销账两张卡片错峰收走');
  await page.waitForTimeout(1000);
  ok(await cards() === 4, '批量销账后从 6 条减到 4 条', String(await cards()));
  ok(posts.filter((p) => p.cmd === 'ack').length === 2, '批量销账只发两次 ack', JSON.stringify(posts));
  ok(!(await page.isVisible('#batchBar')), '批量完成后退出多选');

  ok((await page.textContent('#tabbar .tab[data-tab="1"]')).includes('派发'), '中间页签已改为派发');
  ok(!(await page.textContent('#tabbar .tab[data-tab="1"]')).includes('事件流'), '事件流不再出现在手机页');
  // 第三个页签是应用页（2026-11-23 取代「状态」）：四列网格 + 点卡启动 + 编辑入口。
  ok((await page.textContent('#tabbar .tab[data-tab="2"]')).includes('应用'),
    '第三个页签是应用', await page.textContent('#tabbar .tab[data-tab="2"]'));
  ok(!(await page.textContent('#tabbar .tab[data-tab="2"]')).includes('状态'),
    '第三个页签不再叫状态');
  posts.length = 0;
  await page.click('#tabbar .tab[data-tab="2"]');
  await page.waitForSelector('#papps:not([hidden]) .appcard');
  ok(await page.isVisible('#papps'), '点页签切到应用页');
  ok(!(await page.isVisible('#pwork')) && !(await page.isVisible('#pdispatch')),
    '应用页时另两个页面都隐藏');
  const appCards = page.locator('#papps .appcard');
  ok(await appCards.count() === 6, '应用卡片按目录条数渲染', String(await appCards.count()));
  ok(await page.locator('#papps .appcard img').count() === 6, '每张卡片都有图标');
  ok(await page.locator('#papps .appcard .aico img').count() === 6, '图标在 .aico 里');
  // 图标下方带应用名（只留图标会认不出谁是谁）；状态文案仍只在电脑端。
  ok(await page.locator('#papps .appcard .aname').count() === 6, '每张卡片都有应用名');
  ok((await appCards.nth(0).locator('.aname').textContent()) === '浏览器',
    '卡片名就是应用名', await appCards.nth(0).locator('.aname').textContent());
  ok((await appCards.nth(2).locator('.aname').textContent()) === '剪映',
    '第三张是剪映', await appCards.nth(2).locator('.aname').textContent());
  ok(await page.locator('#papps .appcard .astate').count() === 0, '卡片上没有状态文案');
  ok(await page.locator('#papps .appcard.on').count() === 5, '只有装了的是可点态');
  // 没有标题/说明/底部汇总与开关。
  ok(await page.locator('#papps .apphead').count() === 0, '应用页没有标题/说明');
  ok(await page.locator('#papps #appsSummary').count() === 0, '应用页没有底部汇总');
  ok(await page.locator('#appsVoice').count() === 0, '应用页没有语音启动开关');
  ok(await page.locator('#appsSystem').count() === 0, '应用页没有语音系统控制开关');
  // 桌面式四列网格：CSS Grid + 按行排，图标直接在页面底上（无底板）。
  const gridInfo = await page.locator('#appsGrid').evaluate((el) => {
    const cs = getComputedStyle(el);
    const rs = [...el.querySelectorAll('.appcard')].map((c) => c.getBoundingClientRect());
    return {
      display: cs.display,
      cols: cs.gridTemplateColumns.split(' ').filter(Boolean).length,
      firstRow: rs.filter((r) => Math.abs(r.top - rs[0].top) < 2).length,
    };
  });
  ok(gridInfo.display === 'grid' && gridInfo.cols === 4, '应用页是四列网格', JSON.stringify(gridInfo));
  ok(gridInfo.firstRow === 4, '应用按行排（第一行 4 个）', JSON.stringify(gridInfo));
  const icoBox = await page.locator('#papps .appcard .aico').first().evaluate((el) => {
    const r = el.getBoundingClientRect();
    const cs = getComputedStyle(el);
    return {
      w: Math.round(r.width), h: Math.round(r.height),
      bg: cs.backgroundColor, border: cs.borderTopWidth,
    };
  });
  ok(icoBox.w === 60 && icoBox.h === 60 && icoBox.bg === 'rgba(0, 0, 0, 0)' && icoBox.border === '0px',
     '图标直接落在页面底上（60px 图标位、无底板）', JSON.stringify(icoBox));
  // 点卡启动 → appOpen（只发动作，不跳页）。
  await appCards.nth(0).click();
  await page.waitForTimeout(260);
  const appOpenPost = posts.filter((p) => p.cmd === 'appOpen');
  ok(appOpenPost.length === 1, '点卡片发 appOpen', JSON.stringify(posts));
  ok(appOpenPost[0] && appOpenPost[0].id === 'browser', 'appOpen 带应用 id', JSON.stringify(appOpenPost));
  ok((await page.textContent('#toast')).includes('浏览器'), '点卡后有提示', await page.textContent('#toast'));
  // 没装的那张点了不发请求。
  posts.length = 0;
  await page.locator('#papps .appcard').nth(4).click({ force: true });
  await page.waitForTimeout(220);
  ok(posts.filter((p) => p.cmd === 'appOpen').length === 0, '没装的应用点了不发启动');
  // 编辑态：× 只在进编辑后出现；点 × 打开确认弹层、不触发启动；退出编辑后消失。
  await page.click('#appsEdit');
  await page.waitForTimeout(160);
  ok(await page.locator('#papps .appcard.editing').count() === 6, '编辑态所有卡片进入编辑');
  ok(await page.locator('#papps .appcard .adel').count() === 6, '编辑态出现移除/隐藏按钮');
  ok(await page.locator('#appsEdit').evaluate((el) => el.classList.contains('on')), '编辑按钮高亮');
  posts.length = 0;
  await page.locator('#papps .appcard .adel').nth(1).click();
  await page.waitForSelector('#apMask:not([hidden])');
  ok((await page.textContent('#apTitle')).includes('隐藏内置应用'), '点 × 打开隐藏确认', await page.textContent('#apTitle'));
  ok(posts.filter((p) => p.cmd === 'appOpen').length === 0, '编辑态点 × 不触发启动');
  await page.click('#apClose');
  await page.waitForTimeout(120);
  await page.click('#appsEdit');
  await page.waitForTimeout(160);
  ok(await page.locator('#papps .appcard .adel').count() === 0, '退出编辑态后删除按钮消失');
  await page.click('#tabbar .tab[data-tab="1"]');
  await page.waitForSelector('#sessList .sescard');
  ok(await page.locator('#agentChips .ag-item').count() === 7, '会话目录列出全部 7 个 Agent（含 4 个 0 会话的）', String(await page.locator('#agentChips .ag-item').count()));
  ok(await page.locator('#agentChips .ag-item').nth(0).evaluate((el) => el.classList.contains('on')), '默认选中最近 Agent');
  ok(await page.locator('#sessList .sescard').count() === 6, '展示所选 Agent 的完整项目会话');
  ok(await page.locator('#sessList .projhead').count() === 6, '项目、未分组、已归档分别成组');
  const heads = page.locator('#sessList .projhead');
  const labels = await page.locator('#sessList .projlabel').allTextContents();
  ok(labels.includes('tuwen-editor · githubrepos'), '同名活跃项目显示上级目录');
  ok(labels.includes('tuwen-editor · Desktop'), '同名归档项目显示上级目录');
  ok(labels.filter((s) => s.includes('tuwen-editor')).length === 2, '同名项目不合并');
  ok((await heads.nth(4).textContent()).includes('未分类'), '未分类任务单独成组');
  ok(await page.locator('#sessList .arcsec').count() === 1, '已归档单独成区');
  ok((await page.locator('#sessList .arcsec .arcname').textContent()) === '已归档', '区头写「已归档」');
  ok((await page.locator('#sessList .arcsec .arccount').textContent()).includes('1 个会话'), '区头报会话数=1');
  ok(await page.locator('#sessList .arcsec').evaluate((el) => el.classList.contains('closed')), '已归档区默认收起');
  ok(await page.locator('#sessList').evaluate((el) => el.lastElementChild.classList.contains('arcsec')), '归档区挂在列表最底部');
  ok(await page.locator('#sessList .projgroup.archived .projarch').count() === 0, '归档区内组头不重复「已归档」徽标');
  ok(await page.locator('#sessList .projgroup.archived .sescard.readonly').count() === 1, '归档项目默认只读');
  ok((await heads.last().textContent()).includes('1 个'), '分组标题显示会话数');
  ok(await page.locator('#sessList .projbody:not([hidden])').evaluateAll((els) => els.filter((el) => el.getBoundingClientRect().height > 0).length) === 1, '默认只展开最近一个项目');
  await page.click('#sessList .archead');
  await page.waitForTimeout(120);
  ok(!(await page.locator('#sessList .arcsec').evaluate((el) => el.classList.contains('closed'))), '点区头能展开归档区');
  ok(!(await page.locator('#sessList .arcsec .projbody').first().evaluate((el) => el.hidden)), '归档区里第一个项目默认展开');
  ok(await page.locator('#sessList .arcsec .sescard').first().isVisible(), '展开后归档会话可见');
  await page.click('#sessList .archead');
  await page.waitForTimeout(120);
  ok(await page.locator('#sessList .arcsec').evaluate((el) => el.classList.contains('closed')), '再点一次收起归档区');
  ok((await page.textContent('#sessList .sescard .sestitle')).includes('多选与滑动'), '会话标题可见');
  ok((await page.textContent('#sessList .sescard .sestop')).includes('等你处理'), '会话目录带活卡状态');

  const firstGroup = page.locator('#sessList .projgroup').first();
  await firstGroup.locator('.projhead').click();
  ok(await firstGroup.locator('.projhead').getAttribute('aria-expanded') === 'false', '项目组可收起');
  ok(await firstGroup.locator('.projbody').evaluate((el) => el.hidden), '收起后组内容隐藏');
  ok(await page.locator('#sessList .projbody:not([hidden]) .sescard').evaluateAll((els) => els.filter((el) => el.getBoundingClientRect().height > 0).length) === 0, '收起只隐藏本组会话');

  await page.locator('#agentChips .ag-item').nth(1).click();
  await page.waitForTimeout(120);
  await page.locator('#agentChips .ag-item').nth(0).click();
  await page.waitForTimeout(120);
  ok(await page.locator('#sessList .projgroup').first().evaluate((el) => el.classList.contains('closed')), '切换 Agent 后折叠状态保持');
  await page.locator('#sessList .projgroup').first().locator('.projhead').click();
  ok(await page.locator('#sessList .projgroup').first().locator('.projhead').getAttribute('aria-expanded') === 'true', '项目组可重新展开');

  // —— 派发 Agent 横排圆形小图标 + 编辑/撤销/恢复交互 ——
  const stripGeom = await page.evaluate(() => {
    const box = document.getElementById('agentChips');
    const cs = getComputedStyle(box);
    const items = [...box.querySelectorAll('.ag-item')];
    const rowsTop = items.map((el) => +el.getBoundingClientRect().top.toFixed(1));
    const circles = items.map((el) => {
      const c = el.querySelector('.ag-circle');
      const r = c.getBoundingClientRect();
      const im = el.querySelector('img.ag-img');
      const nm = el.querySelector('.ag-name').getBoundingClientRect();
      const brCss = getComputedStyle(c).borderTopLeftRadius;
      const br = brCss.endsWith('%') ? parseFloat(brCss) / 100 * r.width : parseFloat(brCss);
      const nmEl = el.querySelector('.ag-name');
      const bcs = getComputedStyle(c);
      const bwOk = ['borderTopWidth', 'borderBottomWidth', 'borderLeftWidth', 'borderRightWidth']
        .every((k) => parseFloat(bcs[k]) === 2);
      const imRect = im ? im.getBoundingClientRect() : null;
      const on = el.classList.contains('on');
      const cols = ['borderTopColor', 'borderBottomColor', 'borderLeftColor', 'borderRightColor'].map((k) => bcs[k]);
      const allSameColor = cols.every((v) => v === cols[0]);
      const opaque = (v) => { const m = /rgba?\(([^)]+)\)/.exec(v); if (!m) return true; const p = m[1].split(',').map(Number); return (p.length > 3 ? p[3] : 1) > 0.99; };
      return { round: Math.abs(br - r.width / 2) < 0.6, sizeOk: Math.abs(r.width - 44) < 1,
        nameBelow: nm.top >= r.bottom - 1, imgOk: !!(im && im.complete && im.naturalWidth > 0),
        captionFit: nmEl.scrollWidth <= nmEl.clientWidth + 1, label: nmEl.textContent,
        borderRing: bwOk && bcs.boxShadow === 'none' && (!on || (allSameColor && opaque(cols[0]))),
        imgInside: !im || (imRect && Math.abs(imRect.width - (r.width - 4)) <= 1.5),
        inBox: r.left >= box.getBoundingClientRect().left - 0.5 && r.right <= box.getBoundingClientRect().right + 0.5 };
    });
    const onItem = box.querySelector('.ag-item.on');
    const onC = onItem && onItem.querySelector('.ag-circle');
    const onR = onC && onC.getBoundingClientRect();
    const bRect = box.getBoundingClientRect();
    const selInView = !!onR && onR.left >= bRect.left - 0.5 && onR.right <= bRect.right + 0.5 && onR.top >= bRect.top - 0.5 && onR.bottom <= bRect.bottom + 0.5;
    return { wrap: cs.flexWrap, overflowX: cs.overflowX, sbw: cs.scrollbarWidth,
      sameRow: Math.max(...rowsTop) - Math.min(...rowsTop) <= 2,
      scrollable: box.scrollWidth > box.clientWidth,
      noLetters: items.every((el) => el.querySelector('.ag-circle').textContent.trim() === '' && !el.querySelector('.ag-fb')),
      circlesOk: circles.every((x) => x.round && x.sizeOk && x.nameBelow && x.imgOk && x.borderRing && x.imgInside),
      allCaptionFit: circles.every((x) => x.captionFit), selInView,
      noCodeBuddy: !CATALOG.agents.some((a) => a.exe === 'CodeBuddy.exe'),
      labels: circles.map((x) => x.label),
      count: items.length };
  });
  ok(stripGeom.count === 7 && stripGeom.wrap === 'nowrap' && stripGeom.sameRow && stripGeom.scrollable
    && stripGeom.sbw === 'none' && stripGeom.circlesOk && stripGeom.allCaptionFit
    && stripGeom.selInView && stripGeom.noCodeBuddy && stripGeom.noLetters,
    'Agent 一横排圆图标：候选池不含 CodeBuddy、纯图标零字母占位、选中环完整不被裁切、名字零截断', JSON.stringify(stripGeom));

  // 普通态：右键/长按不再触发移除或原生 confirm。
  const normalSafe = await page.evaluate(async () => {
    window.__origConfirm = window.confirm; window.__confirmCalls = 0;
    window.confirm = () => { window.__confirmCalls++; return true; };
    const first = document.querySelector('#agentChips .ag-item');
    first.dispatchEvent(new MouseEvent('contextmenu', { bubbles: true, cancelable: true }));
    first.dispatchEvent(new PointerEvent('pointerdown', { bubbles: true }));
    await new Promise((r) => setTimeout(r, 700));
    first.dispatchEvent(new PointerEvent('pointerup', { bubbles: true }));
    return { active: document.querySelectorAll('#agentChips .ag-item').length, confirmCalls: window.__confirmCalls };
  });
  ok(normalSafe.active === 7 && normalSafe.confirmCalls === 0,
    '普通态长按/右键不移除也不弹 confirm，轻点只切换', JSON.stringify(normalSafe));

  // 进入编辑态：− 角标出现、列表禁点、0 隐藏时不显示恢复全部。
  await page.click('#agentEditBtn');
  await page.waitForTimeout(80);
  const editOn = await page.evaluate(() => ({
    text: document.getElementById('agentEditBtn').textContent,
    pressed: document.getElementById('agentEditBtn').getAttribute('aria-pressed'),
    badges: document.querySelectorAll('#agentChips .ag-badge.rm').length,
    listPe: getComputedStyle(document.getElementById('sessList')).pointerEvents,
    hint: document.getElementById('dispatchCount').textContent,
  }));
  ok(editOn.text === '完成' && editOn.pressed === 'true' && editOn.badges === 7 && editOn.listPe === 'none',
    '编辑态：按钮变「完成」、7 个 − 角标、会话列表禁点防误触', JSON.stringify(editOn));

  // 点第 1 个移除（无 confirm）→ 撤销条出现、1 个隐藏时「恢复全部」隐藏 → 点「撤销」恢复。
  await page.locator('#agentChips .ag-item[data-kind="active"]').nth(0).click();
  await page.waitForSelector('#agUndoBar:not([hidden])');
  await page.waitForTimeout(280);
  const afterOneHide = await page.evaluate(() => ({
    active: document.querySelectorAll('#agentChips .ag-item[data-kind="active"]').length,
    hidden: document.querySelectorAll('#agentChips .ag-item[data-kind="hidden"]').length,
    addBadges: document.querySelectorAll('#agentChips .ag-badge.add').length,
    undoTxt: document.getElementById('agUndoTxt').textContent,
    restoreAllShown: !!document.getElementById('agRestoreAllBtn'),
    confirmCalls: window.__confirmCalls,
  }));
  ok(afterOneHide.active === 6 && afterOneHide.hidden === 1 && afterOneHide.addBadges === 1
    && afterOneHide.undoTxt.includes('已移除') && !afterOneHide.restoreAllShown && afterOneHide.confirmCalls === 0,
    '编辑态点 − 直接移除（不弹 confirm）：活跃 6、隐藏 1 带 +、撤销条出现、仅 1 个隐藏时不显示「恢复全部」', JSON.stringify(afterOneHide));
  await page.click('#agUndoBtn');
  await page.waitForTimeout(300);
  ok(await page.evaluate(() => document.querySelectorAll('#agentChips .ag-item[data-kind="active"]').length === 7
    && document.querySelectorAll('#agentChips .ag-item[data-kind="hidden"]').length === 0
    && document.getElementById('agUndoBar').hidden),
  '撤销后第 7 个 Agent 回来、隐藏清空、撤销条收起');

  // 单独点隐藏图标的 + 恢复。
  await page.locator('#agentChips .ag-item[data-kind="active"]').nth(2).click();
  await page.waitForTimeout(280);
  await page.locator('#agentChips .ag-item[data-kind="hidden"]').first().click();
  await page.waitForTimeout(300);
  ok(await page.evaluate(() => document.querySelectorAll('#agentChips .ag-item[data-kind="active"]').length === 7),
    '编辑态点隐藏圆图标的 + 单独恢复一个');

  // 连删两个 → 出现「恢复全部」（>1 才显示）→ 一键恢复全部并自动退出编辑态。
  await page.locator('#agentChips .ag-item[data-kind="active"]').nth(0).click();
  await page.waitForTimeout(260);
  await page.locator('#agentChips .ag-item[data-kind="active"]').nth(0).click();
  await page.waitForTimeout(280);
  const twoHidden = await page.evaluate(() => ({
    active: document.querySelectorAll('#agentChips .ag-item[data-kind="active"]').length,
    hidden: document.querySelectorAll('#agentChips .ag-item[data-kind="hidden"]').length,
    restoreAll: !!document.getElementById('agRestoreAllBtn'),
  }));
  ok(twoHidden.active === 5 && twoHidden.hidden === 2 && twoHidden.restoreAll,
    '隐藏 2 个时出现「恢复全部」入口', JSON.stringify(twoHidden));
  await page.click('#agRestoreAllBtn');
  await page.waitForTimeout(320);
  const afterRestoreAll = await page.evaluate(() => ({
    active: document.querySelectorAll('#agentChips .ag-item[data-kind="active"]').length,
    hidden: document.querySelectorAll('#agentChips .ag-item[data-kind="hidden"]').length,
    btnText: document.getElementById('agentEditBtn').textContent,
    pressed: document.getElementById('agentEditBtn').getAttribute('aria-pressed'),
    listPe: getComputedStyle(document.getElementById('sessList')).pointerEvents,
    confirmCalls: window.__confirmCalls,
    origConfirm: typeof window.__origConfirm === 'function',
  }));
  await page.evaluate(() => { if (window.__origConfirm) window.confirm = window.__origConfirm; window.__confirmCalls = undefined; });
  ok(afterRestoreAll.active === 7 && afterRestoreAll.hidden === 0 && afterRestoreAll.btnText === '编辑'
    && afterRestoreAll.pressed === 'false' && afterRestoreAll.listPe !== 'none' && afterRestoreAll.confirmCalls === 0,
    '「恢复全部」一键恢复 7 个并自动退出编辑态、列表恢复可点，全程 0 次 confirm', JSON.stringify(afterRestoreAll));
  await page.locator('#agentChips .ag-item').nth(0).click();
  await page.waitForTimeout(120);

  await page.locator('#sessList .sescard').nth(0).click();
  await page.waitForSelector('#pchat:not([hidden]) .chatlist .bub');
  // 聊天页 DOM 是复用的：切会话时 .bub 可能还是上一屏的，等**数据到齐**
  // （chatMeta 由 /m/session 的响应写入）再断言标题/条数，否则会在
  // fetch 往返的空窗里读到初始 {}（2026-11-18 踩到）。
  await page.waitForFunction(() => chatMeta && chatMeta.sessionTitle);
  // 返回键是纯图标（文字退到 aria-label），别断言 textContent。
  ok((await page.getAttribute('#chatBack', 'aria-label')).includes('派发'),
    '会话聊天页返回派发');
  ok((await page.textContent('#chatTitle')).includes('手机页多选'), '会话聊天页标题正确');
  ok((await page.textContent('#chatSub')).includes('WorkBuddy AI'), '会话聊天页显示 Agent');
  ok(await page.locator('#chatList .bub').count() === 7, '会话聊天记录已加载');
  // 系统信息行：工具调用耗时/后台任务，灰色一行，不算对话气泡
  ok(await page.locator('#chatList .bubsys:not(.bublive)').count() === 1, '系统信息行渲染出来');
  ok((await page.locator('#chatList .bubsys:not(.bublive)').first().textContent())
    .includes('执行命令 5.7s'), '系统信息行带耗时与命令摘要');
  // 底部实时行（2026-11-20 用户报「长时间不显示进度内容」）：长轮里 transcript
  // 没新行，靠这行说明正在干什么；文案变了原位刷新，不能一条条堆上去。
  ok(await page.locator('#chatList .bublive').count() === 1, '实时行渲染且只有一条');
  ok((await page.locator('#chatList .bublive .t').textContent()).includes('思考：'),
    '实时行显示活动内容（不只是时长）');
  LIVE_TEXT = '执行 exec_command · npm run build · 本轮已 13m50s';
  await page.waitForFunction(
    () => document.querySelectorAll('#chatList .bublive').length === 1 &&
          (document.querySelector('#chatList .bublive .t') || {}).textContent.includes('exec_command'),
    null, { timeout: 6000 });
  ok(await page.locator('#chatList .bublive').count() === 1, '实时行原位更新、不堆叠');

  posts.length = 0;
  await page.fill('#chatText', '拒绝这条派发');
  await page.click('#chatSend');
  await page.waitForTimeout(260);
  ok((await page.textContent('#chatNotice')).includes('没发出去'), '派发拒绝原因可见');
  ok((await page.inputValue('#chatText')) === '拒绝这条派发', '派发失败保留草稿');

  await page.fill('#chatText', '把这个会话的说明改短一点');
  await page.click('#chatSend');
  await page.waitForTimeout(320);
  ok(posts.some((p) => p.cmd === 'dispatchSession' && p.session === 'sess-8f31c2a9' && p.agent === 'WorkBuddyAI.exe'), '任意会话派发参数正确', JSON.stringify(posts));
  ok(((await page.textContent('#chatNotice')) || '').trim() === '', '派发成功不再弹结果提示');
  ok((await page.locator('#chatList .bub.user').last().textContent()).includes('把这个会话的说明改短一点'),
    '派发消息先上屏成对话气泡（不等真记录）');
  ok((await page.inputValue('#chatText')) === '', '派发成功后清空草稿');

  // 附件：多选上传 → chip 条 → 只有附件也能发 → 路径拼进正文 → 送达后清空。
  // 上传走的是「无待办 id、只带 session/project」那条路（派发页直进会话），
  // 正是 2026-11-18 修掉必 404 的分支。
  UPLOADS.length = 0;
  ok(await page.locator('#chatAtts').evaluate((el) => el.hidden), '无附件时附件条隐藏');
  await page.setInputFiles('#chatFile', [
    // 真 PNG 字节（1x1）：坏图会走 onerror 退回图标，缩略图断言就测不到了。
    { name: '截图一.png', mimeType: 'image/png',
      buffer: Buffer.from('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8AAAwAB/AF+H+YAAAAASUVORK5CYII=', 'base64') },
    { name: 'notes.txt', mimeType: 'text/plain', buffer: Buffer.from('hello') },
  ]);
  await page.waitForFunction(() => ATTS[''] && ATTS[''].length === 2);
  ok(await page.locator('#chatAtts .catt').count() === 2, '多选附件都进 chip 条');
  ok(await page.locator('#chatAtts img').count() === 1, '图片附件带缩略图');
  ok(UPLOADS.length === 2 && UPLOADS[0].session === 'sess-8f31c2a9' && UPLOADS[0].id === '',
    '上传带会话上下文（无待办 id 也能定位）', JSON.stringify(UPLOADS));
  ok((await page.textContent('#chatAtts')).includes('截图一.png'), 'chip 显示文件名');
  ok(await page.isEnabled('#chatSend'), '只有附件也能点亮发送键');

  posts.length = 0;
  await page.click('#chatSend');
  await page.waitForTimeout(360);
  const sentAtt = posts.filter((p) => p.cmd === 'dispatchSession').pop();
  ok(sentAtt && sentAtt.text.includes('请查看文件：') && sentAtt.text.includes('notes.txt'),
    '发送时把附件路径拼进正文', JSON.stringify(sentAtt));
  // 只给路径会让 agent 不读就编（2026-11-18 的根因），正文必须带强制指令。
  ok(sentAtt && sentAtt.text.includes('请先用 Read 工具') &&
     sentAtt.text.includes('不要凭文件名或路径猜测内容'),
    '正文带「先读再答、不许猜」的指令', sentAtt && sentAtt.text.slice(0, 80));
  ok((await page.inputValue('#chatText')) === '', '附件路径不落回输入框');
  ok(await page.locator('#chatAtts .catt').count() === 0, '派发成功后附件条清空');

  await page.setInputFiles('#chatFile', [
    { name: 'x.md', mimeType: 'text/markdown', buffer: Buffer.from('# x') }]);
  await page.waitForFunction(() => ATTS[''] && ATTS[''].length === 1);
  await page.locator('#chatAtts .catt .x').click();
  ok(await page.locator('#chatAtts .catt').count() === 0, '× 可移除附件');
  ok(await page.locator('#chatAtts').evaluate((el) => el.hidden), '移除后附件条收起');

  // 手机传的附件：正文里的「请查看文件：路径」要折叠成缩略图/文件条。
  ok((await page.locator('.bubatt').count()) >= 1, '附件行折叠成缩略图/文件条');
  const uTxt = await page.locator('.bub.user').first().textContent();
  ok(!uTxt.includes('请查看文件'), '正文里不再露出「请查看文件：路径」', uTxt);
  // 图片是「看」不是「下」（用户 2026-11-22）：点一下弹全屏查看器，
  // 不能像改之前那样直接落盘。想存去浮层里点「保存到手机」。
  {
    const imgAtt = page.locator('.bubatt.img').first();
    ok(await imgAtt.count() >= 1, '对话里的图片渲染成缩略图');
    ok(await imgAtt.evaluate((el) => !el.hasAttribute('download')),
      '图片气泡不带 download 属性（长按/中键也不会直接落盘）');
    let imgDownload = false;
    page.once('download', () => { imgDownload = true; });
    await imgAtt.click();
    await page.waitForTimeout(700);
    ok(!imgDownload, '点图片不会触发下载');
    ok(await page.locator('#imgView').evaluate((el) => !el.hidden),
      '点图片弹出查看浮层');
    ok((await page.locator('#ivStage img').count()) === 1, '浮层里有大图');
    const ivName = await page.textContent('#ivName');
    ok(ivName.includes('shot.jpg'), '浮层标题是文件名', ivName);
    // 浮层里的保存才真下载（下载契约不变）。
    const [ivDl] = await Promise.all([
      page.waitForEvent('download', { timeout: 8000 }),
      page.click('#ivSave'),
    ]);
    ok(ivDl.suggestedFilename() === '20261118-204924-965-shot.jpg',
      '浮层里的保存走同一下载契约（服务端真实文件名）',
      ivDl.suggestedFilename());
    await page.click('#ivClose');
    ok(await page.locator('#imgView').evaluate((el) => el.hidden), '关闭后浮层隐藏');
  }

  // Agent 产物：清单在 m.files 里（服务端合成），气泡下长出「下载到手机」文件条，
  // 链接指向工作区下载。
  ok((await page.locator('.bubfile').count()) >= 2, 'Agent 产物的文件条渲染出来');
  const bf = await page.locator('.bubfile').first().getAttribute('href');
  ok(bf.includes('scope=project') && bf.includes('rel='),
    '文件条指向工作区下载（scope=project）', bf);
  const bfTxt = await page.locator('.bubfile').first().textContent();
  ok(bfTxt.includes('下载到手机'), '文件条带「下载到手机」', bfTxt);

  // 宿主摆出来的产物：正文里的路径写法再怪（反引号包着、带全角括号的目录），
  // 卡片也只认服务端给的清单，卡片名带扩展名、同一份文件只出一张。
  // 注意定位到「含 .hwt 的那条气泡」而不是 last()：后面还有一条项目外产物
  // 的消息（sm5），last() 会指错气泡。
  const pfBub = page.locator('.bub.assistant', { hasText: '凝蓝_OS8.hwt' }).first();
  const pfCard = pfBub.locator('.bubfile', { hasText: '凝蓝_OS8.hwt' });
  ok(await pfCard.count() === 1, 'present_files 产物渲染成文件条');
  const pfHref = await pfCard.getAttribute('href');
  ok(pfHref && pfHref.includes('scope=project') && decodeURIComponent(pfHref).includes('凝蓝_OS8.hwt'),
    'present_files 文件条指向工作区下载', pfHref);
  // 正文里的中文相对路径：卡片名必须带扩展名，且不能跟 present_files 重复成两张。
  const pfNames = await pfBub.locator('.bubfile b').allTextContents();
  ok(pfNames.includes('凝蓝_OS8.hwt'), '文件条名字带扩展名（不是「凝蓝_OS8」）', pfNames);
  ok(pfNames.filter((n) => n.startsWith('凝蓝_OS8')).length === 1, '同一产物只出一张卡片', pfNames);
  ok(await pfBub.locator('.bubfile').count() === 2, '气泡里正好两张产物卡片（hwt + 预览图）',
    pfNames);

  // 项目外的产物（Qoder / WorkBuddy 的链接是 file:/// URI，2026-11-25 用户报
  // 「Qoder 会话不显示文件下载到手机」）：服务端解 URI、解码中文、核实磁盘后
  // 给 abs，页面同样长出「下载到手机」文件条，走 scope=abs。
  // 上面第三条 .json 不是可下类型（那是刻意的安全边界），服务端不列，所以只出两张卡。
  {
    const uriBub = page.locator('.bub.assistant', { hasText: '75 秒成片' }).first();
    const uriCards = uriBub.locator('.bubfile');
    ok(await uriCards.count() === 2, '项目外产物（file:/// URI）也渲染成文件条（不可下类型服务端就不列）',
      await uriCards.allTextContents());
    const names = await uriBub.locator('.bubfile b').allTextContents();
    ok(names.some((n) => n === 'LiquidDesk-1.5.0-75s-4K60-r03.mp4'),
      'file:/// 产物卡片名带完整扩展名', names);
    ok(names.some((n) => n === '快休B站封面-1920x1080.jpg'),
      'percent 编码的中文文件名被解码', names);
    const hrefs = await uriCards.evaluateAll((els) => els.map((e) => e.getAttribute('href')));
    ok(hrefs.every((h) => h && h.includes('scope=abs') && h.includes('/m/file?')),
      '项目外产物走 abs 下载（scope=abs）', hrefs);
    const txt = await uriCards.first().textContent();
    ok(txt.includes('下载到手机'), '项目外产物文件条带「下载到手机」', txt);
  }

  // WorkBuddy AI 的交付（2026-12-12 用户实测「文件取不到」）：present_files 给的
  // 图标包**没有扩展名**（内容是 zip）。页面照常出卡，下载文件名带服务端按
  // 文件头补的 .zip；同批的 .py 与无后缀说明不是可下类型，服务端合成清单时
  // 就不列——以前 .py 也是一张「下载到手机」，点了只能报「已移动或删除」。
  {
    const wbBub = page.locator('.bub.assistant', { hasText: '白环已外移' }).first();
    const cards = wbBub.locator('.bubfile');
    const names = await cards.locator('b').allTextContents();
    ok(JSON.stringify(names) === JSON.stringify(
      ['预览_高光vs折射_大图.png', 'icons-OS11边缘折射']),
    'present_files：无后缀产物出卡，不可下类型（.py、说明）服务端不列', JSON.stringify(names));
    const packCard = cards.filter(
      { has: page.locator('b', { hasText: /^icons-OS11边缘折射$/ }) });
    const packHref = await packCard.getAttribute('href');
    ok(packHref.includes('scope=project') && decodeURIComponent(packHref).includes(
      'rel=assets/icons/icons-OS11边缘折射/icons-OS11边缘折射'),
    '无后缀产物的链接是工作区相对路径（rel 原样、不补扩展名）', packHref);
    const [dlPack] = await Promise.all([
      page.waitForEvent('download', { timeout: 8000 }),
      packCard.click(),
    ]);
    ok(dlPack.suggestedFilename() === 'icons-OS11边缘折射.zip',
      '无后缀产物下载名带服务端按文件头补的扩展名', dlPack.suggestedFilename());
    const dlPackPath = await dlPack.path();
    ok(dlPackPath && fs.readFileSync(dlPackPath).toString() === 'DOWNLOAD',
      '无后缀产物下载字节完整');
    // 类型不许下的文件（无后缀、文件头也认不出的文本）：气泡里根本不会有它的卡
    // （上面的 names 就是证据）。但下载出口本身仍要守约——别的入口（电脑文件
    // 面板、手拼的链接）碰到它时，页面说「类型不支持」，不许报「可能已移动或
    // 删除」，不许触发下载、不许去走 resolve 兜底。
    REFUSED.length = 0;
    FILES.length = 0;
    let refusedDownload = false;
    page.once('download', () => { refusedDownload = true; });
    await page.evaluate(() => saveFile(fpUrl(null, '产物/图标集制作中/说明')));
    await page.waitForFunction(
      () => (document.getElementById('toast') || {}).textContent.includes('类型'), null,
      { timeout: 6000 });
    ok(!refusedDownload, '类型不许下的文件不触发下载');
    const refusedToast = await page.textContent('#toast');
    ok(refusedToast.includes('不是能下载到手机的类型') &&
       !refusedToast.includes('移动或删除'),
    '类型不许下时页面说的是类型，不是「已移动或删除」', refusedToast);
    ok(REFUSED.length === 1 && REFUSED[0].method === 'HEAD' &&
       FILES.every((x) => !x.resolve),
    '类型不许下：一次 HEAD 就说清楚，不再去试 resolve', JSON.stringify(REFUSED));
  }

  // 电脑文件面板：列出会话 inbox，行上带下载链接，× 能关。
  // 产物 = 工作区产物（rel）+ 正文提到的项目外产物（abs，2026-11-21 用户报
  // 「桌面的封面在面板里一条都看不到」）。合并按 mtime 排，上限 30。
  FILES.length = 0;
  await page.click('#chatFiles');
  await page.waitForSelector('#chatFilePanel:not([hidden]) .frow');
  ok(await page.locator('#chatFilePanel .frow').count() === 6, '面板列出产物（含 abs）+ inbox');
  const fc = await page.textContent('#chatFileCount');
  ok(fc.includes('产物 2') && fc.includes('文件 4'), '面板报文件数（产物 · 文件）', fc);
  // 产物行：第一行是 rel 路径的位置换成时间戳（用户 2026-11-19：上级目录没用）。
  const aHref = await page.locator('#chatFilePanel .frow').first().getAttribute('href');
  ok(aHref.includes('scope=project') && aHref.includes('rel='),
    '产物行指向工作区下载', aHref);
  const aDir = await page.locator('#chatFilePanel .frow').first().locator('.fdir').textContent();
  ok(aDir && !aDir.includes('/') && /\d/.test(aDir), '产物行第二行是时间戳不是路径', aDir);
  // abs 产物行：正文提到的桌面文件，必须出现在产物区、指向 scope=abs。
  const absRow = page.locator('#chatFilePanel .frow', { hasText: 'LiquidDesk-1.4.7-B站封面-4x3.jpg' });
  ok(await absRow.count() === 1, '正文提到的桌面产物出现在产物区');
  const absHref = await absRow.getAttribute('href');
  ok(absHref.includes('scope=abs') && absHref.includes('4x3.jpg'),
    'abs 产物行指向 abs 下载', absHref);
  const fhref = await page.locator('#chatFilePanel .frow').nth(2).getAttribute('href');
  ok(fhref.includes('/m/file?') && fhref.includes('name=') && fhref.includes('session=sess-8f31c2a9'),
    '文件行指向下载路由且带会话上下文', fhref);
  const fDir = await page.locator('#chatFilePanel .frow').nth(2).locator('.fdir').textContent();
  ok(fDir && /\d/.test(fDir), 'inbox 行也带时间戳', fDir);
  ok(FILES.length === 1 && FILES[0].req.includes('session=sess-8f31c2a9'),
    '列表请求带会话上下文', JSON.stringify(FILES));
  // 真下载 E2E（2026-11-20）：点一行必须真的拿到文件，而且文件名来自服务端
  // Content-Disposition——「下载下来是 file.txt」就是这么反复出现的。
  const [dl] = await Promise.all([
    page.waitForEvent('download', { timeout: 8000 }),
    page.locator('#chatFilePanel .frow').first().click(),
  ]);
  ok(dl.suggestedFilename() === 'AgentRMC-Setup.exe',
    '下载文件名来自服务端（不是 file.txt）',
    dl.suggestedFilename());
  const dlPath = await dl.path();
  ok(dlPath && fs.readFileSync(dlPath).toString() === 'DOWNLOAD', '下载字节完整');
  // 项目外绝对路径：链接必须走 /m/file（以前漏了 abs 分支，拼成 /m/files 列表
  // 路由 → 404 → 页面只能报「文件不在」，而文件其实就在桌面上）。
  const absUrl = await page.evaluate(() =>
    fpUrl(null, '', 'C:/Users/PC/Desktop/LiquidDesk-1.4.7-B站封面-4x3.jpg'));
  ok(absUrl.startsWith('/m/file?') && absUrl.includes('scope=abs'),
    'abs 链接走下载路由（不是列表路由）', absUrl);
  const [dlAbs] = await Promise.all([
    page.waitForEvent('download', { timeout: 8000 }),
    page.evaluate((u) => saveFile(u), absUrl),
  ]);
  ok(dlAbs.suggestedFilename() === 'LiquidDesk-1.4.7-B站封面-4x3.jpg',
    'abs 下载也走同一出口（真实文件名）', dlAbs.suggestedFilename());
  // 失效链接兜底（2026-11-21）：原路径 404 但同目录有同名文件时，服务端
  // resolve 出真文件继续下，页面提示一下，不再直接说「取不到」。
  const [dlResolve] = await Promise.all([
    page.waitForEvent('download', { timeout: 8000 }),
    page.evaluate(() => saveFile(fpUrl('renamed.png'))),
  ]);
  ok(dlResolve.suggestedFilename() === 'a.txt', '失效链接走 resolve 兜底也能下',
    dlResolve.suggestedFilename());
  const resolveReqs = FILES.filter((x) => x.resolve);
  ok(resolveReqs.length >= 2 &&
     resolveReqs.every((x) => x.resolve.includes('name=renamed.png')),
    'resolve 请求带原文件名', JSON.stringify(resolveReqs));
  // 彻底没有的文件：两级都 404 → 页面提示，不许再触发一次空下载。
  let ghostDownload = false;
  page.once('download', () => { ghostDownload = true; });
  await page.locator('#chatFilePanel .frow', { hasText: 'missing.txt' }).click();
  await page.waitForTimeout(600);
  ok(!ghostDownload, '文件不存在时不触发下载（不会落成 file.txt）');
  ok((await page.textContent('#toast')).includes('取不到这个文件'),
    '文件不存在时页面说清楚', await page.textContent('#toast'));
  await page.click('#chatFileClose');
  ok(await page.locator('#chatFilePanel').evaluate((el) => el.hidden), '× 能关掉文件面板');

  // —— 下载进度（2026-12-13）——
  // 页面自己下的文件（≤256MB）按字节报进度：一行浮层 + 细进度条 + 取消，一次
  // 只下一个、其余排队。以前是「4 路各下完一整段才 toast 一次」，只有
  // 0/25/50/75 四个台阶。下面按分支各走一遍：单连接 / 探活 / 并行 / 不支持
  // Range / 交给浏览器 / 中途断流 / GET 才 404 / 取消 / 排队 / 层级。
  const shaOf = (buf) => crypto.createHash('sha1').update(buf).digest('hex');
  const slowUrl = (extra) => page.evaluate((x) => fpUrl('slow.bin') + x, extra || '');
  const hudState = () => page.evaluate(() => {
    const hud = document.getElementById('dlHud'), bar = document.getElementById('dlBar');
    const stem = document.querySelector('#dlName i');
    return {
      hidden: hud.hidden, on: hud.classList.contains('on'),
      phase: DL.cur ? DL.cur.phase : '', busy: !!DL.cur, queued: DL.q.length,
      name: document.getElementById('dlName').textContent,
      stem: stem ? stem.textContent : document.getElementById('dlName').textContent,
      tail: stem ? stem.nextSibling.nodeValue : '',
      stat: document.getElementById('dlStat').textContent,
      value: bar.value, hasValue: bar.hasAttribute('value'),
      cancel: !document.getElementById('dlCancel').hidden,
      say: document.getElementById('dlSay').textContent,
      toast: document.getElementById('toast').textContent,
      dling: document.body.classList.contains('dling'),
    };
  });
  const pctOf = (s) => { const m = /^(\d+)%/.exec(s.stat || ''); return m ? +m[1] : NaN; };
  // 浮层 150ms 才重画一次，采样比它密：只要求不回退 + 台阶够多（旧版只有
  // 0/25/50/75 四个值）。
  const climbs = (arr) => arr.every((p, i) => i === 0 || p >= arr[i - 1]);
  const until = async (pred, ms = 8000) => {
    const t0 = Date.now(); let s = await hudState();
    while (!pred(s) && Date.now() - t0 < ms) { await page.waitForTimeout(30); s = await hudState(); }
    return s;
  };
  // 从头采到收尾：浮层每亮一帧记一次，用来验「进度连续上涨」。
  const watch = async (ms = 15000) => {
    const out = []; const t0 = Date.now();
    for (;;) {
      const s = await hudState(); out.push(s);
      if (out.length > 3 && !s.busy && s.hidden) break;
      if (Date.now() - t0 > ms) break;
      await page.waitForTimeout(40);
    }
    return out;
  };
  const gets = () => DLREQ.filter((r) => r.method === 'GET');
  const idle = (s) => !s.busy && s.hidden && !s.dling;

  // a) 小文件单连接：进度按字节连续报，速度 / 剩余时间都在，下完落盘的
  //    名字取服务端给的，字节完整。
  {
    dlFixReset({ size: 2400 * 1024, chunk: 100 * 1024, every: 120 });   // 24 片 ≈ 2.9s
    const dlP = page.waitForEvent('download', { timeout: 15000 });
    await page.evaluate((u) => saveFile(u), await slowUrl());
    const all = await watch();
    const live = all.filter((s) => s.on && s.phase === 'get');
    const ps = live.map(pctOf).filter((p) => !isNaN(p));
    ok(live.length >= 5, '下载期间浮层一直亮着（不是完成时才闪一下）', live.length);
    ok(new Set(ps).size >= 8 && climbs(ps), '进度按字节连续上涨（不是 25 的台阶）', ps.join(','));
    ok(ps[0] < 40 && Math.max(...ps) < 100, '进度从低位开始报、没下完不显示 100%', ps.join(','));
    ok(live.some((s) => /[MK]B\/s/.test(s.stat)), '浮层报速度', live.map((s) => s.stat).join(' | '));
    ok(live.some((s) => /剩余 \d+ 秒/.test(s.stat)), '浮层报剩余时间', live.map((s) => s.stat).join(' | '));
    const s0 = live[0];
    ok(s0.name === '慢速成片-r03.mp4' && s0.stem === '慢速成片-r03' && s0.tail === '.mp4',
      '文件名用服务端给的，扩展名留在行尾不参与省略', JSON.stringify([s0.name, s0.stem, s0.tail]));
    ok(s0.hasValue && s0.cancel, '下载中进度条是定长态、「取消」可点', JSON.stringify(s0));
    ok(live.some((s) => s.value > live[0].value), '进度条的值跟着涨', live.map((s) => s.value).join(','));
    const dl = await dlP;
    ok(gets().length === 1 && gets()[0].range === '' && gets()[0].status === 200,
      '小文件走单连接、不带 Range', JSON.stringify(gets()));
    ok(dl.suggestedFilename() === '慢速成片-r03.mp4',
      '落盘文件名来自服务端（Blob 下载也不丢名字）', dl.suggestedFilename());
    const p = await dl.path();
    ok(p && shaOf(fs.readFileSync(p)) === DLSHA, '下载字节完整');
    ok(all.some((s) => s.phase === 'done' && s.stat.includes('已保存到手机')),
      '下完浮层停在「已保存到手机」', all.map((s) => s.stat).join(' | '));
    const last = all[all.length - 1];
    ok(idle(last), '收尾后浮层收起', JSON.stringify(last));
    ok(last.say === '慢速成片-r03.mp4 已保存到手机', '读屏播报位报「已保存」', last.say);
  }

  // b) 探活慢：浮层先亮「正在连接电脑…」，进度条是不定长态，这时就能取消。
  {
    dlFixReset({ size: 300 * 1024, chunk: 100 * 1024, every: 100, headMs: 800 });
    const dlP = page.waitForEvent('download', { timeout: 15000 });
    await page.evaluate((u) => saveFile(u), await slowUrl());
    const s = await until((x) => x.on, 3000);
    ok(s.on && s.phase === 'probe' && s.stat === '正在连接电脑…',
      '探活超过 250ms 就亮浮层说「正在连接电脑…」', JSON.stringify([s.phase, s.stat]));
    ok(!s.hasValue && s.cancel, '探活中进度条是不定长态、能取消', JSON.stringify(s));
    const indet = await page.evaluate(() =>
      getComputedStyle(document.getElementById('dlBar')).getPropertyValue('--dl-anim').trim());
    ok(indet === 'dl-indet 1.4s linear infinite', '不定长态有滑动段动画（关掉的话 Chromium 里填充宽度归零）', indet);
    const dl = await dlP;
    const q = await dl.path();
    ok(q && shaOf(fs.readFileSync(q)) === DLSHA, '探活慢的文件照样下完整');
    ok(idle(await until(idle, 5000)), '探活慢：收尾后浮层收起');
    // 减弱动效：滑动段只放慢、不关。
    await page.emulateMedia({ reducedMotion: 'reduce' });
    dlFixReset({ size: 200 * 1024, chunk: 100 * 1024, every: 100, headMs: 600 });
    const dlP2 = page.waitForEvent('download', { timeout: 15000 });
    await page.evaluate((u) => saveFile(u), await slowUrl());
    await until((x) => x.on, 3000);   // 不定长态要等浮层画过才成立
    const slow = await page.evaluate(() =>
      getComputedStyle(document.getElementById('dlBar')).getPropertyValue('--dl-anim').trim());
    ok(slow === 'dl-indet 9s linear infinite', '系统开了「减弱动效」：滑动段放慢而不是关掉', slow);
    await dlP2;
    await until(idle, 5000);
    await page.emulateMedia({ reducedMotion: 'no-preference' });
  }

  // c) 大文件 4 路并行：四段 Range 刚好铺满整个文件，进度仍按字节连续报。
  const BIG = 36 * 1024 * 1024, QUARTER = BIG / 4;
  {
    dlFixReset({ size: BIG, chunk: 1024 * 1024, every: 100 });   // 每段 9 片 ≈ 0.9s
    const dlP = page.waitForEvent('download', { timeout: 15000 });
    await page.evaluate((u) => saveFile(u), await slowUrl());
    const all = await watch();
    const dl = await dlP;
    const g = gets();
    const want = [0, 1, 2, 3].map((i) => 'bytes=' + i * QUARTER + '-' + (i * QUARTER + QUARTER - 1));
    ok(g.length === 4 && g.every((r) => r.status === 206 && r.done),
      '4 路并行：4 条 206 的 Range 请求', JSON.stringify(g.map((r) => [r.range, r.status, r.done])));
    ok(g.map((r) => r.range).sort().join() === want.sort().join(),
      '四段刚好铺满整个文件、互不重叠', g.map((r) => r.range).join(' '));
    const ps = all.filter((s) => s.on && s.phase === 'get').map(pctOf).filter((v) => !isNaN(v));
    ok(new Set(ps).size >= 4 && climbs(ps), '并行时进度也按字节连续上涨', ps.join(','));
    const p = await dl.path();
    ok(p && shaOf(fs.readFileSync(p)) === DLSHA, '并行拼出来的字节完整、顺序正确');
    ok(idle(await until(idle, 5000)), '并行：收尾后浮层收起');
  }

  // d) 服务端不宣传 Range（zip 包壳的 .exe 就是这样）→ 单连接、不带 Range。
  {
    dlFixReset({ size: BIG, chunk: 3 * 1024 * 1024, every: 120, ranges: false });
    const dlP = page.waitForEvent('download', { timeout: 15000 });
    await page.evaluate((u) => saveFile(u), await slowUrl());
    const all = await watch();
    const dl = await dlP;
    const g = gets();
    ok(g.length === 1 && g[0].range === '' && g[0].status === 200 && g[0].done,
      '不宣传 Range 就走单连接（不再拼出错位的文件）', JSON.stringify(g));
    const ps = all.filter((s) => s.on && s.phase === 'get').map(pctOf).filter((v) => !isNaN(v));
    ok(new Set(ps).size >= 3 && climbs(ps), '单连接的大文件进度照样按字节报', ps.join(','));
    const p = await dl.path();
    ok(p && shaOf(fs.readFileSync(p)) === DLSHA, '单连接大文件字节完整');
    ok(idle(await until(idle, 5000)), '单连接大文件：收尾后浮层收起');
  }

  // e) 超过 256MB：交给浏览器下载，浮层说明一句，页面不自己下。
  {
    dlFixReset({ size: 500 * 1024, huge: 300 * 1024 * 1024 });
    const dlP = page.waitForEvent('download', { timeout: 15000 });
    await page.evaluate((u) => saveFile(u), await slowUrl());
    const all = await watch();
    await dlP;
    ok(all.some((s) => s.on && s.stat.includes('文件较大，已交给浏览器下载')),
      '超过 256MB：浮层说明「已交给浏览器下载」', all.map((s) => s.stat).join(' | '));
    ok(all.some((s) => s.on && !s.cancel), '交给浏览器后就没有「取消」了（页面掐不断浏览器的下载）');
    ok(gets().length === 1 && gets()[0].range === '', '页面不自己发 Range 请求', JSON.stringify(gets()));
    ok(idle(await until(idle, 6000)), '交给浏览器：提示完浮层收起');
  }

  // f) 并行中途断流：不让用户白等，改用浏览器重下一次；其余几路要掐掉。
  {
    dlFixReset({ size: BIG, chunk: 1024 * 1024, every: 100, cutAt: 3 });
    const dlP = page.waitForEvent('download', { timeout: 15000 });
    await page.evaluate((u) => saveFile(u), await slowUrl());
    const all = await watch();
    const dl = await dlP;
    ok(all.some((s) => s.on && s.stat.includes('没下成，已改用浏览器下载')),
      '并行中途断流：浮层说明「已改用浏览器下载」', all.map((s) => s.stat).join(' | '));
    const ranged = gets().filter((r) => r.range);
    ok(ranged.length === 4 && ranged.some((r) => r.cut) && ranged.some((r) => r.aborted),
      '断的那一路之外，其余几路被页面掐掉（服务端看到客户端断开）',
      JSON.stringify(ranged.map((r) => [r.range, r.cut, r.aborted, r.done])));
    const plain = gets().filter((r) => !r.range);
    const p = await dl.path();   // download 事件在开始时就发，path() 才等下完
    ok(plain.length === 1 && plain[0].done, '退路是浏览器的一次整包下载', JSON.stringify(plain));
    ok(p && shaOf(fs.readFileSync(p)) === DLSHA, '退回浏览器后下载的字节完整');
    ok(idle(await until(idle, 6000)), '断流退路：收尾后浮层收起');
  }

  // g) 探活时还在、真下的时候没了（GET 404）：不触发下载，也不去让浏览器
  //    再下一次——那会把 404 存成 file.txt（下载契约的老坑）。
  {
    dlFixReset({ size: 300 * 1024, get: 404 });
    let leaked = false;
    page.once('download', () => { leaked = true; });
    await page.evaluate((u) => saveFile(u), await slowUrl());
    const all = await watch(6000);
    await page.waitForTimeout(500);
    ok(!leaked, 'GET 才 404：不触发下载（不会落成 file.txt）');
    ok(all.some((s) => s.toast.includes('取不到这个文件')), 'GET 才 404：页面说「取不到这个文件」',
      all.map((s) => s.toast).join(' | '));
    ok(gets().length === 1, 'GET 才 404：不退回浏览器再下一次', gets().length);
  }

  // h) 取消：连接真的掐断、不落盘；浮层亮着时提示让到它上方。
  {
    dlFixReset({ size: 5 * 1024 * 1024, chunk: 100 * 1024, every: 100 });   // ≈ 5s
    let leaked = false;
    page.once('download', () => { leaked = true; });
    await page.evaluate((u) => saveFile(u), await slowUrl());
    const s = await until((x) => x.on && pctOf(x) >= 8, 6000);
    ok(s.on && pctOf(s) >= 8 && pctOf(s) < 90, '取消前浮层已经在报进度', s.stat);
    const geo = await page.evaluate(() => {
      const t = document.getElementById('toast').getBoundingClientRect();
      const h = document.getElementById('dlHud').getBoundingClientRect();
      const c = document.getElementById('dlCancel').getBoundingClientRect();
      return { toastBottom: t.bottom, hudTop: h.top, hudH: h.height, cw: c.width, ch: c.height };
    });
    ok(geo.toastBottom <= geo.hudTop + 0.5, '浮层亮着时提示让到浮层上方、不压文件名', JSON.stringify(geo));
    ok(geo.cw >= 44 && geo.ch >= 32, '「取消」触控尺寸够（≥44×32）', JSON.stringify(geo));
    await page.evaluate(() => toast('下载中也能看到这条提示', 2500));
    const t2 = await page.evaluate(() => {
      const r = document.getElementById('toast').getBoundingClientRect();
      const h = document.getElementById('dlHud').getBoundingClientRect();
      return { bottom: r.bottom, hudTop: h.top, on: document.getElementById('toast').classList.contains('on') };
    });
    ok(t2.on && t2.bottom <= t2.hudTop + 0.5, '下载中弹的提示落在浮层上方', JSON.stringify(t2));
    await page.click('#dlCancel');
    ok(idle(await until(idle, 3000)), '点「取消」后浮层收起');
    await page.waitForTimeout(800);
    ok(!leaked, '取消后不再落盘');
    ok((await hudState()).toast === '已取消下载', '取消有提示', (await hudState()).toast);
    ok(gets().length === 1 && gets()[0].aborted && !gets()[0].done,
      '取消真的把连接掐了（服务端看到客户端断开）', JSON.stringify(gets()));
  }

  // i) 排队：一次只下一个，浮层仍显示前一个并标出后面还排着几个；同一个
  //    文件重复点不排两次队；取消后焦点还给触发的文件行。
  {
    dlFixReset({ size: 1200 * 1024, chunk: 100 * 1024, every: 120 });   // 每个 ≈ 1.4s
    const urlA = await slowUrl(), urlB = await slowUrl('&n=2');
    const dls = [];
    const onDl = (d) => dls.push(d);
    page.on('download', onDl);
    // 用一个真的 <a> 当触发元素：取消 / 下完后焦点要还给它。
    await page.evaluate((u) => {
      const a = document.createElement('a'); a.id = 'probeA'; a.href = '/#';
      document.body.append(a); saveFile(u, a);
    }, urlA);
    const a1 = await until((x) => x.on && x.phase === 'get', 4000);
    await page.evaluate((u) => saveFile(u), urlB);
    const q1 = await until((x) => x.queued === 1, 2000);
    ok(q1.queued === 1 && q1.busy && q1.name === '慢速成片-r03.mp4',
      '同时点两个：后点的排队，浮层仍显示前一个', JSON.stringify(q1));
    ok(q1.stat.includes('还有 1 个'), '浮层标出后面还排着几个', q1.stat);
    ok(q1.toast.includes('已排队，前面还有 1 个'), '排队有提示', q1.toast);
    await page.evaluate((u) => saveFile(u), urlA);
    const q2 = await hudState();
    ok(q2.queued === 1, '同一个文件重复点不排两次队', q2.queued);
    ok(q2.toast.includes('已经在下载了'), '重复点有提示', q2.toast);
    ok(idle(await until(idle, 20000)), '排队的两个都下完后浮层收起');
    page.off('download', onDl);
    ok(dls.length === 2, '排队时两份都落盘了', dls.length);
    ok(DLREQ.map((r) => r.method).join() === 'HEAD,GET,HEAD,GET',
      '前一个下完才开始下一个（不抢带宽）', DLREQ.map((r) => r.method).join());
    // 取消后焦点还给触发下载的那个文件行。
    dlFixReset({ size: 5 * 1024 * 1024, chunk: 100 * 1024, every: 100 });
    await page.evaluate((u) => {
      const a = document.getElementById('probeA'); saveFile(u, a);
    }, await slowUrl('&n=3'));
    await until((x) => x.on && x.phase === 'get', 4000);
    await page.click('#dlCancel');
    // 取消是异步收尾的（掐连接 → finally → dlHide）：等浮层收起再量焦点。
    ok(idle(await until(idle, 3000)), '排队用例里的取消也把浮层收起');
    const focus = await page.evaluate(() => document.activeElement && document.activeElement.id);
    ok(focus === 'probeA', '取消后焦点还给触发下载的那个文件行', focus);
  }

  // j) 层级：提示和下载浮层都要压在图片查看器上面——以前从浮层里点「保存到
  //    手机」，文件已删时那句 toast 被黑底整个盖住，等于没报。
  {
    // toast 平时是 pointer-events:none，elementFromPoint 会穿过它：量层级时临时打开。
    const toastOnTop = (z) => page.evaluate((zz) => {
      const t = document.getElementById('toast');
      t.style.zIndex = zz; t.style.pointerEvents = 'auto';
      const r = t.getBoundingClientRect();
      const hit = document.elementFromPoint(r.left + r.width / 2, r.top + r.height / 2);
      t.style.zIndex = ''; t.style.pointerEvents = '';
      return !!hit && (t === hit || t.contains(hit));
    }, z);
    const hitTop = (sel) => page.evaluate((s) => {
      const el = document.querySelector(s), r = el.getBoundingClientRect();
      const hit = document.elementFromPoint(r.left + r.width / 2, r.top + r.height / 2);
      return !!hit && (el === hit || el.contains(hit));
    }, sel);
    await page.locator('.bubatt.img').first().click();
    await page.waitForSelector('#imgView:not([hidden])');
    await page.evaluate(() => toast('查看器里的提示', 3000));
    ok(await toastOnTop(''), '提示压在图片查看器上面');
    // 对照：层级临时改回旧值就必须被盖住——证明上面那条断言真的在管这件事。
    ok(!(await toastOnTop('20')), '对照：提示层级改回 20 就被查看器盖住');
    // 浮层里的「保存到手机」下的正是查看器那张图：把它的地址换成慢速夹具。
    dlFixReset({ size: 5 * 1024 * 1024, chunk: 100 * 1024, every: 100 });
    await page.evaluate((u) => { ivUrl = u; }, await slowUrl());
    await page.click('#ivSave');
    const s = await until((x) => x.on && x.phase === 'get', 4000);
    ok(s.on && await hitTop('#dlHud'), '下载浮层压在图片查看器上面（浮层里保存也看得见进度）');
    await page.click('#dlCancel');
    await until(idle, 3000);
    await page.click('#ivClose');
    ok(await page.locator('#imgView').evaluate((el) => el.hidden), '关闭后浮层隐藏');
    DLFIX.on = false;
  }

  // 无障碍骨架：进度条挂到文件名上、取消有可读名字、播报位是 polite 的 status。
  {
    const a11y = await page.evaluate(() => ({
      labelled: document.getElementById('dlBar').getAttribute('aria-labelledby'),
      cancel: document.getElementById('dlCancel').getAttribute('aria-label'),
      live: document.getElementById('dlSay').getAttribute('role'),
      hiddenFocusable: (() => {
        document.getElementById('dlHud').hidden = true;
        const bad = document.querySelectorAll('#dlHud button, #dlHud a, #dlHud [tabindex]').length > 0 &&
          [...document.querySelectorAll('#dlHud button')].some((b) => b.offsetParent !== null);
        return bad;
      })(),
    }));
    ok(a11y.labelled === 'dlName', '进度条用文件名做可读名字', a11y.labelled);
    ok(a11y.cancel === '取消下载', '「取消」有可读名字（带上下文）', a11y.cancel);
    ok(a11y.live === 'status', '下载结果走 polite 播报位', a11y.live);
    ok(!a11y.hiddenFocusable, '浮层收起时「取消」不可聚焦');
  }

  // 展形箭头居中（用户 2026-11-19 报「⌄ 太靠下」）：量 caret 与模型名的中心偏差。
  const caretGeo = await page.evaluate(() => {
    const chip = document.querySelector('#chatModelChip');
    if (!chip || chip.hidden) return null;
    const svg = chip.querySelector('.caret svg');
    const k = svg && svg.getBoundingClientRect();
    const label = chip.querySelector('b').getBoundingClientRect();
    return { hasSvg: !!svg, text: chip.querySelector('.caret').textContent.trim(),
      caretMid: k ? k.top + k.height / 2 : null, labelMid: label.top + label.height / 2 };
  });
  ok(caretGeo && caretGeo.hasSvg && caretGeo.text === '',
    '手机页 caret 是 SVG、没留「⌄」字符', JSON.stringify(caretGeo));
  if (caretGeo && caretGeo.caretMid !== null) {
    ok(Math.abs(caretGeo.caretMid - caretGeo.labelMid) <= 2,
      '手机页箭头与模型名垂直居中', { c: caretGeo.caretMid, l: caretGeo.labelMid });
  }

  // —— 换模型按宿主分流（2026-11-21 DSH 通道）：手机页与桌面同一套口径 ——
  // DSH 读 dshModels、档位来自所选模型的 details（不套固定五档）、选中后多一颗
  // 「设为这条会话的模型」提交键；ZCode / OpenSquilla 的目录与行为不许被串。
  const mpDsh = await page.evaluate(() => {
    const savedState = STATE, savedExe = chatExe;
    STATE = { ...STATE, dispatch: { ...(STATE.dispatch || {}), models: [
        { providerId: 'prov-1', name: 'TestOne', models: ['m1'] }],
      osqModels: [{ providerId: 'tokenrhythm', name: 'tokenrhythm', models: ['glm-5.1'] }],
      dshModels: [{ providerId: 'tr', name: '基元律动', models: ['glm-5.3-flash'],
        details: { 'glm-5.3-flash': { name: 'GLM 5.3 Flash',
          efforts: [{ id: 'off', name: 'off' }, { id: 'high', name: 'high' }],
          defaultEffort: 'high' } } }] } };
    const out = {};
    chatExe = 'DeepSeek Harness.exe';
    out.switchable = mpSwitchable();
    out.list = mpListFor().map((p) => p.providerId);
    out.sessionLevel = mpSessionLevel();
    mpResetState(); mpOpen = true; mpLevel = 'providers';
    mpRenderPanel();
    const footDsh = document.querySelector('#chatMpFoot').textContent;
    out.foot = footDsh;
    mpProvider = mpListFor()[0]; mpLevel = 'models'; mpRenderPanel();
    const rows = document.querySelectorAll('#chatMpList .mprow');
    out.rowText = rows.length ? rows[rows.length - 1].querySelector('.mpname').textContent : '';
    out.commitBeforePick = !document.querySelector('#chatMpCommit').hidden;
    if (rows.length) rows[rows.length - 1].onclick();
    out.thoughts = mpThoughts();
    out.levelDefault = mpSel && mpSel.level;
    out.commitAfterPick = !document.querySelector('#chatMpCommit').hidden;
    out.chipTexts = [...document.querySelectorAll('#chatMpChips .mpchip')].map((b) => b.textContent);
    // 点「设为这条会话的模型」：应发 switchModel（DSH 会话级 + 档位）。
    const savedSession = chatSession;
    chatSession = 'sess-dsh-model';
    const origPostResult = postResult;
    let commitMsg = null;
    postResult = (obj) => { commitMsg = obj; return new Promise(() => {}); };
    document.querySelector('#chatMpCommit').onclick();
    out.commitMsg = commitMsg;
    // 点思考强度 chip 也应直接发 switchModel（不再拖滑杆 + 点提交）。
    mpOpen = true; mpLevel = 'models'; mpRenderPanel();
    let chipMsg = null;
    postResult = (obj) => { chipMsg = obj; return new Promise(() => {}); };
    const offChip = [...document.querySelectorAll('#chatMpChips .mpchip')].find((b) => b.textContent === 'off');
    if (offChip) offChip.onclick();
    out.chipMsg = chipMsg;
    postResult = origPostResult;
    chatSession = savedSession;
    // 换回 ZCode：同一面板不许出提交键，目录也不许串成 DSH 的。
    chatExe = 'ZCode.exe';
    out.zcodeList = mpListFor().map((p) => p.providerId);
    out.zcodeSessionLevel = mpSessionLevel();
    mpResetState(); mpOpen = true; mpLevel = 'models';
    mpProvider = { providerId: 'prov-1', models: ['m1'] };
    mpSel = { providerId: 'prov-1', modelId: 'm1', level: null };
    mpRenderPanel();
    out.zcodeCommit = !document.querySelector('#chatMpCommit').hidden;
    // 还原，别污染后面的用例。
    mpResetState(); mpOpen = false; document.querySelector('#chatModelPanel').hidden = true;
    chatExe = savedExe; STATE = savedState;
    return out;
  });
  ok(mpDsh.switchable && mpDsh.list.join() === 'tr',
    '手机页 DSH 读 dshModels（不与 ZCode / OpenSquilla 串目录）', mpDsh);
  ok(mpDsh.sessionLevel === true, '手机页 DSH 是会话级切换', mpDsh.sessionLevel);
  ok(mpDsh.thoughts.join() === 'off,high',
    '手机页 DSH 档位来自所选模型的 details', mpDsh.thoughts);
  ok(mpDsh.levelDefault === 'high', '手机页选中模型后默认档位取 defaultEffort', mpDsh.levelDefault);
  ok(mpDsh.rowText === 'GLM 5.3 Flash', '手机页模型行显示 details.name', mpDsh.rowText);
  ok(!mpDsh.commitBeforePick && mpDsh.commitAfterPick,
    '手机页提交键只在选中模型后出现', mpDsh);
  ok(mpDsh.commitMsg && mpDsh.commitMsg.cmd === 'switchModel' &&
     mpDsh.commitMsg.exe === 'DeepSeek Harness.exe' &&
     mpDsh.commitMsg.session === 'sess-dsh-model' &&
     mpDsh.commitMsg.providerId === 'tr' &&
     mpDsh.commitMsg.modelId === 'glm-5.3-flash' &&
     mpDsh.commitMsg.level === 'high',
    '手机页提交换模型发 switchModel（会话+模型+档位）', mpDsh.commitMsg);
  ok(mpDsh.chipTexts.includes('默认') && mpDsh.chipTexts.includes('off') && mpDsh.chipTexts.includes('high'),
    '手机页思考强度用 chips 一键选择（不再用滑杆）', mpDsh.chipTexts);
  ok(mpDsh.chipMsg && mpDsh.chipMsg.cmd === 'switchModel' && mpDsh.chipMsg.level === 'off',
    '手机页点思考强度 chip 直接发 switchModel', mpDsh.chipMsg);
  ok(mpDsh.zcodeList.join() === 'prov-1' && mpDsh.zcodeSessionLevel === false
    && mpDsh.zcodeCommit === false,
    '手机页 ZCode 不串 DSH 目录、也不出提交键', mpDsh);

  // 系统返回键 / 侧边手势在网页里就是 history.back()：必须回到上一级（列表），
  // 而不是把整个页面退掉回浏览器主页（2026-11-19 用户反馈）。
  ok(await page.evaluate(() => history.state && history.state.v === 'chat'),
    '进入会话时压了视图栈');
  // 输入框草稿（文本 + 附件）：退出会话再进来都还在（按会话存 localStorage），
  // 发送成功才清；刷新页面/重进也能恢复。用户 2027-01-02 报退出会话就没了。
  await page.fill('#chatText', '退出再回来草稿还在');
  await page.setInputFiles('#chatFile', [
    { name: 'draft-keep.txt', mimeType: 'text/plain', buffer: Buffer.from('draft') }]);
  await page.waitForFunction(() => ATTS[''] && ATTS[''].length === 1);
  ok(await page.locator('#chatAtts .catt').count() === 1, '草稿态附件已挂上');
  await page.evaluate(() => history.back());
  await page.waitForTimeout(400);
  ok(await page.locator('#pchat').evaluate((el) => el.hidden),
    '系统返回回到上一级（列表）');
  await page.locator('#sessList .sescard', { hasText: '手机页多选' }).click();
  await page.waitForSelector('#pchat:not([hidden]) .chatlist .bub');
  await page.waitForFunction(() => chatMeta && chatMeta.sessionTitle);
  ok((await page.inputValue('#chatText')) === '退出再回来草稿还在', '退出会话再进：输入框文本保留');
  ok(await page.locator('#chatAtts .catt').count() === 1 &&
     (await page.locator('#chatAtts').textContent()).includes('draft-keep.txt'),
     '退出会话再进：附件状态保留');
  const storedDraft = await page.evaluate(() => {
    const all = JSON.parse(localStorage.getItem(['armc', 'chat', 'drafts', 'v1'].join('_')) || '{}');
    return Object.values(all).find((d) => (d.text || '').includes('退出再回来草稿还在')) || null;
  });
  ok(!!storedDraft && storedDraft.atts && storedDraft.atts.length === 1 && storedDraft.atts[0].path,
     '草稿落 localStorage（文本 + 附件路径）', JSON.stringify(storedDraft && storedDraft.atts));
  // 清掉草稿，别影响后面的断言；清空后存盘也应同步删掉。
  await page.fill('#chatText', '');
  await page.locator('#chatAtts .catt .x').click();
  await page.waitForTimeout(320);
  ok(!(await page.evaluate(() => {
    const all = JSON.parse(localStorage.getItem(['armc', 'chat', 'drafts', 'v1'].join('_')) || '{}');
    return Object.values(all).some((d) => (d.text || '').includes('退出再回来草稿还在'));
  })), '清空输入与附件后草稿也删掉');
  await page.evaluate(() => history.back());
  await page.waitForTimeout(400);

  await page.locator('#agentChips .ag-item').nth(1).click();
  await page.waitForTimeout(120);
  ok(await page.locator('#sessList .sescard.readonly').count() === 1, '不支持派发的 Agent 标为只读');
  await page.locator('#sessList .sescard').nth(0).click();
  await page.waitForSelector('#pchat:not([hidden])');
  ok(await page.isDisabled('#chatText'), '只读会话禁用派发输入');
  ok((await page.textContent('#chatNotice')).includes('只读'), '只读会话给出说明');
  await page.click('#chatBack');

  // 美术主题（card.bg 半透明）下面板必须实心，同桌面那条断言。
  const pcheck = await page.evaluate(() => {
    applyTheme({ 'card.bg': 'rgba(8,12,20,55)', 'card.bg2': 'rgba(10,15,24,48)', text: '#171e2a' });
    return getComputedStyle(document.documentElement).getPropertyValue('--panel').trim();
  });
  ok(/^rgb\(\s*\d+,\s*\d+,\s*\d+\s*\)$/.test(pcheck), '半透明主题下 --panel 合成成实色', pcheck);

  // 十六进制卡片色要按字节读通道。以前下标写成了字符位置：#171d26 → 23,113,29，
  // dark 主题的上浮面板（含下载进度浮层）整块发绿（2026-12-13 在 dark 截图里撞见）。
  const hexPanel = await page.evaluate(() => {
    applyTheme({ 'card.bg': '#171d26', 'card.bg2': '#1d2530', text: '#eef2f7' });
    return {
      six: rgbaOf('#171d26'), three: rgbaOf('#abc'), eight: rgbaOf('#11223344'),
      panel: getComputedStyle(document.documentElement).getPropertyValue('--panel').trim(),
    };
  });
  ok(hexPanel.six.join() === '23,29,38,1' && hexPanel.three.join() === '170,187,204,1' &&
     hexPanel.eight.join() === '17,34,51,' + (0x44 / 255),
    'rgbaOf 按字节读十六进制通道（3 / 6 / 8 位）', JSON.stringify(hexPanel));
  ok(hexPanel.panel === 'rgb(23,29,38)', 'dark 主题（十六进制卡片色）的面板是深蓝灰、不发绿',
    hexPanel.panel);

  // —— 原生 select 展开层主题探针（手机页当前没有 select，注入同规则样例
  //    验证全局 select/option 样式 + color-scheme 在浅/深/美术主题下都正确） ——
  {
    const selInfo = await page.evaluate((themes) => {
      const sel = document.createElement('select');
      sel.id = '_probeSel';
      ['跟随前台', 'Qoder', 'ZCode'].forEach((t) => {
        const o = document.createElement('option'); o.textContent = t; sel.append(o);
      });
      const row = document.createElement('div');
      row.style.cssText = 'display:flex;align-items:center;gap:8px';
      const probeBtn = document.createElement('button');
      probeBtn.className = 'btn'; probeBtn.textContent = '对照按钮';
      row.append(sel, probeBtn);
      document.body.append(row);
      const parse = (s) => {
        const m = /rgba?\(([^)]+)\)/.exec(String(s || ''));
        if (!m) return null;
        const p = m[1].split(',').map((x) => Number(x.trim()));
        return { r: p[0], g: p[1], b: p[2], a: p.length > 3 ? p[3] : 1 };
      };
      const ch = (v) => { v /= 255; return v <= 0.03928 ? v / 12.92 : Math.pow((v + 0.055) / 1.055, 2.4); };
      const rel = (c) => 0.2126 * ch(c.r) + 0.7152 * ch(c.g) + 0.0722 * ch(c.b);
      const contrast = (a, b) => {
        const l1 = rel(a), l2 = rel(b), hi = Math.max(l1, l2), lo = Math.min(l1, l2);
        return (hi + 0.05) / (lo + 0.05);
      };
      const out = {};
      for (const k of Object.keys(themes)) {
        applyTheme(themes[k]);
        const o = sel.options[0], cs = getComputedStyle(o);
        const rs = getComputedStyle(document.documentElement);
        const bg = parse(cs.backgroundColor), fg = parse(cs.color);
        out[k] = {
          bg: cs.backgroundColor, color: cs.color, colorScheme: rs.colorScheme,
          contrast: bg && fg ? contrast(bg, fg) : 0,
          lum: bg ? rel(bg) : -1, isSolid: !!(bg && bg.a === 1),
        };
      }
      const sb = sel.getBoundingClientRect(), bb = probeBtn.getBoundingClientRect();
      out.geo = {
        selectH: +sb.height.toFixed(2), btnH: +bb.height.toFixed(2),
        selectTop: +sb.top.toFixed(2), btnTop: +bb.top.toFixed(2),
      };
      row.remove();
      applyTheme(STATE && STATE.theme ? STATE.theme : themes.light);
      return out;
    }, { light: LIGHT, dark: DARK, artDark: ART_DARK, artLight: ART_LIGHT });
    const expect = { light: 'light', dark: 'dark', artDark: 'dark', artLight: 'light' };
    for (const k of Object.keys(expect)) {
      const r = selInfo[k];
      ok(r.colorScheme === expect[k], `手机页 select ${k} color-scheme`, r.colorScheme);
      ok(r.isSolid && r.contrast >= 4.5, `手机页 select ${k} option 实色底+对比度`,
        `${r.bg} / ${r.color} contrast=${r.contrast.toFixed(2)}`);
      ok(expect[k] === 'dark' ? r.lum < 0.12 : r.lum > 0.7,
        `手机页 select ${k} option 底明暗与主题一致`, r.lum.toFixed(3));
    }
    const g = selInfo.geo || {};
    ok(Math.abs(g.selectH - g.btnH) < 0.6 && Math.abs(g.selectTop - g.btnTop) <= 1,
      '手机页 select 与同行 .btn 同高齐平', JSON.stringify(g));
  }

  // —— 设备标识与重复配对：localStorage 生成/发送 deviceId、重复扫码不新增、
  //    同 deviceId 重配复用、不同手机（同 IP 同 UA 同名）按各自 deviceId 分开 ——
  {
    const base = 'http://127.0.0.1:4600/m/?theme=light';
    const mk = () => browser.newContext({
      viewport: { width: 390, height: 844 }, deviceScaleFactor: 2,
      isMobile: true, hasTouch: true,
      userAgent: 'Mozilla/5.0 (Linux; Android 14; Pixel 8) AppleWebKit/537.36 Mobile Safari/537.36'
    });
    PAIR.on = true; PAIR.code = '测试配对码';
    PAIR.devices = []; PAIR.next = 1; PAIR.calls = 0; PAIR.reqs = [];
    const c1 = await mk();
    const p1 = await c1.newPage();
    p1.on('pageerror', (e) => console.log('[pair pageerror]', e.message));
    await p1.goto(base + '#pair=' + encodeURIComponent(PAIR.code), { waitUntil: 'networkidle' });
    await p1.waitForSelector('#list .card');
    await p1.waitForTimeout(150);
    ok(PAIR.calls === 1, '新设备带配对码打开只配对一次', String(PAIR.calls));
    ok(PAIR.devices.length === 1, '新设备配对生成一条记录', String(PAIR.devices.length));
    ok(!(await p1.evaluate(() => location.hash)), '配对成功后清掉地址栏配对码');
    const did1 = await p1.evaluate(() => localStorage.getItem('armc_did'));
    ok(!!did1 && /^[0-9a-f-]{36}$/i.test(did1), '首次打开在 localStorage 生成 UUID deviceId', did1);
    ok(PAIR.reqs[0] && PAIR.reqs[0].deviceId === did1,
      '配对请求带上了同一 deviceId', JSON.stringify(PAIR.reqs[0]));
    ok(await p1.evaluate(() => document.cookie.includes('armc_did=')),
      '同时落非敏感持久 cookie armc_did 兜底');
    // 已配对 cookie 的浏览器再次带配对码打开（重复扫码 / 刷新带码链接）：不新增。
    await p1.evaluate((c) => { location.hash = 'pair=' + encodeURIComponent(c); }, PAIR.code);
    await p1.reload({ waitUntil: 'networkidle' });
    await p1.waitForSelector('#list .card');
    await p1.waitForTimeout(150);
    ok(PAIR.calls === 1, '已配对 cookie 再带码打开不再 POST /m/pair', String(PAIR.calls));
    ok(PAIR.devices.length === 1, '已配对 cookie 再带码打开不新增条目',
      String(PAIR.devices.length));
    ok(!(await p1.evaluate(() => location.hash)), '已配对打开也会清掉地址栏配对码');
    ok(await p1.evaluate(() => localStorage.getItem('armc_did')) === did1,
      '刷新后 deviceId 保持不变');
    // 同一浏览器手动再配对：复用原记录、只轮换令牌。
    await p1.evaluate((c) => doPair(c), PAIR.code);
    await p1.waitForTimeout(400);
    ok(PAIR.calls === 2 && PAIR.devices.length === 1,
      '同设备重复配对复用原记录不新增',
      `calls=${PAIR.calls} devices=${PAIR.devices.length}`);
    // 清掉 cookie（模拟过期/被清）但 localStorage 还在：凭 deviceId 重配复用原记录。
    await c1.clearCookies();
    await p1.evaluate((c) => { location.hash = 'pair=' + encodeURIComponent(c); }, PAIR.code);
    await p1.reload({ waitUntil: 'networkidle' });
    await p1.waitForSelector('#list .card');
    await p1.waitForTimeout(150);
    ok(PAIR.calls === 3 && PAIR.devices.length === 1,
      '无 cookie 时凭 localStorage deviceId 重配复用不新增',
      `calls=${PAIR.calls} devices=${PAIR.devices.length}`);
    ok(PAIR.reqs[2] && PAIR.reqs[2].deviceId === did1,
      '重配请求继续带同一 deviceId', JSON.stringify(PAIR.reqs[2]));
    // 另一台新手机（独立 context：新 deviceId，同 UA/同名/同 IP）：独立成条不误合并。
    const c2 = await mk();
    const p2 = await c2.newPage();
    await p2.goto(base + '#pair=' + encodeURIComponent(PAIR.code), { waitUntil: 'networkidle' });
    await p2.waitForSelector('#list .card');
    await p2.waitForTimeout(150);
    ok(PAIR.calls === 4 && PAIR.devices.length === 2,
      '不同手机（deviceId 不同）各自独立成条',
      `calls=${PAIR.calls} devices=${PAIR.devices.length}`);
    const did2 = await p2.evaluate(() => localStorage.getItem('armc_did'));
    ok(!!did2 && did2 !== did1 && PAIR.reqs[3] && PAIR.reqs[3].deviceId === did2,
      '第二台手机生成并发送自己的 deviceId', `${did1} vs ${did2}`);
    await c2.close();
    await c1.close();
    PAIR.on = false;
  }
  // —— 新建任务（DSH，2026-12-20）：面板渲染 / 预设 / MCP 开关与测试 / 浏览目录 /
  // 技能勾选 / 提交带目录·预设·模型·/技能名 ——
  {
    // 注入 DSH 目录 + 模型目录（真实环境由插件 POST /task/catalog 推来）。
    const ntTask = DSH_TASK();
    const ntModelCat = [{ providerId: 'tr', name: '基元律动', models: ['glm-5.3-flash'],
      details: { 'glm-5.3-flash': { name: 'GLM 5.3 Flash',
        efforts: [{ id: 'off', name: 'off' }, { id: 'high', name: 'high' }],
        defaultEffort: 'high' } } }];
    await page.evaluate((arg) => {
      STATE = { ...STATE, dispatch: { ...(STATE.dispatch || {}), dshTask: arg.dshTask,
        dshModels: arg.dshModels } };
      ntOpenSheet();
    }, { dshTask: ntTask, dshModels: ntModelCat });
    await page.waitForSelector('#ntSheet:not([hidden])');
    ok(await page.textContent('#ntTitle') === '新建任务', '新建任务面板打开');
    const formRows = await page.locator('#ntBody .shrow').allTextContents();
    ok(formRows.some((t) => t.includes('D:/work/demo')), '目录行默认取第一个工作区', formRows);
    ok(formRows.some((t) => t.includes('通用')), '预设行显示默认预设', formRows);
    ok(formRows.some((t) => t.includes('GLM 5.3 Flash') || t.includes('会话默认')),
      '有 DSH 模型目录时出模型行', formRows);
    ok(formRows.some((t) => t.includes('已开 2 / 共 3') && t.includes('主机级')),
      'MCP 行显示已开数并标明主机级', formRows);

    // 预设：进列表选「创造模式」，回表单看得到。
    await page.locator('#ntBody .shrow', { hasText: '预设' }).click();
    await page.locator('#ntBody .shrow', { hasText: '创造模式' }).click();
    ok((await page.locator('#ntBody .shrow', { hasText: '预设' }).textContent()).includes('创造模式'),
      '预设选中后回表单显示新预设');
    // 模型：进列表选 GLM 5.3 Flash（默认档 high），回表单显示名字与档位。
    await page.locator('#ntBody .shrow', { has: page.locator('.k', { hasText: /^模型$/ }) }).click();
    await page.locator('#ntBody .shrow', { hasText: 'GLM 5.3 Flash' }).click();
    ok((await page.locator('#ntBody .shrow', { has: page.locator('.k', { hasText: /^模型$/ }) }).textContent()).includes('GLM 5.3 Flash'),
      '模型选中后回表单显示模型名');

    // MCP：行状态（已连接/停用/失败）与开关、测试。
    await page.locator('#ntBody .shrow', { hasText: 'MCP' }).click();
    const mcpRows = await page.locator('#ntBody .shrow').allTextContents();
    ok(mcpRows.some((t) => t.includes('github') && t.includes('已连接') && t.includes('12 工具')),
      'MCP 行显示连接状态与工具数', mcpRows);
    ok(mcpRows.some((t) => t.includes('local') && t.includes('已停用')), '停用的 MCP 如实显示');
    ok(mcpRows.some((t) => t.includes('broken') && t.includes('失败') && t.includes('stdio 起不来')),
      '失败的 MCP 带原因', mcpRows);
    // 停用 github
    await page.locator('#ntBody .shrow', { hasText: 'github' }).locator('button', { hasText: '停用' }).click();
    await page.waitForTimeout(300);
    let mcpReq = HOST_TASKS.filter((t) => t.kind === 'mcp').pop();
    ok(mcpReq && mcpReq.action === 'disable' && mcpReq.name === 'github' &&
       mcpReq.exe === 'DeepSeek Harness.exe', '点停用发 hostTask mcp disable', JSON.stringify(mcpReq));
    ok((await page.locator('#ntBody .shrow', { hasText: 'github' }).textContent()).includes('已停用'),
      '停用后行内状态变为停用');
    // 测试连接
    await page.locator('#ntBody .shrow', { hasText: 'github' }).locator('button', { hasText: '测试' }).click();
    await page.waitForTimeout(300);
    mcpReq = HOST_TASKS.filter((t) => t.kind === 'mcp').pop();
    ok(mcpReq && mcpReq.action === 'probe' && mcpReq.name === 'github',
      '点测试发 hostTask mcp probe', JSON.stringify(mcpReq));
    ok((await page.textContent('#toast')).includes('连通') && (await page.textContent('#toast')).includes('42ms'),
      '测试结果在 toast 里报连通与耗时', await page.textContent('#toast'));
    await page.click('#ntBack');

    // 目录浏览：工作区快捷 → 列目录 → 使用这个目录。
    await page.locator('#ntBody .shrow', { has: page.locator('.k', { hasText: /^目录$/ }) }).click();
    ok((await page.locator('#ntBody').textContent()).includes('D:/work/other'),
      '目录页列出工作区快捷项');
    // 盘符随 catalog 第一屏就有，不用先点「浏览本机目录…」才知道有 D 盘。
    const firstDriveChips = await page.locator('#ntBody .shchip').allTextContents();
    ok(firstDriveChips.includes('C:') && firstDriveChips.includes('D:'),
      '工作区那一屏也直接列出 C: / D: 盘符入口', firstDriveChips);
    const chooserText0 = await page.locator('#ntBody').textContent();
    ok(chooserText0.indexOf('磁盘') < chooserText0.indexOf('工作区') &&
       chooserText0.indexOf('工作区') < chooserText0.indexOf('浏览本机目录'),
      '目录首屏按 磁盘 → 工作区 → 浏览本机目录 的层级排');
    const selWs0 = await page.locator('#ntBody .ntwsrow.on').allTextContents();
    ok(selWs0.length === 1 && selWs0[0].includes('D:/work/demo'),
      '工作区列表只高亮当前目录（不再给每一行都打勾）', selWs0);
    const wsChecks = (await page.locator('#ntBody .ntwsrow .fwd').allTextContents()).filter((t) => t.includes('✓'));
    ok(wsChecks.length === 1, '只有当前工作区带 ✓', wsChecks.join(','));
    // 已有工作区 = 一步选中：点工作区行主体直接回表单，不再「先进目录页 → 再点
    // 一次选择这个目录」。想挑子目录走右侧的「浏览 ›」。
    await page.locator('#ntBody .ntwsrow', { hasText: 'D:/work/other' }).locator('.ntwspick').click();
    ok(await page.textContent('#ntTitle') === '新建任务', '点已有工作区：一步回新建任务表单');
    const pickedWs = await page.locator('#ntBody .shrow', { has: page.locator('.k', { hasText: /^目录$/ }) }).textContent();
    ok(pickedWs.includes('D:/work/other'), '点已有工作区直接成为所选目录', pickedWs);
    await page.locator('#ntBody .shrow', { has: page.locator('.k', { hasText: /^目录$/ }) }).click();
    await page.locator('#ntBody .ntwsrow', { hasText: 'D:/work/demo' }).locator('.ntwsgo').click();
    await page.waitForTimeout(300);
    ok(await page.textContent('#ntTitle') === '选择目录' &&
       (await page.locator('#ntBody .ntcrumb').allTextContents()).includes('demo'),
      '工作区右侧「浏览 ›」仍能进目录页挑子目录');
    await page.click('#ntBack');
    await page.waitForTimeout(100);
    await page.locator('#ntBody .shrow', { hasText: '浏览本机目录' }).click();
    await page.waitForTimeout(300);
    const browseReq = HOST_TASKS.filter((t) => t.kind === 'browse').pop();
    ok(browseReq && browseReq.path === '', '浏览本机目录发 hostTask browse', JSON.stringify(browseReq));
    ok((await page.locator('#ntFoot .shbtn.primary', { hasText: '选择这个目录' }).count()) === 1 &&
       await page.locator('#ntFoot .shbtn.primary').isVisible(),
      '浏览页底部固定有「选择这个目录」确认按钮');
    ok((await page.locator('#ntBody').textContent()).includes('work') &&
       !(await page.locator('#ntBody').textContent()).includes('.git'),
      '目录列表显示子目录、隐藏点目录');
    // 盘符入口：目录浏览页能看到 C: / D: 两个盘，点 D: 切到 D 盘。
    const driveChips = await page.locator('#ntBody .shchip').allTextContents();
    ok(driveChips.includes('C:') && driveChips.includes('D:'),
      '目录浏览页列出盘符（能切到 D 盘）', driveChips);
    await page.locator('#ntBody .shchip', { hasText: /^D:$/ }).click();
    await page.waitForTimeout(300);
    const dReq = HOST_TASKS.filter((t) => t.kind === 'browse').pop();
    ok(dReq && /^D:[\\/]?$/.test(dReq.path || ''), '点 D 盘发 browse(D:)', JSON.stringify(dReq));
    ok((await page.locator('#ntBody').textContent()).includes('githubrepos'),
      'D 盘里列出目录', await page.locator('#ntBody').textContent());
    // 层级：面包屑按 根 → 当前 排列；子目录下钻后顶部是面包屑 + 上一级，不再
    // 把 crumbs 和子目录混在同一个列表里。
    ok((await page.locator('#ntBody .ntcrumb').allTextContents()).join('/') === 'D:',
      'D 盘根的面包屑只有 D:', await page.locator('#ntBody .ntcrumb').allTextContents());
    ok((await page.locator('#ntBody .ntup').count()) === 0, '盘符根没有「上一级」');
    await page.locator('#ntBody .shrow', { hasText: 'githubrepos' }).click();
    await page.waitForTimeout(300);
    const crumbs = await page.locator('#ntBody .ntcrumb').allTextContents();
    ok(crumbs.join('/') === 'D:/githubrepos', '面包屑按 根→当前 的层级排列', crumbs);
    ok((await page.locator('#ntBody .ntcrumb.here').textContent()) === 'githubrepos',
      '当前目录在面包屑末尾高亮');
    ok((await page.locator('#ntBody .ntup').textContent()).includes('上一级') &&
       (await page.locator('#ntBody .ntup').textContent()).includes('D:/'),
      '子目录里有「↑ 上一级」并标出上级路径', await page.locator('#ntBody .ntup').textContent());
    const browseBeforeUp = HOST_TASKS.filter((t) => t.kind === 'browse').length;
    await page.locator('#ntBody .ntup').click();
    await page.waitForTimeout(120);
    ok((await page.locator('#ntBody .ntcrumb').allTextContents()).join('/') === 'D:',
      '点「上一级」回到 D 盘根（面包屑同步）');
    ok(HOST_TASKS.filter((t) => t.kind === 'browse').length === browseBeforeUp,
      '上一级走已缓存的目录层，不重复请求');
    await page.locator('#ntBody .shrow', { hasText: 'githubrepos' }).click();
    await page.waitForTimeout(300);
    await page.locator('#ntBody .ntcrumb', { hasText: /^D:$/ }).click();
    await page.waitForTimeout(120);
    ok((await page.locator('#ntBody .ntcrumb').allTextContents()).join('/') === 'D:',
      '点面包屑里的祖先目录也能回跳');
    await page.locator('#ntBody .shrow', { hasText: 'githubrepos' }).click();
    await page.waitForTimeout(300);
    // 当前目录可选：底部固定的确认按钮 → 回表单（此时在 D:/githubrepos）。
    await page.locator('#ntFoot .shbtn.primary', { hasText: '选择这个目录' }).click();
    ok((await page.locator('#ntBody .shrow', { has: page.locator('.k', { hasText: /^目录$/ }) }).textContent()).includes('D:/githubrepos'),
      '点「选择这个目录」回表单并更新目录', await page.locator('#ntBody .shrow', { has: page.locator('.k', { hasText: /^目录$/ }) }).textContent());

    // 新建子目录：建完进入新目录，底部仍有「选择这个目录」可以确认（不再建完
    // 就直接跳回表单，也不会因为新建而丢掉所在层级）。
    await page.locator('#ntBody .shrow', { has: page.locator('.k', { hasText: /^目录$/ }) }).click();
    await page.locator('#ntBody .shrow', { hasText: '浏览本机目录' }).click();
    await page.waitForTimeout(300);
    await page.locator('#ntBody .shrow', { hasText: 'work' }).click();
    await page.waitForTimeout(300);
    await page.locator('#ntBody .shrow', { hasText: '新建子目录' }).click();
    await page.fill('#ntDirName', '新目录');
    // 2.5s 的 /m/state 轮询会调 adopt：不能把正在输入的目录名框重建掉，
    // 否则安卓输入法会被 blur 带着收起（2026-12-25 用户截图）。
    const keptDirInput = await page.evaluate(() => {
      const before = document.querySelector('#ntDirName');
      adopt(JSON.parse(JSON.stringify(STATE)));
      return document.querySelector('#ntDirName') === before &&
        document.activeElement === before;
    });
    ok(keptDirInput, '状态轮询不重建新建子目录输入框、不丢焦点');
    ok(await page.locator('#ntDirName').inputValue() === '新目录',
      '状态轮询不丢已输入的目录名');
    await page.locator('#ntFoot .shbtn.primary', { hasText: '创建' }).click();
    await page.waitForTimeout(300);
    const mkReq = HOST_TASKS.filter((t) => t.kind === 'browse' && t.action === 'mkdir').pop();
    ok(mkReq && mkReq.parent === 'C:/Users/PC/work' && mkReq.name === '新目录',
      '新建子目录带父目录与名字', JSON.stringify(mkReq));
    ok((await page.locator('#ntBody .ntcrumb').allTextContents()).includes('新目录'),
      '新建子目录后进入新目录（层级继续往下）');
    ok(await page.locator('#ntFoot .shbtn.primary').isVisible(),
      '新建子目录后仍可「选择这个目录」确认');
    await page.locator('#ntFoot .shbtn.primary', { hasText: '选择这个目录' }).click();

    // 技能：先换回工作区目录（技能按目录列），再列技能并勾选。
    await page.evaluate(() => { ntCwd = 'D:/work/demo'; ntSkillsData = null; ntRender(); });
    await page.locator('#ntBody .shrow', { hasText: '技能' }).click();
    await page.waitForTimeout(300);
    const skReq = HOST_TASKS.filter((t) => t.kind === 'skills').pop();
    ok(skReq && skReq.cwd === 'D:/work/demo' && skReq.agentPreset === 'cordis',
      '列技能带当前目录与所选预设（按预设作用域取 .agents/skills）', JSON.stringify(skReq));
    const skRows = await page.locator('#ntBody .shrow').allTextContents();
    ok(skRows.some((t) => t.includes('/agentrmc-pet')), '技能列表显示 /名字', skRows);
    ok(skRows.some((t) => t.includes('/manual-only') && t.includes('仅手动')),
      '不可模型调用的技能标「仅手动」', skRows);
    await page.locator('#ntBody .shrow', { hasText: '/agentrmc-pet' }).click();
    ok((await page.locator('#ntBody .shrow', { hasText: '/agentrmc-pet' }).textContent()).includes('✓'),
      '技能勾选打勾');
    await page.click('#ntBack');
    ok((await page.locator('#ntBody .shrow', { hasText: '技能' }).textContent()).includes('/agentrmc-pet'),
      '回表单显示已勾选的技能');

    // 首条消息 + 提交：hostTask create 带目录、预设、模型、/技能名前缀。
    await page.fill('#ntText', '把首页改成暖色');
    await page.click('#ntCreate');
    await page.waitForTimeout(600);
    const createReq = HOST_TASKS.filter((t) => t.kind === 'create').pop();
    ok(!!createReq, '提交发 hostTask create', JSON.stringify(HOST_TASKS));
    ok(createReq && createReq.cwd === 'D:/work/demo' && createReq.agentPreset === 'cordis',
      'create 带目录与预设', JSON.stringify(createReq));
    ok(createReq && createReq.workspaceId === 'w1',
      '所选目录是已有工作区时 create 带 workspaceId（会话挂到工作区，DSH 列表才看得到）',
      JSON.stringify(createReq));
    ok(createReq && createReq.model && createReq.model.providerId === 'tr' &&
       createReq.model.modelId === 'glm-5.3-flash' &&
       createReq.model.options && createReq.model.options.reasoningLevel === 'high',
      'create 带所选模型与默认思考档（options.reasoningLevel）',
      JSON.stringify(createReq && createReq.model));
    ok(createReq && createReq.text === '/agentrmc-pet 把首页改成暖色',
      '勾选的技能以 /名字 写在首条消息开头', createReq && createReq.text);
    ok(await page.locator('#ntSheet').evaluate((el) => el.hidden), '提交成功后关闭面板');
    ok(await page.locator('#pchat').evaluate((el) => !el.hidden), '提交成功后进入新会话聊天页');

    // —— DSH 聊天输入框：/ 命令与技能菜单、权限档位 ——
    await page.waitForSelector('#chatTools:not([hidden])');
    ok(await page.locator('#chatCmdBtn').isVisible(), 'DSH 会话输入框有 / 命令与技能入口');
    await page.waitForSelector('#chatPermChip:not([hidden])');
    ok((await page.textContent('#chatPermChip')).includes('标准'), '权限胶囊显示当前档位（标准）');
    await page.click('#chatCmdBtn');
    await page.waitForTimeout(400);
    const slashText = await page.locator('#chatSlashList').textContent();
    ok(slashText.includes('/compact') && slashText.includes('/agentrmc-pet'),
       '/ 菜单列出 DSH 命令与当前目录技能', slashText);
    const slashFirst = await page.locator('#chatSlashList .mprow').allTextContents();
    ok(slashFirst.length >= 2 && slashFirst[0].includes('/goal') && slashFirst[1].includes('/plan'),
       '/goal 与 /plan 命令排在最前（其余命令保持原顺序）', slashFirst.slice(0, 4).join(' | '));
    const slashRows = await page.evaluate(() => {
      const rows = [...document.querySelectorAll('#chatSlashList .mprow')];
      return {
        total: rows.length,
        maxHeight: rows.reduce((m, r) => Math.max(m, r.getBoundingClientRect().height), 0),
        bad: rows.filter((r) => {
          const d = r.querySelector('.mpdesc');
          if (!d) return false;
          const cs = getComputedStyle(d);
          return cs.whiteSpace !== 'nowrap' || cs.textOverflow !== 'ellipsis'
            || cs.overflow !== 'hidden';
        }).length,
      };
    });
    ok(slashRows.total >= 6 && slashRows.bad === 0 && slashRows.maxHeight <= 48,
       '/ 菜单命令与技能都是单行：描述省略不换行、行高不被撑开', JSON.stringify(slashRows));
    ok(HOST_TASKS.some((t) => t.kind === 'commands' && t.sessionId === 'session-new-1'),
       '打开 / 菜单发 hostTask commands（带会话）');
    ok(HOST_TASKS.some((t) => t.kind === 'skills' && t.sessionId === 'session-new-1'),
       '打开 / 菜单列技能带 sessionId（走会话技能目录，不退回全局层）');
    await page.locator('#chatSlashList .mprow', { hasText: '/agentrmc-pet' }).click();
    ok(await page.locator('#chatText').inputValue() === '/agentrmc-pet ',
       '点技能把 /名字 填进输入框', await page.locator('#chatText').inputValue());
    await page.fill('#chatText', '/compact');
    await page.waitForTimeout(200);
    await page.press('#chatText', 'Enter');
    await page.waitForTimeout(300);
    const cmdReq = HOST_TASKS.filter((t) => t.kind === 'command').pop();
    ok(cmdReq && cmdReq.sessionId === 'session-new-1' && cmdReq.line === '/compact',
       '斜杠命令 Enter → hostTask command（commands.execute）', JSON.stringify(cmdReq));
    ok(!(await page.locator('#chatText').inputValue()), '命令执行后输入框清空');
    ok((await page.textContent('#chatNotice')).includes('已压缩上下文'),
       '命令结果文本显示在输入框上方', await page.textContent('#chatNotice'));
    await page.click('#chatPermChip');
    await page.waitForTimeout(150);
    const permText = await page.locator('#chatPermList').textContent();
    ok(permText.includes('标准') && permText.includes('完全访问'), '权限面板列出权限档位');
    await page.locator('#chatPermList .mprow', { hasText: '完全访问' }).click();
    await page.waitForTimeout(300);
    const permReq = HOST_TASKS.filter((t) => t.kind === 'permission' && t.action === 'set').pop();
    ok(permReq && permReq.sessionId === 'session-new-1' && permReq.preset === 'full',
       '点权限档位 → hostTask permission set', JSON.stringify(permReq));
    ok((await page.textContent('#chatPermChip')).includes('完全访问'),
      '切完权限后胶囊显示新档位');

    // —— @ 上下文引用：文件 / 会话候选 ——
    ok(await page.locator('#chatAtBtn').isVisible(), 'DSH 会话输入框有 @ 引用入口');
    await page.click('#chatAtBtn');
    await page.waitForTimeout(350);
    const atText = await page.locator('#chatAtList').textContent();
    ok(atText.includes('src/app.ts') && atText.includes('另一条会话'),
       '@ 菜单同时列文件与会话候选', atText);
    const atReq = HOST_TASKS.filter((t) => t.kind === 'mentions').pop();
    ok(atReq && atReq.sessionId === 'session-new-1' && atReq.query === '',
       '打开 @ 菜单发 hostTask mentions（带会话）', JSON.stringify(atReq));
    await page.locator('#chatAtList .mprow', { hasText: 'src/app.ts' }).click();
    ok(await page.locator('#chatText').inputValue() === '@src/app.ts ',
       '点文件候选把 @路径 填进输入框', await page.locator('#chatText').inputValue());
    await page.fill('#chatText', '看下 @app');
    await page.waitForTimeout(400);
    const atFilter = await page.locator('#chatAtList').textContent();
    ok(atFilter.includes('src/app.ts') && !atFilter.includes('指南'),
       '@ 查询按输入过滤候选', atFilter);
    await page.press('#chatText', 'Enter');
    await page.waitForTimeout(150);
    ok(await page.locator('#chatText').inputValue() === '看下 @src/app.ts ',
       '回车选中 @ 候选并保留前文', await page.locator('#chatText').inputValue());
    await page.press('#chatText', 'Enter');
    await page.waitForTimeout(300);
    ok(posts.some((p) => p.cmd === 'dispatchSession' && String(p.text || '').includes('@src/app.ts')),
       '@文件引用随正文派发', JSON.stringify(posts.filter((p) => p.cmd === 'dispatchSession').slice(-1)));
    await page.fill('#chatText', '@');
    await page.waitForTimeout(400);
    ok((await page.locator('#chatAtList').textContent()).includes('另一条会话'), '@ 会话候选带标题');
    await page.locator('#chatAtList .mprow', { hasText: '另一条会话' }).click();
    const mentionVal = await page.locator('#chatText').inputValue();
    ok(mentionVal.includes('[另一条会话](dsh-session:'), '点会话候选填 canonical mention', mentionVal);
    await page.press('#chatText', 'Enter');
    await page.waitForTimeout(300);
    ok(posts.some((p) => p.cmd === 'dispatchSession' && String(p.text || '').includes('dsh-session:')),
       '@会话引用随正文派发（canonical mention）');
    // 关掉聊天回到派发页，面板不应再弹。
    await page.click('#chatBack');
    await page.waitForTimeout(200);

    // —— 新建任务：侧滑返回（手机系统返回键 / 侧边手势在网页里是 history.back）——
    await page.evaluate(() => ntOpenSheet());
    await page.waitForSelector('#ntSheet:not([hidden])');
    await page.locator('#ntBody .shrow', { hasText: '预设' }).click();
    ok((await page.textContent('#ntTitle')).includes('选择预设'), '进预设子页');
    await page.goBack();
    await page.waitForTimeout(200);
    ok(!(await page.locator('#ntSheet').evaluate((el) => el.hidden)), '侧滑返回：子页退到表单，面板还在');
    ok(await page.textContent('#ntTitle') === '新建任务', '侧滑返回后回到表单标题');
    ok(await page.locator('#pdispatch').evaluate((el) => !el.hidden), '侧滑返回后仍在派发页');
    await page.goBack();
    await page.waitForTimeout(200);
    ok(await page.locator('#ntSheet').evaluate((el) => el.hidden), '表单上再侧滑一次：关闭新建任务面板');
    ok(await page.locator('#pdispatch').evaluate((el) => !el.hidden), '关闭面板后还在派发页（没退出页面）');
    ok(await page.evaluate(() => history.state && history.state.v === 'list'), '关面板后历史栈回到 list');

    // 目录浏览：侧滑按层级退：子目录 → 工作区首屏 → 表单 → 关面板。
    await page.evaluate(() => ntOpenSheet());
    await page.waitForTimeout(80);
    await page.locator('#ntBody .shrow', { has: page.locator('.k', { hasText: /^目录$/ }) }).click();
    await page.locator('#ntBody .shrow', { hasText: '浏览本机目录' }).click();
    await page.waitForTimeout(300);
    ok(await page.locator('#ntFoot .shbtn.primary').isVisible(),
      '侧滑测试：进入目录浏览子页（底部确认按钮可见）');
    await page.locator('#ntBody .shrow', { hasText: 'work' }).click();
    await page.waitForTimeout(300);
    ok((await page.locator('#ntBody').textContent()).includes('上一级'), '下钻一层后出现「上一级」');
    await page.goBack();
    await page.waitForTimeout(200);
    ok(await page.textContent('#ntTitle') === '选择目录', '目录里侧滑：先退到上一级目录，面板还在');
    ok((await page.locator('#ntBody').textContent()).includes('work'), '侧滑回上一级后仍列出 work');
    await page.goBack();
    await page.waitForTimeout(200);
    const chooserText = await page.locator('#ntBody').textContent();
    ok(chooserText.includes('浏览本机目录') && chooserText.includes('工作区'),
      '再侧滑：回到工作区首屏（磁盘 / 工作区 / 浏览本机目录）');
    await page.goBack();
    await page.waitForTimeout(200);
    ok(await page.textContent('#ntTitle') === '新建任务', '工作区首屏再侧滑：回新建任务表单');
    await page.goBack();
    await page.waitForTimeout(200);
    ok(await page.locator('#ntSheet').evaluate((el) => el.hidden), '目录浏览再侧滑一次才关闭面板');
    ok(await page.evaluate(() => history.state && history.state.v === 'list'), '目录浏览关面板后历史栈回到 list');

    // 「关闭」按钮：面板压的那层历史要一起退掉，下一记返回不该再撞上面板。
    await page.evaluate(() => ntOpenSheet());
    await page.waitForTimeout(80);
    await page.click('#ntClose');
    await page.waitForTimeout(200);
    ok(await page.locator('#ntSheet').evaluate((el) => el.hidden), '点关闭按钮关面板');
    ok(await page.evaluate(() => history.state && history.state.v === 'list'),
      '点关闭按钮后历史栈回到 list（不留下一个新任务层）');
    await page.evaluate(() => ntOpenSheet());
    await page.waitForTimeout(80);
    await page.locator('#ntBody .shrow', { hasText: '预设' }).click();
    await page.waitForTimeout(80);
    await page.click('#ntClose');
    await page.waitForTimeout(200);
    ok(await page.locator('#ntSheet').evaluate((el) => el.hidden), '子页点关闭按钮也直接关面板');
    ok(await page.evaluate(() => history.state && history.state.v === 'list'),
      '子页点关闭按钮后历史栈回到 list');
  }

  // —— 深浅色开关 + 重进首帧不闪浅色（2027-01-01） ——
  // 开关现在在「待我处理」页的提示行里（多选旁边）——先切回那个 tab。
  await page.evaluate(() => {
    const t = document.querySelector('#tabbar .tab[data-tab="0"]');
    if (t) t.click();
  });
  await page.waitForTimeout(200);
  const themeStart = await page.evaluate(() => {
    let cache = null;
    try { cache = JSON.parse(localStorage.getItem('armc_theme_boot') || 'null'); } catch { /* ignore */ }
    return { btn: !!document.getElementById('themeBtn'),
      inHint: !!document.querySelector('#workHint #themeBtn'),
      light: document.documentElement.style.colorScheme === 'light', cache };
  });
  ok(themeStart.btn && themeStart.inHint && themeStart.light && themeStart.cache &&
     themeStart.cache.colorScheme === 'light',
    '提示行有深浅色开关、当前浅色且主题快照已缓存',
    JSON.stringify({ btn: themeStart.btn, light: themeStart.light }));
  posts.length = 0;
  await page.click('#themeBtn');
  await page.waitForFunction(() => document.documentElement.style.colorScheme === 'dark',
    { timeout: 4000 }).catch(() => {});
  const themeDark = await page.evaluate(() => {
    let cache = null;
    try { cache = JSON.parse(localStorage.getItem('armc_theme_boot') || 'null'); } catch { /* ignore */ }
    return { cs: document.documentElement.style.colorScheme,
      bg: getComputedStyle(document.body).backgroundColor, cache };
  });
  ok(posts.some((p) => p.cmd === 'setScheme' && p.scheme === 'dark')
     && themeDark.cs === 'dark' && themeDark.cache && themeDark.cache.colorScheme === 'dark',
    '点开关发 setScheme dark → 手机页立刻换深色并更新快照', JSON.stringify(themeDark.cs));
  // 手机随行原生顶栏取色（LAN_THEME_JS）：顶部 y≈10px 处取 elementFromPoint 的
  // backgroundColor，只看 RGB 忽略 alpha。此处必须是深色 —— 别落到半透明筛选条上，
  // 否则 rgba(255,255,255,.075) 会被当成白色 → 原生顶栏变白。
  const chromeSample = await page.evaluate(() => {
    function rgb(el) {
      try {
        const c = getComputedStyle(el).backgroundColor;
        if (!c || c === 'transparent' || c === 'rgba(0, 0, 0, 0)') return null;
        const m = c.match(/rgba?\((\d+),\s*(\d+),\s*(\d+)/);
        return m ? [+m[1], +m[2], +m[3]] : null;
      } catch { return null; }
    }
    function pick(x, y) {
      let el = document.elementFromPoint(x, y), n = 0;
      while (el && n < 8) { const v = rgb(el); if (v) return v; el = el.parentElement; n++; }
      return null;
    }
    const x = Math.floor(innerWidth / 2), y = Math.max(2, Math.min(10, Math.floor(innerHeight * 0.02)));
    const t = pick(x, y) || rgb(document.body) || rgb(document.documentElement);
    return t ? { rgb: t, lum: Math.round(t[0] * 0.299 + t[1] * 0.587 + t[2] * 0.114),
      hit: (document.elementFromPoint(x, y) || {}).id || '' } : null;
  });
  ok(chromeSample && chromeSample.lum < 136,
    '手机随行顶部取样为深色（原生顶栏不被半透明筛选条染白）',
    JSON.stringify(chromeSample));
  // 重进（重载页面）且 /m/state 故意慢回来：首帧就用缓存快照，不再先闪浅色。
  let releaseState;
  const stateGate = new Promise((r) => { releaseState = r; });
  await page.route('**/m/state', async (route) => { await stateGate; route.continue(); });
  // 重进＝重新打开页面（不带原来的 ?theme=light，否会盖掉刚切的深色）
  await page.goto('http://127.0.0.1:4600/m/', { waitUntil: 'domcontentloaded' });
  await page.waitForTimeout(120);
  const beforeState = await page.evaluate(() => ({
    cs: document.documentElement.style.colorScheme,
    bg: getComputedStyle(document.documentElement).backgroundColor,
    appHidden: document.getElementById('app').hidden,
  }));
  ok(beforeState.cs === 'dark' && beforeState.bg !== 'rgb(255, 255, 255)' && beforeState.appHidden,
    '重进页面在 /m/state 未回时首帧已是深色（不闪浅色）', JSON.stringify(beforeState));
  releaseState();
  await page.waitForTimeout(600);
  await page.unroute('**/m/state');
  ok(await page.evaluate(() => document.documentElement.style.colorScheme === 'dark'),
    'state 回来后仍是深色');

  console.log(fails ? `\n${fails} 项失败` : '\n全部通过');
  await ctx.close();
  await browser.close();
  process.exit(fails ? 1 : 0);
}

const mode = process.argv[2] || 'serve';
if (mode === 'flow' || mode === 'shots' || mode === 'selects') {
  await startServer();
  if (mode === 'flow') await runFlow();
  else if (mode === 'selects') {
    const sf = await runSelectShots();
    process.exit(sf ? 1 : 0);
  } else {
    await runShots(process.argv.slice(3).length ? process.argv.slice(3) : Object.keys(SCENES));
    process.exit(0);   // 假服务还挂着监听，不显式退会一直等
  }
} else {
  await startServer();
}
