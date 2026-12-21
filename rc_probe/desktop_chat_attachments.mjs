// 桌面聊天页 composer / 附件验收（离线）：从 WorkWebView.cpp 抽 HTML 真渲染，
// mock WebView2 宿主通道（postMessage / __setFiles / __setSessionChat），
// 断言 📎 选文件 → 附件条 → 只有附件也能发 → 路径拼进正文 → 回执清空/失败保留。
//
// 用法：node rc_probe/desktop_chat_attachments.mjs
// 依赖 rc_probe/node_modules 里的 playwright-core（跟其它桌面探针共用）。
import fs from 'node:fs';
import path from 'node:path';
import { createRequire } from 'node:module';
import { fileURLToPath } from 'node:url';
import { execSync } from 'node:child_process';

const HERE = path.dirname(fileURLToPath(import.meta.url));
const ROOT = path.join(HERE, '..');
const CPP = path.join(ROOT, 'native', 'src', 'ui', 'WorkWebView.cpp');
const SHOTS = path.join(HERE, 'desktop_shots');
const require = createRequire(import.meta.url);

function chromePath() {
  const root = path.join(process.env.LOCALAPPDATA || '', 'ms-playwright');
  let names = [];
  try {
    names = fs.readdirSync(root).filter((n) => n.startsWith('chromium-')).sort().reverse();
  } catch { /* 没装 */ }
  for (const n of names) {
    const exe = path.join(root, n, 'chrome-win64', 'chrome.exe');
    if (fs.existsSync(exe)) return exe;
  }
  return '';
}

function loadPlaywright() {
  const tries = ['playwright-core', path.join(HERE, 'node_modules', 'playwright-core')];
  try {
    tries.push(path.join(execSync('npm root -g', { encoding: 'utf8' }).trim(), 'playwright-core'));
  } catch { /* npm 不在 PATH 上就算了 */ }
  for (const p of tries) {
    try { return require(p); } catch { /* 换下一个 */ }
  }
  console.error('找不到 playwright-core：先跑 npm i -g playwright-core');
  process.exit(2);
}

// 多段 R"HTML 拼回去：中间夹 jsEscape 的地方就是 stateJson 注入位，用 {} 顶。
function desktopHtml() {
  const src = fs.readFileSync(CPP, 'utf8');
  let out = '', last = 0, m;
  const re = /R"HTML\(([\s\S]*?)\)HTML"/g;
  while ((m = re.exec(src)) !== null) {
    if (last !== 0) {
      const gap = src.slice(last, m.index);
      out += gap.includes('jsEscape') ? '{}' : '';
    }
    out += m[1];
    last = re.lastIndex;
  }
  if (!out.includes('<script>')) throw new Error('WorkWebView.cpp 里找不到内联脚本');
  return out;
}

const iso = new Date(Date.now() - 3600 * 1000).toISOString();
const CATALOG = {
  agents: [{
    exe: 'WorkBuddy.exe', name: 'WorkBuddy', alive: true, can_dispatch: true,
    sessions: [
      { id: 's1', title: '附件验收会话', project: 'D:/githubrepos/Agentrmc', updated_at: iso, archived: false, generated: false },
    ],
  }],
};
const CHAT = {
  sessionId: 's1', agentExe: 'WorkBuddy.exe', supported: true,
  sessionTitle: '附件验收会话', agentName: 'WorkBuddy', total: 2,
  messages: [
    { id: 'c1', role: 'user', at: iso, text: '把附件路径读一下' },
    { id: 'c2', role: 'assistant', at: iso, text: '好' },
  ],
  requests: [],
};

let bad = 0;
function check(cond, what, extra) {
  if (cond) console.log('ok   ', what);
  else { bad += 1; console.log('FAIL ', what, extra === undefined ? '' : JSON.stringify(extra)); }
}

const { chromium } = loadPlaywright();
const browser = await chromium.launch({ executablePath: chromePath() || undefined });
const page = await browser.newPage({ viewport: { width: 1100, height: 760 } });
page.on('pageerror', (e) => { bad += 1; console.log('FAIL  pageerror:', e.message); });
await page.addInitScript(({ catalog, chat }) => {
  const posted = [];
  window.__posted = posted;
  window.__nextResult = { ok: true };  // 用例改这个控制派发回执
  window.chrome = window.chrome || {};
  window.chrome.webview = {
    postMessage(msg) {
      posted.push(msg);
      if (!msg) return;
      if (msg.cmd === 'sessionsLoad') setTimeout(() => window.__setSessions && window.__setSessions(catalog), 0);
      if (msg.cmd === 'sessionOpen') setTimeout(() => window.__setSessionChat && window.__setSessionChat(chat), 0);
      if (msg.cmd === 'pickFiles') {
        setTimeout(() => window.__setFiles && window.__setFiles({
          plane: msg.plane || 'dchat',
          files: [
            { name: '报告.pdf', path: 'D:/tmp/报告.pdf', size: 2048 },
            { name: '图.png', path: 'D:/tmp/图.png', size: 1024 },
          ],
        }), 0);
      }
      // Ctrl+V 粘贴：native 落盘后回推同名路径（这里模拟落盘成功）。
      if (msg.cmd === 'savePaste') {
        setTimeout(() => window.__setFiles && window.__setFiles({
          plane: msg.plane,
          files: [{ name: msg.name, path: 'D:/githubrepos/Agentrmc/.agentrmc/inbox/s1/20261118-' + msg.name, size: 4 }],
        }), 0);
      }
      if (msg.cmd === 'dispatchSession' || msg.cmd === 'dispatch') {
        const r = window.__nextResult;
        setTimeout(() => window.__setDispatchResult && window.__setDispatchResult(r), 0);
      }
      // 「产物与文件」面板：native 回 /m/files 同款载荷；open/reveal 默认
      // 成功（不回执），用例改成 failOp 时回错。
      if (msg.cmd === 'filesList') {
        window.__lastFilesList = msg;
        setTimeout(() => window.__setFilePanel && window.__setFilePanel({
          ok: true,
          plane: msg.plane,
          artifacts: [
            { rel: 'dist/AgentRMC-Setup.exe', name: 'AgentRMC-Setup.exe',
              size: 36619313, path: 'D:/repo/dist/AgentRMC-Setup.exe',
              dir: 'D:/repo/dist', mtime: new Date(Date.now() - 30e3).toISOString() },
          ],
          files: [
            { name: '截图.png', size: 4096, path: 'D:/repo/.agentrmc/inbox/s1/截图.png',
              dir: 'D:/repo/.agentrmc/inbox/s1', mtime: new Date(Date.now() - 90e3).toISOString() },
          ],
        }), 0);
      }
      if (msg.cmd === 'openFile' || msg.cmd === 'revealFile') {
        window.__lastOp = msg;
        if (window.__failOp === msg.cmd) {
          setTimeout(() => window.__setFilePanel && window.__setFilePanel({
            error: msg.cmd === 'openFile' ? '本机没有能打开它的默认程序' : '文件已经不在了',
            op: msg.cmd, plane: msg.plane }), 0);
        }
      }
    },
  };
}, { catalog: CATALOG, chat: CHAT });

fs.mkdirSync(SHOTS, { recursive: true });
const htmlPath = path.join(SHOTS, '_chat_att_probe.html');
fs.writeFileSync(htmlPath, desktopHtml(), 'utf8');
await page.goto('file:///' + htmlPath.replace(/\\/g, '/'), { waitUntil: 'load' });
await page.click('#tabs .tab:nth-child(2)');
await page.waitForSelector('#dspList .dspsess', { timeout: 8000 });
await page.locator('#dspList .dspsess').first().click();
await page.waitForSelector('#dchat:not([hidden])', { timeout: 8000 });
await page.waitForFunction(() => dchatMsgs && dchatMsgs.length === 2, null, { timeout: 8000 });

check(await page.locator('#dchatAtts').evaluate((el) => el.hidden), '无附件时附件条隐藏');
check(await page.isDisabled('#dchatSend'), '空输入时发送键禁用');

await page.locator('#dchatAttach').click();
const pick = await page.evaluate(() => window.__posted.filter((m) => m.cmd === 'pickFiles').pop());
check(pick && pick.plane === 'dchat', '📎 走 native 选文件（plane=dchat）', pick);

await page.waitForFunction(() => ATTS.dchat && ATTS.dchat.length === 2, null, { timeout: 8000 });
check(await page.locator('#dchatAtts .catt').count() === 2, '多选文件都进 chip 条');
check((await page.textContent('#dchatAtts')).includes('报告.pdf'), 'chip 显示文件名');
check((await page.textContent('#dchatAtts')).includes('2.0KB'), 'chip 显示文件大小');
check(await page.isEnabled('#dchatSend'), '只有附件也能点亮发送键');
await page.screenshot({ path: path.join(SHOTS, 'chat_att_chips.png') });

// 重复选同一个文件不该叠 chip
await page.evaluate(() => window.__setFiles({ plane: 'dchat', files: [{ name: '报告.pdf', path: 'D:/tmp/报告.pdf', size: 2048 }] }));
await page.waitForTimeout(80);
check(await page.locator('#dchatAtts .catt').count() === 2, '同一路径重复选不叠 chip');

// Ctrl+V 截图：剪贴板只有 blob、没有本机路径 → base64 送 native 落盘 → 回推路径。
await page.evaluate(() => {
  const b64 = 'iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8AAAwAB/AF+H+YAAAAASUVORK5CYII=';
  const bytes = Uint8Array.from(atob(b64), (c) => c.charCodeAt(0));
  const dt = new DataTransfer();
  dt.items.add(new File([bytes], 'image.png', { type: 'image/png' }));
  document.dispatchEvent(new ClipboardEvent('paste', {
    clipboardData: dt, bubbles: true, cancelable: true,
  }));
});
await page.waitForFunction(() => ATTS.dchat && ATTS.dchat.length === 3, null, { timeout: 8000 });
const pasteMsg = await page.evaluate(() => window.__posted.filter((m) => m.cmd === 'savePaste').pop());
check(pasteMsg && pasteMsg.plane === 'dchat' && pasteMsg.session === 's1',
  'Ctrl+V 带上会话上下文', pasteMsg && { plane: pasteMsg.plane, session: pasteMsg.session });
check(pasteMsg && pasteMsg.name === '粘贴图片.png', '粘贴图按类型取扩展名', pasteMsg && pasteMsg.name);
check(pasteMsg && /^[A-Za-z0-9+/=]+$/.test(pasteMsg.data || '') && pasteMsg.data.length > 20,
  '粘贴图走 base64 送 native');
check(await page.locator('#dchatAtts .catt').count() === 3, '粘贴图片进附件条');

await page.evaluate(() => { window.__posted.length = 0; });
await page.locator('#dchatSend').click();
const sent = await page.evaluate(() => window.__posted.filter((m) => m.cmd === 'dispatchSession').pop());
check(sent && sent.text.includes('请查看文件：D:/tmp/报告.pdf') && sent.text.includes('请查看文件：D:/tmp/图.png'),
  '发送时把附件路径拼进正文', sent);
check(sent && sent.session === 's1' && sent.exe === 'WorkBuddy.exe', '派发参数仍带会话身份', sent);

await page.waitForFunction(() => ATTS.dchat && ATTS.dchat.length === 0, null, { timeout: 8000 });
check(await page.locator('#dchatAtts .catt').count() === 0, '受理回执后附件条清空');

// 失败路径：附件要留着（路径还在硬盘上，改完正文能直接重发）
await page.evaluate(() => { window.__nextResult = { ok: false, error: '会话已有派发在途' }; });
await page.evaluate(() => window.__setFiles({ plane: 'dchat', files: [{ name: 'a.txt', path: 'D:/tmp/a.txt', size: 12 }] }));
await page.waitForFunction(() => ATTS.dchat && ATTS.dchat.length === 1, null, { timeout: 8000 });
await page.locator('#dchatText').fill('再试一次');
await page.locator('#dchatSend').click();
await page.waitForTimeout(220);
check(await page.locator('#dchatAtts .catt').count() === 1, '派发失败保留附件');
check((await page.textContent('#dchatNotice')).includes('没发出去'), '失败原因写在状态行');
check(await page.isEnabled('#dchatSend'), '失败后发送键解禁（不卡在派发中）');

// 正文 + 附件混发时，回填草稿不含路径行
await page.evaluate(() => { window.__nextResult = { ok: true }; });
await page.locator('#dchatSend').click();
await page.waitForTimeout(220);
check((await page.inputValue('#dchatText')) === '', '成功后输入框清空');

// ---------- 顶栏「产物与文件」面板 ----------
await page.evaluate(() => { window.__posted.length = 0; });
await page.locator('#dchatFiles').click();
const fl = await page.evaluate(() => window.__lastFilesList);
check(fl && fl.cmd === 'filesList' && fl.plane === 'dchat' && fl.meta.session === 's1',
  '点入口拉产物与文件（带会话上下文）', fl);
await page.waitForSelector('#fpPanel:not([hidden]) .frow', { timeout: 8000 });
check((await page.locator('#fpPanel .frow').count()) === 2, '面板列出产物 + inbox');
check((await page.textContent('#fpPanel')).includes('产物 1'), '面板头报产物数');
const meta = await page.evaluate(() => [...document.querySelectorAll('#fpPanel .fdir')].map(e => e.textContent));
check(meta.length === 2 && meta.every(t => t && !t.includes('/')), '行第二行是时间戳不是 rel 路径', meta);
await page.screenshot({ path: path.join(SHOTS, 'fp_panel.png') });
// 左键 = 本机打开
await page.locator('#fpPanel .frow').first().click();
const op = await page.evaluate(() => window.__lastOp);
check(op && op.cmd === 'openFile' && op.plane === 'dchat' && op.path.includes('AgentRMC-Setup.exe'),
  '左键发 openFile 带本机绝对路径', op);
// 右键 = 资源管理器定位（用 dispatchEvent：Playwright 的右键不弹页内菜单语义）
await page.locator('#fpPanel .frow').first().dispatchEvent('contextmenu');
const rOp = await page.evaluate(() => window.__lastOp);
check(rOp && rOp.cmd === 'revealFile', '右键发 revealFile', rOp);
// 失败回执在面板原位报文案，不另弹窗
await page.evaluate(() => { window.__failOp = 'openFile'; });
await page.locator('#fpPanel .frow').first().click();
await page.waitForFunction(() => document.querySelector('#fpPanel .fpcnt').textContent.includes('默认程序'), null, { timeout: 8000 });
check(true, 'openFile 失败回显在面板头部');
// 点外面关掉
await page.locator('#dchatTitle').click();
check(await page.evaluate(() => document.querySelector('#fpPanel').hidden), '点外面收起面板');
await page.evaluate(() => { window.__failOp = null; });

// 美术主题（card.bg 可能是半透明 rgba）下面板必须实心——用户 2026-11-18 报的
// 「切换模型背景是透明的看不清 / 怎么是紫色」就是这条。覆盖三种写法：
//   rgba(...,0.216) 深色卡片 → 合成成深色系
//   rgba(...,55)    Qt 的 0-255 写法，CSS 钳成 1，浏览器渲染就是实色
//   白色半透明卡片 + 粉紫插画底 → 必须合成成白，不能被 bg 染成粉紫
const panelCheck = await page.evaluate(() => {
  const s = document.documentElement;
  const read = () => getComputedStyle(s).getPropertyValue('--panel').trim();
  applyTheme({ 'card.bg': 'rgba(8,12,20,0.216)', 'card.bg2': 'rgba(10,15,24,0.188)', text: '#171e2a' });
  const frac = read();
  applyTheme({ 'card.bg': 'rgba(8,12,20,55)', 'card.bg2': 'rgba(10,15,24,48)', text: '#171e2a' });
  const byte = read();
  // 用户的真实场景：卡片是半透明白（透明度调过），主题 bg 是插画主色（粉紫）。
  applyTheme({ 'card.bg': 'rgba(255,255,255,0.388)', 'card.bg2': 'rgba(255,255,255,0.30)',
               bg: '#f889f9', text: '#171e2a' });
  const white = read();
  const box = document.querySelector('#dchatModelPanel');
  const bg = box ? getComputedStyle(box).backgroundColor : '';
  const inline = box ? box.style.background : '';
  // 十六进制卡片色：通道要按字节读。以前下标写成了字符位置，经典 dark 的
  // #121722 被读成 18,33,23——面板底一直偏绿，只是够暗没人发现（2026-12-13）。
  applyTheme({ 'card.bg': '#121722', 'card.bg2': '#161d2a', text: '#eef2f7' });
  const hexDark = read();
  return { frac, byte, white, bg, inline, hexDark };
});
check(/^rgb\(\s*\d+,\s*\d+,\s*\d+\s*\)$/.test(panelCheck.frac),
  '半透明小数 alpha → 面板色合成成实色', panelCheck.frac);
check(panelCheck.frac !== 'rgb(8,12,20)',
  '合成结果确实被提亮了（不是直接取原色）', panelCheck.frac);
check(panelCheck.byte === 'rgb(8,12,20)',
  '0-255 写法按浏览器语义当不透明原色', panelCheck.byte);
check(panelCheck.white === 'rgb(255,255,255)',
  '白卡片半透明时合成成白，不被插画主色染成粉紫', panelCheck.white);
check(panelCheck.hexDark === 'rgb(18,23,34)',
  '十六进制卡片色按字节读通道：经典 dark 的面板是 rgb(18,23,34)', panelCheck.hexDark);
check(/^rgb\(/.test(panelCheck.bg) && !/rgba/.test(panelCheck.bg),
  '模型面板背景不含 alpha', panelCheck.bg);
check(/^rgb\(/.test(panelCheck.inline) && !/rgba/.test(panelCheck.inline),
  '实色被直接写进面板内联样式（不依赖 CSS 变量）', panelCheck.inline);

// —— 选模型按宿主分流（纯函数层，不碰 DOM）：OpenSquilla 读 osqModels、
// 给「网关」徒标、藏思考滑杆；ZCode 读 models、给「API」、滑杆在。
const mpCheck = await page.evaluate(() => {
  const d = { dispatch: {
    models: [{ providerId: 'prov-1', name: 'TestOne', models: ['m1'] }],
    osqModels: [{ providerId: 'tokenrhythm', name: 'tokenrhythm', models: ['glm-5.1', 'kimi-k2.6'] }],
  } };
  window.__savedState = STATE; STATE = d;  // 探针环境直改模块变量
  window.__savedExe = DSCHAT.agent.exe; DSCHAT.agent.exe = 'OpenSquilla.exe';
  const osq = { switchable: mpSwitchable('dchat'), list: mpListFor('dchat').map((p) => p.providerId),
    thoughts: mpThoughts('dchat').length };
  mpReset('dchat'); const ctx = mpCtx('dchat'); ctx.open = true; ctx.level = 'providers';
  mpRenderPanel('dchat');
  const osqBadge = document.querySelector('#dchatModelPanel .badge');
  const osqBadgeText = osqBadge ? osqBadge.textContent : '';
  DSCHAT.agent.exe = 'ZCode.exe';
  const zcode = { switchable: mpSwitchable('dchat'), list: mpListFor('dchat').map((p) => p.providerId),
    thoughts: mpThoughts('dchat').length };
  mpReset('dchat'); DSCHAT.agent.exe = window.__savedExe; STATE = window.__savedState;
  return { osq, osqBadgeText, zcode };
});
check(mpCheck.osq.switchable && mpCheck.osq.list.join() === 'tokenrhythm' && mpCheck.osq.thoughts === 0,
  'OpenSquilla 读 osqModels 且藏思考滑杆', mpCheck.osq);
check(mpCheck.osqBadgeText === '网关', 'OpenSquilla 供应商行徒标＝网关', mpCheck.osqBadgeText);
check(mpCheck.zcode.switchable && mpCheck.zcode.list.join() === 'prov-1' && mpCheck.zcode.thoughts === 5,
  'ZCode 路径不串：仍读个人供应商目录 + 滑杆在', mpCheck.zcode);

// —— DSH 路径（2026-11-21 换模型通道）：读 dshModels、档位按模型 details 渲染、
// 只有 DSH 出现「设为这条会话的模型」那颗提交键（会话级切换与派发 override 分开）。
const dshCheck = await page.evaluate(() => {
  const d = { dispatch: {
    models: [{ providerId: 'prov-1', name: 'TestOne', models: ['m1'] }],
    osqModels: [{ providerId: 'tokenrhythm', name: 'tokenrhythm', models: ['glm-5.1'] }],
    dshModels: [{
      providerId: 'tr', name: '基元律动', models: ['glm-5.3-flash'],
      details: { 'glm-5.3-flash': { name: 'GLM 5.3 Flash',
        efforts: [{ id: 'off', name: 'off' }, { id: 'high', name: 'high' }],
        defaultEffort: 'high' } },
    }],
  } };
  window.__savedState2 = STATE; STATE = d;
  window.__savedExe2 = DSCHAT.agent.exe; DSCHAT.agent.exe = 'DeepSeek Harness.exe';
  const out = { switchable: mpSwitchable('dchat'),
    list: mpListFor('dchat').map((p) => p.providerId),
    sessionLevel: mpSessionLevel('dchat') };
  // 下钻到模型列表：没有选中模型时不给滑杆，选中后档位来自 details（含 off）。
  mpReset('dchat'); const ctx = mpCtx('dchat');
  ctx.open = true; ctx.level = 'providers';
  mpRenderPanel('dchat');
  const commitBefore = !document.querySelector('#dchatMpCommit').hidden;
  ctx.provider = mpListFor('dchat')[0]; ctx.level = 'models';
  mpRenderPanel('dchat');
  const commitAtModels = !document.querySelector('#dchatMpCommit').hidden;
  // 模型行显示 details.name 而不是裸 id
  const firstRow = document.querySelector('#dchatMpList .mprow .mpname');
  const rowText = firstRow ? firstRow.textContent : '';
  // 点模型行：选中并出现滑杆
  const rows = document.querySelectorAll('#dchatMpList .mprow');
  if (rows.length) rows[rows.length - 1].onclick();
  out.thoughts = mpThoughts('dchat');
  out.levelDefault = mpCtx('dchat').sel && mpCtx('dchat').sel.level;
  out.sliderVisible = !document.querySelector('#dchatMpThought').hidden;
  out.commitAfterPick = !document.querySelector('#dchatMpCommit').hidden;
  // 点「设为这条会话的模型」：应发 switchModel（DSH 会话级 + 档位）。
  window.__posted.length = 0;
  document.querySelector('#dchatMpCommit').onclick();
  out.commitMsg = window.__posted.find((m) => m.cmd === 'switchModel') || null;
  // 换回 ZCode：同一套面板不该再出提交键（那是 DSH 专属语义）
  DSCHAT.agent.exe = 'ZCode.exe';
  mpReset('dchat'); const c2 = mpCtx('dchat');
  c2.open = true; c2.level = 'models'; c2.provider = { providerId: 'prov-1', models: ['m1'] };
  c2.sel = { providerId: 'prov-1', modelId: 'm1', level: null };
  mpRenderPanel('dchat');
  out.zcodeCommit = !document.querySelector('#dchatMpCommit').hidden;
  DSCHAT.agent.exe = window.__savedExe2; STATE = window.__savedState2; mpReset('dchat');
  return { ...out, rowText, commitBefore, commitAtModels };
});
check(dshCheck.switchable && dshCheck.list.join() === 'tr',
  'DSH 读 dshModels（不与 ZCode / OpenSquilla 串目录）', dshCheck);
check(dshCheck.sessionLevel === true, 'DSH 是会话级切换（mpSessionLevel）');
check(dshCheck.thoughts.join() === 'off,high',
  'DSH 档位来自所选模型的 details（tr 有 off，不套固定五档）', dshCheck.thoughts);
check(dshCheck.levelDefault === 'high', '选中模型后默认档位取 defaultEffort', dshCheck.levelDefault);
check(dshCheck.sliderVisible, '有档位时滑杆出现');
check(dshCheck.rowText === 'GLM 5.3 Flash', '模型行显示 details.name 而不是裸 id', dshCheck.rowText);
check(!dshCheck.commitBefore && !dshCheck.commitAtModels && dshCheck.commitAfterPick,
  '提交键只在「选中模型后」出现', dshCheck);
check(dshCheck.commitMsg && dshCheck.commitMsg.exe === 'DeepSeek Harness.exe' &&
      dshCheck.commitMsg.providerId === 'tr' &&
      dshCheck.commitMsg.modelId === 'glm-5.3-flash' &&
      dshCheck.commitMsg.level === 'high' && !!dshCheck.commitMsg.session,
  '桌面 DSH 换模型提交发 switchModel（会话+模型+档位）', dshCheck.commitMsg);
check(dshCheck.zcodeCommit === false, 'ZCode 面板不出提交键（会话级切换是 DSH 专属）');

// 展形箭头垂直居中：原来用「⌄」字符（YaHei 基线沉底），用户 2026-11-19 报
// 「箭头太靠下」。量 caret 的中心跟胶囊内容中心的偏差，≤2px 才算真居中。
const caretGeo = await page.evaluate(() => {
  const chip = document.querySelector('#dchatModelChip');
  const caret = chip && chip.querySelector('.caret svg');
  if (!chip || !caret || chip.hidden) return null;
  const c = chip.getBoundingClientRect(), k = caret.getBoundingClientRect();
  const label = chip.querySelector('b').getBoundingClientRect();
  return {
    chipMid: c.top + c.height / 2, caretMid: k.top + k.height / 2,
    labelMid: label.top + label.height / 2,
    caretH: k.height, charCaret: chip.querySelector('.caret').textContent.trim(),
  };
});
check(caretGeo !== null, '模型胶囊可见且 caret 是 SVG（不再是「⌄」字符）', caretGeo);
if (caretGeo) {
  check(caretGeo.charCaret === '', 'caret 里没留文本字符', JSON.stringify(caretGeo.charCaret));
  check(Math.abs(caretGeo.caretMid - caretGeo.labelMid) <= 2,
    '箭头与模型名垂直居中对齐', { caretMid: caretGeo.caretMid, labelMid: caretGeo.labelMid });
  check(caretGeo.caretH >= 9 && caretGeo.caretH <= 16, '箭头尺寸在胶囊内合理', caretGeo.caretH);
}

console.log(bad ? `\n${bad} 项失败` : '\nALL PASS desktop chat attachments');
await browser.close();
process.exit(bad ? 1 : 0);
