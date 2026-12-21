'use strict';
// 宿主判定回归测试：零依赖，`node test/host.test.js` 直接跑。
// 覆盖两层——
//   A) lib/host.js 的判据优先级（纯函数，注入 scriptDir/argv/env）；
//   B) 真脚本端到端：把插件树复制到假装的 ~/.qoder 与 ~/.qoder-cn 配置家里，
//      用 AGENTRMC_DRY_RUN=1 跑 hooks/agentrmc-notify.js，断言它自己报出的
//      {title, raise, source}——这才是「装到哪个 app 就念哪个、拉哪个窗」。
// 判据优先级具名用例 + 真脚本端到端用例，全过才打 ALL PASS。

const assert = require('assert');
const fs = require('fs');
const os = require('os');
const path = require('path');
const http = require('http');
const { execFileSync } = require('child_process');
const { resolveHost, workbuddyVariantFromPath } = require('../lib/host');

const PLUGIN_ROOT = path.resolve(__dirname, '..');
let passed = 0;
const failures = [];

function check(name, fn) {
  try {
    fn();
    passed += 1;
    console.log('PASS ' + name);
  } catch (e) {
    failures.push(name + ': ' + e.message);
    console.log('FAIL ' + name + ' :: ' + e.message);
  }
}

// ---------------------------------------------------------------- A) 纯函数
const INTL_HOOKS = 'C:/Users/PC/.qoder/plugins/cache/local/agentrmc-bridge/0.3.0/hooks';
const CN_HOOKS = 'C:/Users/PC/.qoder-cn/plugins/cache/local/agentrmc-bridge/0.3.0/hooks';
const INTL_MCP = 'C:/Users/PC/.qoder/plugins/cache/local/agentrmc-bridge/0.3.0/mcp';
const CN_MCP = 'C:/Users/PC/.qoder-cn/plugins/cache/local/agentrmc-bridge/0.3.0/mcp';
const ZCODE_HOOKS =
  'C:/Users/PC/.zcode/cli/plugins/cache/dev-agentrmc-local/agentrmc-bridge/0.3.0/hooks';
const WB_HOOKS =
  'C:/Users/PC/.workbuddy/plugins/cache/dev-agentrmc-local/agentrmc-bridge/0.3.0/hooks';
const WB_AI_HOOKS =
  'C:/Users/PC/.workbuddy-ai/plugins/cache/dev-agentrmc-local/agentrmc-bridge/0.3.0/hooks';

check('intl-hook: 路径在 .qoder 下 -> Qoder + Qoder.exe', () => {
  const h = resolveHost({ scriptDir: INTL_HOOKS, argv: ['stop'], env: {} });
  assert.strictEqual(h.agent, 'Qoder');
  assert.strictEqual(h.raise, 'Qoder.exe');
  assert.strictEqual(h.source, 'qoder-intl');
});

check('cn-hook: 路径在 .qoder-cn 下 -> Qoder CN + Qoder CN.exe', () => {
  const h = resolveHost({ scriptDir: CN_HOOKS, argv: ['permission'], env: {} });
  assert.strictEqual(h.agent, 'Qoder CN');
  assert.strictEqual(h.raise, 'Qoder CN.exe');
  assert.strictEqual(h.source, 'qoder-cn');
});

check('intl-mcp / cn-mcp: mcp 目录同样认得出', () => {
  assert.strictEqual(resolveHost({ scriptDir: INTL_MCP, argv: [], env: {} }).agent, 'Qoder');
  assert.strictEqual(resolveHost({ scriptDir: CN_MCP, argv: [], env: {} }).agent, 'Qoder CN');
});

check('zcode: 非 Qoder 路径不冒充 Qoder，raise 留空走原生缺省', () => {
  const h = resolveHost({ scriptDir: ZCODE_HOOKS, argv: ['stop'], env: {} });
  assert.strictEqual(h.agent, 'ZCode');
  assert.strictEqual(h.raise, '');
  assert.strictEqual(h.source, 'zcode');
});

check('workbuddy-classic: 路径在 .workbuddy 下 -> WorkBuddy + WorkBuddy.exe', () => {
  const h = resolveHost({
    scriptDir: WB_HOOKS,
    argv: ['stop'],
    env: { WORKBUDDY_APP_VERSION: '1.2.3' },
  });
  assert.strictEqual(h.agent, 'WorkBuddy');
  assert.strictEqual(h.raise, 'WorkBuddy.exe');
  assert.strictEqual(h.source, 'workbuddy-classic');
});

check('workbuddy-ai: 路径在 .workbuddy-ai 下 -> WorkBuddy AI + WorkBuddyAI.exe', () => {
  const h = resolveHost({
    scriptDir: WB_AI_HOOKS,
    argv: ['stop'],
    env: { WORKBUDDY_APP_VERSION: '1.2.3' },
  });
  assert.strictEqual(h.agent, 'WorkBuddy AI');
  assert.strictEqual(h.raise, 'WorkBuddyAI.exe');
  assert.strictEqual(h.source, 'workbuddy-ai');
});

check('workbuddy 路径判据: .workbuddy-ai 先于 .workbuddy，裸路径不误判', () => {
  assert.strictEqual(workbuddyVariantFromPath(WB_AI_HOOKS), 'ai');
  assert.strictEqual(workbuddyVariantFromPath(WB_HOOKS), 'classic');
  assert.strictEqual(workbuddyVariantFromPath('C:/Users/PC/.workbuddy-custom/hooks'), null);
  assert.strictEqual(workbuddyVariantFromPath(''), null);
});

check('workbuddy 未知变体: 路径判不出但产品名命中 -> AI 兜底并标记 unknown', () => {
  const h = resolveHost({
    scriptDir: 'D:/somewhere/else/hooks',
    argv: ['stop'],
    env: { WORKBUDDY_APP_VERSION: '1.2.3' },
  });
  assert.strictEqual(h.agent, 'WorkBuddy');
  assert.strictEqual(h.raise, 'WorkBuddyAI.exe');
  assert.strictEqual(h.source, 'workbuddy-unknown-variant');
});

// 2026-11-07 实锤：经典 WorkBuddy 内嵌 Qoder CN SDK，进程环境里带着
// QODER_CONFIG_DIR=.qoder-cn / QODER_PRODUCT_ID=qoder-cn；WorkBuddy 判据排在
// 后面就会把它的整串会话记到 Qoder CN 头上（store 里 f08033a9 一案）。
const WB_POLLUTED_ENV = {
  WORKBUDDY_APP_VERSION: '5.9.3',
  CLIENT_INFO_PRODUCT_NAME: 'WorkBuddy',
  WORKBUDDY_CONFIG_DIR: 'C:\\Users\\PC\\.workbuddy',
  QODER_CONFIG_DIR: 'C:\\Users\\PC\\.qoder-cn',
  QODERCN_CONFIG_DIR: 'C:\\Users\\PC\\.qoder-cn',
  QODER_PRODUCT_ID: 'qoder-cn',
};

check('workbuddy-classic: 借来的 QODER_* 环境变量不抢归属', () => {
  const h = resolveHost({ scriptDir: WB_HOOKS, argv: ['stop'], env: WB_POLLUTED_ENV });
  assert.deepStrictEqual([h.agent, h.raise, h.source],
                         ['WorkBuddy', 'WorkBuddy.exe', 'workbuddy-classic']);
});

check('workbuddy-ai: 带 QODER_* 也认 AI', () => {
  const h = resolveHost({ scriptDir: WB_AI_HOOKS, argv: ['stop'], env: WB_POLLUTED_ENV });
  assert.deepStrictEqual([h.agent, h.raise, h.source],
                         ['WorkBuddy AI', 'WorkBuddyAI.exe', 'workbuddy-ai']);
});

check('workbuddy 无路径: 产品名命中也要抢在 QODER_* 之前', () => {
  const env = Object.assign({}, WB_POLLUTED_ENV);
  delete env.WORKBUDDY_CONFIG_DIR;
  const h = resolveHost({ scriptDir: 'D:/somewhere/else/hooks', argv: ['stop'], env });
  assert.strictEqual(h.agent, 'WorkBuddy');
  assert.strictEqual(h.source, 'workbuddy-unknown-variant');
});

check('qoder-cn: 安装路径最硬，不被 WORKBUDDY_* 环境变量反抢', () => {
  const h = resolveHost({
    scriptDir: CN_HOOKS,
    argv: ['stop'],
    env: { WORKBUDDY_APP_VERSION: '5.9.3',
           WORKBUDDY_CONFIG_DIR: 'C:\\Users\\PC\\.workbuddy' },
  });
  assert.deepStrictEqual([h.agent, h.raise, h.source],
                         ['Qoder CN', 'Qoder CN.exe', 'qoder-cn']);
});

check('argv 优先: 手写配置显式给了就照办（向后兼容）', () => {
  const h = resolveHost({
    scriptDir: CN_HOOKS,
    argv: ['stop', 'MyAgent', 'MyAgent.exe'],
    env: {},
  });
  assert.deepStrictEqual([h.agent, h.raise, h.source], ['MyAgent', 'MyAgent.exe', 'argv']);
});

check('env 兜底: 认不出路径时用 QODER_PRODUCT_ID / CONFIG_DIR', () => {
  const byProduct = resolveHost({ scriptDir: '', argv: ['stop'], env: { QODER_PRODUCT_ID: 'qoder-cn' } });
  assert.deepStrictEqual([byProduct.agent, byProduct.raise], ['Qoder CN', 'Qoder CN.exe']);
  const byDir = resolveHost({
    scriptDir: '',
    argv: ['stop'],
    env: { QODER_CONFIG_DIR: 'C:\\Users\\PC\\.qoder-cn' },
  });
  assert.strictEqual(byDir.agent, 'Qoder CN');
});

check('未知变体不空手: 只知是 Qoder 家族时按国际版，绝不退化成找 ZCode.exe', () => {
  const h = resolveHost({
    scriptDir: 'D:/somewhere/else/hooks',
    argv: ['stop'],
    env: { QODER_PLUGIN_ROOT: 'D:/somewhere/else' },
  });
  assert.strictEqual(h.agent, 'Qoder');
  assert.strictEqual(h.raise, 'Qoder.exe');
  assert.strictEqual(h.source, 'qoder-unknown-variant');
});

// OpenSquilla 不走插件包，没有注册表可判，只认显式声明与安装路径。
// 放错位置就会把 Qoder 的窗口拽起来，所以既要能认出来、也不能认错。
check('OpenSquilla: 环境变量显式声明', () => {
  const h = resolveHost({
    scriptDir: '',
    argv: ['stop'],
    env: { AGENTRMC_NOTIFY_HOST: 'OpenSquilla' },
  });
  assert.deepStrictEqual([h.agent, h.raise, h.source], ['OpenSquilla', 'OpenSquilla.exe', 'opensquilla-env']);
});

check('OpenSquilla: 装在 ~/.opensquilla 下按路径认', () => {
  const h = resolveHost({
    scriptDir: 'C:/Users/PC/.opensquilla/skills/agentrmc/hooks',
    argv: ['stop'],
    env: {},
  });
  assert.deepStrictEqual([h.agent, h.raise, h.source], ['OpenSquilla', 'OpenSquilla.exe', 'opensquilla-path']);
  const byEnv = resolveHost({
    scriptDir: '',
    argv: ['stop'],
    env: { OPENSQUILLA_STATE_DIR: 'C:/Users/PC/.opensquilla' },
  });
  assert.strictEqual(byEnv.agent, 'OpenSquilla');
});

check('OpenSquilla: 不误伤别的宿主与普通技能目录', () => {
  // ~/.agents/skills 是个人技能层，装着大量非宿主技能，不能因为路径就认成 OpenSquilla。
  const skill = resolveHost({
    scriptDir: 'C:/Users/PC/.agents/skills/agentrmc-voice-reminder',
    argv: ['stop'],
    env: {},
  });
  assert.strictEqual(skill.agent, 'ZCode');
  assert.strictEqual(skill.source, 'zcode');
  // Qoder 仍然按自己的路径判，不被 OpenSquilla 抢走。
  const qoder = resolveHost({
    scriptDir: 'C:/Users/PC/.qoder/plugins/cache/local/agentrmc-bridge/0.3.9/hooks',
    argv: ['stop'],
    env: {},
  });
  assert.strictEqual(qoder.agent, 'Qoder');
});

// ------------------------------------------------------- B) 真脚本端到端
const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'agentrmc-host-'));

function installInto(configHomeDirName) {
  const dest = path.join(tmp, configHomeDirName, 'plugins', 'cache', 'local', 'agentrmc-bridge', '0.3.0');
  fs.mkdirSync(path.dirname(dest), { recursive: true });
  fs.cpSync(PLUGIN_ROOT, dest, {
    recursive: true,
    filter: (src) => path.basename(src) !== 'test',
  });
  return path.join(dest, 'hooks', 'agentrmc-notify.js');
}

// 这套 e2e 靠「脚本装在哪个配置家」判宿主，所以子进程的环境里不能留着宿主家族
// 的变量：在 Qoder / WorkBuddy 会话里跑测试时，resolveHost 的判据 3（环境变量）
// 会抢在路径判据之前命中，WorkBuddy 用例会绿变红。清掉之后同一份测试在任何
// 宿主里跑结果一致。注意 CLIENT_INFO_PRODUCT_NAME 也要清——WorkBuddy 的 harness
// 会把它设成 'WorkBuddy'，lib/host.js 的产品名判据认这一条（2026-11-16 踩到）。
function hostFreeEnv(extra) {
  const env = Object.assign({}, process.env, extra);
  for (const key of Object.keys(env)) {
    if (/^(QODER_|QODERCN_|CLAUDE_|WORKBUDDY|CODEBUDDY|CLIENT_INFO_)/.test(key)) delete env[key];
  }
  return env;
}

function dryRun(scriptPath, event, stdinJson) {
  // spool 指到临时目录：脚本会在里面记 asked-question.json，别写到真实 %APPDATA%。
  const env = hostFreeEnv({
    AGENTRMC_DRY_RUN: '1',
    AGENTRMC_SPOOL_DIR: path.join(tmp, 'spool'),
  });
  const out = execFileSync(
    process.execPath,
    [scriptPath, event],
    {
      input: stdinJson,
      env,
      encoding: 'utf8',
      timeout: 8000,
    },
  );
  const line = out.trim().split(/\r?\n/).filter(Boolean).pop();
  // 空输出 = 脚本判定「这条不该发」，静默退出。
  return line ? JSON.parse(line) : null;
}

check('e2e-intl: 复制到 .qoder 里跑真脚本 -> title/raise 是国际版', () => {
  const r = dryRun(installInto('.qoder'), 'stop', JSON.stringify({ session_id: 'x' }));
  assert.strictEqual(r.dry_run, true);
  assert.strictEqual(r.payload.title, 'Qoder');
  assert.strictEqual(r.payload.raise, 'Qoder.exe');
  assert.strictEqual(r.payload.event, 'stop');
  assert.match(r.payload.message, /Qoder 做完了/);
  assert.strictEqual(r.source, 'qoder-intl');
});

check('e2e: payload 带 plugin_version，且就是包里那份 VERSION', () => {
  const expected = fs.readFileSync(path.join(PLUGIN_ROOT, 'VERSION'), 'utf8').trim();
  assert.match(expected, /^\d+\.\d+\.\d+$/, `VERSION 不是三段号: ${expected}`);
  for (const home of ['.qoder', '.qoder-cn', '.workbuddy']) {
    const r = dryRun(installInto(home), 'stop', JSON.stringify({ session_id: 'v' }));
    assert.strictEqual(r.payload.plugin_version, expected, `${home} 没带上版本`);
  }
});

check('e2e-cn: 复制到 .qoder-cn 里跑真脚本 -> 同一个包念出 Qoder CN', () => {
  const r = dryRun(installInto('.qoder-cn'), 'permission', JSON.stringify({ tool_name: 'Bash', tool_input: { command: 'ls' } }));
  assert.strictEqual(r.payload.title, 'Qoder CN');
  assert.strictEqual(r.payload.raise, 'Qoder CN.exe');
  assert.strictEqual(r.source, 'qoder-cn');
});

check('e2e-workbuddy-classic: 复制到 .workbuddy 里跑真脚本 -> 旧版标题 + WorkBuddy.exe', () => {
  const r = dryRun(installInto('.workbuddy'), 'stop', JSON.stringify({ session_id: 'x' }));
  assert.strictEqual(r.dry_run, true);
  assert.strictEqual(r.source, 'workbuddy-classic');
  assert.strictEqual(r.payload.title, 'WorkBuddy');
  assert.strictEqual(r.payload.raise, 'WorkBuddy.exe');
  assert.match(r.payload.message, /^WorkBuddy 做完了/);
  assert.doesNotMatch(JSON.stringify(r.payload), /WorkBuddyAI\.exe/);
});

check('e2e-workbuddy-ai: 复制到 .workbuddy-ai 里跑真脚本 -> AI 标题 + WorkBuddyAI.exe', () => {
  const r = dryRun(installInto('.workbuddy-ai'), 'permission', JSON.stringify({ tool_name: 'Bash', tool_input: { command: 'ls' } }));
  assert.strictEqual(r.dry_run, true);
  assert.strictEqual(r.source, 'workbuddy-ai');
  assert.strictEqual(r.payload.title, 'WorkBuddy AI');
  assert.strictEqual(r.payload.raise, 'WorkBuddyAI.exe');
  assert.strictEqual(r.payload.event, 'permission');
  assert.doesNotMatch(JSON.stringify(r.payload), /"WorkBuddy\.exe"/);
});

check('payload 透传 session/project/event_id: 给 Work Item 去重和分组', () => {
  const r = dryRun(
    installInto('.workbuddy-ai'),
    'stop',
    JSON.stringify({ session_id: 's1', cwd: 'D:/repo', tool_use_id: 'tool-1' }),
  );
  assert.strictEqual(r.payload.session_id, 's1');
  assert.strictEqual(r.payload.project, 'D:/repo');
  assert.strictEqual(r.payload.event_id, 'tool-1');
});

check('AgentRMC 未开时写 spool: 连接失败不丢通知', () => {
  const spoolDir = fs.mkdtempSync(path.join(os.tmpdir(), 'agentrmc-spool-'));
  const script = installInto('.workbuddy-ai');
  execFileSync(process.execPath, [script, 'permission'], {
    input: JSON.stringify({
      tool_name: 'Bash',
      tool_input: { command: 'ls' },
      session_id: 's-spool',
    }),
    env: hostFreeEnv({
      AGENTRMC_PORT: '1',
      AGENTRMC_SPOOL_DIR: spoolDir,
    }),
    encoding: 'utf8',
    timeout: 8000,
  });
  const lines = fs
    .readFileSync(path.join(spoolDir, 'pending-events.jsonl'), 'utf8')
    .trim()
    .split(/\r?\n/);
  const payload = JSON.parse(lines[0]);
  assert.strictEqual(payload.event, 'permission');
  assert.strictEqual(payload.raise, 'WorkBuddyAI.exe');
  assert.strictEqual(payload.session_id, 's-spool');
  fs.rmSync(spoolDir, { recursive: true, force: true });
});

check('spool 上限守卫: 超 1MB 丢最旧留最新，新事件仍在尾部', () => {
  const spoolDir = fs.mkdtempSync(path.join(os.tmpdir(), 'agentrmc-spoolcap-'));
  const file = path.join(spoolDir, 'pending-events.jsonl');
  const filler = JSON.stringify({ event: 'stop', title: 'filler', message: 'x'.repeat(300) });
  // ~350B/行 × 4000 行 ≈ 1.4MB，超过 1MB 上限
  fs.writeFileSync(file, Array(4000).fill(filler).join('\n') + '\n');
  const script = installInto('.workbuddy-ai');
  execFileSync(process.execPath, [script, 'stop'], {
    input: JSON.stringify({ session_id: 's-cap' }),
    env: hostFreeEnv({
      AGENTRMC_PORT: '1',
      AGENTRMC_SPOOL_DIR: spoolDir,
    }),
    encoding: 'utf8',
    timeout: 8000,
  });
  const lines = fs.readFileSync(file, 'utf8').trim().split(/\r?\n/);
  assert.ok(lines.length <= 501, '裁剪后应 ≤501 行，实际 ' + lines.length);
  assert.strictEqual(JSON.parse(lines[lines.length - 1]).session_id, 's-cap', '新事件必须在尾部');
  assert.ok(fs.statSync(file).size < 1024 * 1024, '裁剪后应远小于上限');
  fs.rmSync(spoolDir, { recursive: true, force: true });
});

check('e2e-permission 文案: AskUserQuestion 走 PermissionRequest 时也念「等你选方案」', () => {
  const r = dryRun(installInto('.qoder'), 'permission', JSON.stringify({ tool_name: 'AskUserQuestion' }));
  assert.strictEqual(r.payload.message, '等你选方案');
  assert.strictEqual(r.payload.event, 'permission');
});

// —— 「等你选方案」在 Qoder 里靠 PreToolUse 触发（实测 PermissionRequest 不发），
//    见 hooks-qoder/hooks.json 的 matcher。原生端只对 stop/permission 出声，
//    所以 question 必须映射成 permission 发出去。
check('question→permission: 选方案提醒按 permission 发出，宿主各认各家', () => {
  const intl = dryRun(installInto('.qoder'), 'question',
    JSON.stringify({ session_id: 'q1', tool_name: 'AskUserQuestion' }));
  assert.strictEqual(intl.payload.event, 'permission');
  assert.strictEqual(intl.payload.message, '等你选方案');
  assert.strictEqual(intl.payload.title, 'Qoder');
  assert.strictEqual(intl.payload.raise, 'Qoder.exe');
  const cn = dryRun(installInto('.qoder-cn'), 'question',
    JSON.stringify({ session_id: 'q2', tool_name: 'AskUserQuestion' }));
  assert.strictEqual(cn.payload.title, 'Qoder CN');
  assert.strictEqual(cn.payload.raise, 'Qoder CN.exe');
});

// —— 「等你选方案」带题干：气泡让人不用切窗口就知道要拍什么板。前缀保持
//    「等你选方案」不动（原生端按它认选方案语义），冒号后接第一道题的题干，
//    截 40 字；提取不出（没给 tool_input / 形状不认识）退回泛化文案。
check('question 带题干: 取第一道题，前缀仍以「等你选方案」开头', () => {
  const r = dryRun(installInto('.qoder'), 'question', JSON.stringify({
    session_id: 'qs1',
    tool_name: 'AskUserQuestion',
    tool_input: {
      questions: [{ question: '升 minor 出 0.5 还是先修完出 0.4.2？', options: [] }],
    },
  }));
  assert.strictEqual(r.payload.message, '等你选方案：升 minor 出 0.5 还是先修完出 0.4.2？');
  assert.ok(r.payload.message.startsWith('等你选方案'));
  assert.strictEqual(r.payload.speech, 'Qoder 在等你选方案');
});

check('question 带题干: 超长截到 40 字；形状不认识退回泛化文案', () => {
  const long = dryRun(installInto('.qoder'), 'question', JSON.stringify({
    session_id: 'qs2',
    tool_name: 'AskUserQuestion',
    tool_input: { questions: [{ question: '长'.repeat(50) }] },
  }));
  assert.strictEqual(long.payload.message, `等你选方案：${'长'.repeat(39)}…`);
  const alien = dryRun(installInto('.qoder'), 'question', JSON.stringify({
    session_id: 'qs3',
    tool_name: 'AskUserQuestion',
    tool_input: { nothing_like_a_question: true },
  }));
  assert.strictEqual(alien.payload.message, '等你选方案');
});

check('permission 带题干: AskUserQuestion 走 PermissionRequest 时同样带题干', () => {
  const r = dryRun(installInto('.qoder'), 'permission', JSON.stringify({
    session_id: 'qs4',
    tool_name: 'AskUserQuestion',
    tool_input: { question: { question: '打包带不带 lean？' } },
  }));
  assert.strictEqual(r.payload.message, '等你选方案：打包带不带 lean？');
});

// —— WorkBuddy 的准点信号：Notification(permission_prompt) 在弹窗出现那一刻派发。
//    同一件事它的 PreToolUse 要等用户答完才跑（实测 11:24:38 弹出、11:30:19 才 spawn），
//    所以 prompt 先喊，迟到的 question 必须被 asked-question.json 挡掉。
check('prompt: 弹窗出现就喊「等你选方案」，迟到的 PreToolUse 不再喊第二遍', () => {
  const s = installInto('.workbuddy-ai');
  const early = dryRun(s, 'prompt', JSON.stringify({
    session_id: 'w1',
    notification_type: 'permission_prompt',
    message: 'needs your permission to use AskUserQuestion',
  }));
  assert.strictEqual(early.payload.event, 'permission');
  assert.strictEqual(early.payload.message, '等你选方案');
  assert.strictEqual(early.payload.title, 'WorkBuddy AI');
  assert.strictEqual(early.payload.raise, 'WorkBuddyAI.exe');
  const late = dryRun(s, 'question',
    JSON.stringify({ session_id: 'w1', tool_name: 'AskUserQuestion' }));
  assert.strictEqual(late, null, '同一个弹窗的迟到提醒不该再喊一遍');
  // 普通工具授权已由 PermissionRequest hook 在弹窗前报过，prompt 通道不重复。
  assert.strictEqual(dryRun(s, 'prompt', JSON.stringify({
    session_id: 'w2',
    notification_type: 'permission_prompt',
    message: 'needs your permission to use Bash',
  })), null);
  // idle_prompt 之类的其它通知一律不管。
  assert.strictEqual(dryRun(s, 'prompt', JSON.stringify({
    session_id: 'w3',
    notification_type: 'idle_prompt',
    message: 'waiting for your input',
  })), null);
});

// —— 老宿主不带 session_id 时，去重键退回「宿主身份 + 项目目录」。
//    曾经的键是 `pid${process.ppid}`：hook 的父进程是宿主每次新起的 bash.exe，
//    两条信号的 pid 天生不同，去重从来没生效过（2026-11-03 实测复现）。
check('去重键兜底: 没 session_id 时按宿主+项目认，大小写与斜杠归一', () => {
  const s = installInto('.workbuddy-ai');
  const early = dryRun(s, 'prompt', JSON.stringify({
    notification_type: 'permission_prompt',
    message: 'needs your permission to use AskUserQuestion',
    cwd: 'D:\\Repo\\Proj-NoSess\\',
  }));
  assert.strictEqual(early.payload.message, '等你选方案');
  // 同一次弹窗的迟到信号：斜杠方向、大小写、尾斜杠都不一样，仍要认成同一件事。
  const late = dryRun(s, 'question', JSON.stringify({
    tool_name: 'AskUserQuestion',
    cwd: 'd:/repo/proj-nosess',
  }));
  assert.strictEqual(late, null, '同一宿主同一项目：迟到的 question 不该再喊');
  // 换一个项目就是另一件事，不能被上一条的记账吞掉。
  const other = dryRun(s, 'question', JSON.stringify({
    tool_name: 'AskUserQuestion',
    cwd: 'D:/repo/another',
  }));
  assert.strictEqual(other.payload.message, '等你选方案');
  // 有的宿主会把路径写成 D:\\a\\b（字面双反斜杠），归一后也得算同一个项目。
  const dbl = dryRun(s, 'prompt', JSON.stringify({
    notification_type: 'permission_prompt',
    message: 'AskUserQuestion',
    cwd: 'D:\\\\Repo\\\\Proj-Dbl',
  }));
  assert.strictEqual(dbl.payload.message, '等你选方案');
  assert.strictEqual(dryRun(s, 'question', JSON.stringify({
    tool_name: 'AskUserQuestion',
    cwd: 'd:/repo/proj-dbl',
  })), null, '双反斜杠路径应归一成同一个项目');
  // 连 cwd 都不给的宿主本来就没法区分会话，只能退化成宿主级键，与带 cwd 的
  // question 对不上——按「宁可多喊一次也别漏」接受这一次重复。
  const noCwd = dryRun(s, 'prompt', JSON.stringify({
    notification_type: 'permission_prompt',
    message: 'AskUserQuestion',
  }));
  assert.strictEqual(noCwd.payload.message, '等你选方案');
  const afterNoCwd = dryRun(s, 'question', JSON.stringify({
    tool_name: 'AskUserQuestion',
    cwd: 'D:/repo/third',
  }));
  assert.notStrictEqual(afterNoCwd, null, '给不出 cwd 的宿主只许多喊一声，不能静默漏掉');
});

// —— ZCode 双信号互斥：PermissionRequest（老配置）与 PreToolUse(question)（新主路）
//    都可能为同一道题发信号，共用 tool:/solo: 账本，谁先到谁喊，后到的静默。
check('ZCode 双信号互斥: permission 先喊 question 不补，反过来也一样', () => {
  const s = installInto('.zcode');
  const first = dryRun(s, 'permission', JSON.stringify({
    session_id: 'z1', tool_name: 'AskUserQuestion', tool_use_id: 'tu_z1',
  }));
  assert.strictEqual(first.payload.event, 'permission');
  assert.strictEqual(first.payload.message, '等你选方案');
  assert.strictEqual(first.payload.title, 'ZCode');
  // 同一弹窗的 PreToolUse 晚到：吞。
  assert.strictEqual(dryRun(s, 'question', JSON.stringify({
    session_id: 'z1', tool_name: 'AskUserQuestion', tool_use_id: 'tu_z1',
  })), null, 'permission 喊过后 question 不该再喊');
  // 下一道新题（新 tool_use_id）：question 主路照常喊。
  const next = dryRun(s, 'question', JSON.stringify({
    session_id: 'z1', tool_name: 'AskUserQuestion', tool_use_id: 'tu_z2',
  }));
  assert.strictEqual(next.payload.message, '等你选方案');
  // 下一道新题的 PermissionRequest 晚到：也吞（方向反过来）。
  assert.strictEqual(dryRun(s, 'permission', JSON.stringify({
    session_id: 'z1', tool_name: 'AskUserQuestion', tool_use_id: 'tu_z2',
  })), null, 'question 喊过后 permission 不该再喊');
});

// —— 2026-11-04 加固：去重认「弹窗」(tool_use_id) 不认「会话」 ——
// 曾经按 session 记 30 分钟：同一会话连问多题，第二题起全被吞（实测某会话
// 7 问只喊 2 声）。现在每道题有自己的 tool_use_id，各喊各的。
check('同会话连问多题: 不同 tool_use_id 每题都喊，不再被上一题的账吞掉', () => {
  const s = installInto('.qoder-cn');
  const q1 = dryRun(s, 'question', JSON.stringify({
    session_id: 'multi', tool_name: 'AskUserQuestion', tool_use_id: 'call-a',
  }));
  assert.strictEqual(q1.payload.message, '等你选方案');
  const q2 = dryRun(s, 'question', JSON.stringify({
    session_id: 'multi', tool_name: 'AskUserQuestion', tool_use_id: 'call-b',
  }));
  assert.notStrictEqual(q2, null, '同一会话的第二道题必须喊');
  assert.strictEqual(q2.payload.message, '等你选方案');
  const q3 = dryRun(s, 'question', JSON.stringify({
    session_id: 'multi', tool_name: 'AskUserQuestion', tool_use_id: 'call-c',
  }));
  assert.notStrictEqual(q3, null, '第三道题也要喊');
});

check('同一弹窗重复派发: tool_use_id 相同就吞，哪怕 session 给得不一致', () => {
  const s = installInto('.qoder-cn');
  const first = dryRun(s, 'question', JSON.stringify({
    session_id: 's-one', tool_name: 'AskUserQuestion', tool_use_id: 'call-same',
  }));
  assert.strictEqual(first.payload.message, '等你选方案');
  // 同一弹窗又被派发一次，session 还换了个写法——仍要认成同一件事。
  const again = dryRun(s, 'question', JSON.stringify({
    session_id: 's-two', tool_name: 'AskUserQuestion', tool_use_id: 'call-same',
  }));
  assert.strictEqual(again, null, '同一 tool_use_id 不该喊第二遍');
});

check('prompt 喊过后，带 tool_use_id 的迟到 question 也被吞', () => {
  const s = installInto('.workbuddy-ai');
  const early = dryRun(s, 'prompt', JSON.stringify({
    session_id: 'w-tid',
    notification_type: 'permission_prompt',
    message: 'needs your permission to use AskUserQuestion',
  }));
  assert.strictEqual(early.payload.message, '等你选方案');
  const late = dryRun(s, 'question', JSON.stringify({
    session_id: 'w-tid', tool_name: 'AskUserQuestion', tool_use_id: 'call-w',
  }));
  assert.strictEqual(late, null, 'prompt 已喊，迟到的 question 消费掉那笔账');
  // 账是一次性的：答完后的下一道新题不受上一题影响。
  const next = dryRun(s, 'question', JSON.stringify({
    session_id: 'w-tid', tool_name: 'AskUserQuestion', tool_use_id: 'call-w2',
  }));
  assert.notStrictEqual(next, null, 'prompt 的账被消费后，新题照常喊');
});

// —— 2026-11-08 审查补的三条边角 ——
check('prompt 消费后记住 tool_use_id: 同一弹窗再派发不再喊', () => {
  const s = installInto('.workbuddy-ai');
  const early = dryRun(s, 'prompt', JSON.stringify({
    session_id: 'w-tid2',
    notification_type: 'permission_prompt',
    message: 'needs your permission to use AskUserQuestion',
  }));
  assert.strictEqual(early.payload.message, '等你选方案');
  assert.strictEqual(dryRun(s, 'question', JSON.stringify({
    session_id: 'w-tid2', tool_name: 'AskUserQuestion', tool_use_id: 'call-w3',
  })), null, 'prompt 已喊，迟到的 question 消费掉那笔账');
  assert.strictEqual(dryRun(s, 'question', JSON.stringify({
    session_id: 'w-tid2', tool_name: 'AskUserQuestion', tool_use_id: 'call-w3',
  })), null, '同一 tool_use_id 再派发必须静默');
});

check('无 tool_use_id: 同会话两道不同内容的问题都喊，重复同一题才吞', () => {
  const s = installInto('.qoder-cn');
  const q1 = dryRun(s, 'question', JSON.stringify({
    session_id: 'noid-content', tool_name: 'AskUserQuestion',
    tool_input: { questions: [{ question: '用 A 还是 B？' }] },
  }));
  assert.strictEqual(q1.payload.message, '等你选方案：用 A 还是 B？');
  const q2 = dryRun(s, 'question', JSON.stringify({
    session_id: 'noid-content', tool_name: 'AskUserQuestion',
    tool_input: { questions: [{ question: '要不要顺便改文档？' }] },
  }));
  assert.notStrictEqual(q2, null, '第二道不同内容的题必须喊');
  const again = dryRun(s, 'question', JSON.stringify({
    session_id: 'noid-content', tool_name: 'AskUserQuestion',
    tool_input: { questions: [{ question: '用 A 还是 B？' }] },
  }));
  assert.strictEqual(again, null, '同一内容重复派发要吞');
});

check('无 id 且无内容: turn-start 清账，新轮的题不被上一轮吞', () => {
  const s = installInto('.qoder');
  const q1 = dryRun(s, 'question', JSON.stringify({
    session_id: 'noid-turn', tool_name: 'AskUserQuestion',
  }));
  assert.strictEqual(q1.payload.message, '等你选方案');
  assert.strictEqual(dryRun(s, 'question', JSON.stringify({
    session_id: 'noid-turn', tool_name: 'AskUserQuestion',
  })), null, '同一会话同一内容的回声要吞');
  dryRun(s, 'turn-start', JSON.stringify({ session_id: 'noid-turn' }));
  const q2 = dryRun(s, 'question', JSON.stringify({
    session_id: 'noid-turn', tool_name: 'AskUserQuestion',
  }));
  assert.notStrictEqual(q2, null, '新轮开始后题账要清');
});

check('一有一无 tool_use_id: 同一道题只喊一声（两个方向）', () => {
  const s = installInto('.workbuddy-ai');
  const input = { questions: [{ question: '部署到测试环境还是生产？' }] };
  const withId = dryRun(s, 'question', JSON.stringify({
    session_id: 'asym-1', tool_name: 'AskUserQuestion',
    tool_use_id: 'asym-a', tool_input: input,
  }));
  assert.strictEqual(withId.payload.message, '等你选方案：部署到测试环境还是生产？');
  assert.strictEqual(dryRun(s, 'permission', JSON.stringify({
    session_id: 'asym-1', tool_name: 'AskUserQuestion', tool_input: input,
  })), null, '带 id 先喊，无 id 回声要吞');

  const noIdFirst = dryRun(s, 'permission', JSON.stringify({
    session_id: 'asym-2', tool_name: 'AskUserQuestion', tool_input: input,
  }));
  assert.strictEqual(noIdFirst.payload.message, '等你选方案：部署到测试环境还是生产？');
  assert.strictEqual(dryRun(s, 'question', JSON.stringify({
    session_id: 'asym-2', tool_name: 'AskUserQuestion',
    tool_use_id: 'asym-b', tool_input: input,
  })), null, '无 id 先喊，带 id 回声也要吞');
});

// 语音和气泡要念/显示两回事：「等你确认 Bash：D:\path」看着有用，念出来是噪音；
// 而语音少了宿主名就分不清是谁在等。speech 只给语音，缺省才退回念 message。
check('speech 与 message 分开: 语音短文案带宿主名，气泡留工具名和路径', () => {
  const r = dryRun(installInto('.qoder'), 'permission', JSON.stringify({
    tool_name: 'Bash',
    tool_input: { command: 'ls D:/tmp' },
  }));
  assert.strictEqual(r.payload.message, '等你确认 Bash：ls D:/tmp');
  assert.strictEqual(r.payload.speech, 'Qoder 在等你点确认');
  const q = dryRun(installInto('.qoder-cn'), 'question',
    JSON.stringify({ session_id: 'q-speech', tool_name: 'AskUserQuestion' }));
  assert.strictEqual(q.payload.speech, 'Qoder CN 在等你选方案');
  const stop = dryRun(installInto('.qoder'), 'stop', JSON.stringify({}));
  assert.strictEqual(stop.payload.speech, undefined,
    'stop 的 message 本来就带宿主名，不该再塞一份');
});

check('question 防刷屏: matcher 没生效时非 AskUserQuestion 一律静默不发', () => {
  const s = installInto('.qoder');
  assert.strictEqual(dryRun(s, 'question', JSON.stringify({ tool_name: 'Bash', tool_input: { command: 'ls' } })), null);
  assert.strictEqual(dryRun(s, 'question', JSON.stringify({ tool_name: 'Write' })), null);
  // stdin 空 / 没有 tool_name 也不发——宁可少一条，不能把授权提醒刷成屏。
  assert.strictEqual(dryRun(s, 'question', ''), null);
  assert.strictEqual(dryRun(s, 'question', 'not json at all'), null);
});

check('question 仍走 stop/permission 之外的静默边界: 未知事件名不误伤', () => {
  const r = dryRun(installInto('.qoder'), 'stop', JSON.stringify({ tool_name: 'AskUserQuestion' }));
  assert.strictEqual(r.payload.event, 'stop');
  assert.match(r.payload.message, /做完了/);
});

check('stop 念出最终回复: transcript 最后一条 assistant 压成一句', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'agentrmc-tr-'));
  const file = path.join(dir, 'transcript.jsonl');
  fs.writeFileSync(
    file,
    [
      JSON.stringify({ type: 'user', message: { role: 'user', content: '改一下' } }),
      JSON.stringify({
        type: 'assistant',
        message: { role: 'assistant', content: [{ type: 'text', text: '先看代码。' }] },
      }),
      JSON.stringify({
        type: 'assistant',
        message: {
          role: 'assistant',
          content: [{ type: 'text', text: '**改好了**，`dist` 已重新打包。后面还有一堆细节不用念。' }],
        },
      }),
    ].join('\n'),
  );
  const r = dryRun(installInto('.qoder'), 'stop', JSON.stringify({ transcript_path: file }));
  assert.match(r.payload.message, /改好了/);
  assert.doesNotMatch(r.payload.message, /先看代码/);  // 只取最后一条
  assert.ok(r.payload.message.length <= 90);  // 一句话，别整段念
});

// —— 用问句收尾的一轮没结束：球在人这边 ——
// 正文提问没有选项卡片，宿主不为它派发任何等待事件（2026-11-04 Qoder CN 实测：
// 这种一轮只落一条 stop 工单，念的是第一句、写成「这轮说完了」，喊不到人）。
// 所以 stop 分支从 transcript 判收尾：问句 → 改走 permission 通道喊「等你回话」。
function transcriptFile(dir, text) {
  const file = path.join(dir, 't-' + Math.random().toString(36).slice(2) + '.jsonl');
  fs.writeFileSync(
    file,
    JSON.stringify({
      type: 'assistant',
      message: { role: 'assistant', content: [{ type: 'text', text }] },
    }) + '\n',
  );
  return file;
}

check('stop 问句收尾: 升级成 permission 的「等你回话」，语音只说短文案', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'agentrmc-trq-'));
  const s = installInto('.qoder');
  const asked = dryRun(s, 'stop', JSON.stringify({
    session_id: 'tq1',
    transcript_path: transcriptFile(dir, '两条路都试了。**要不要顺手把 docs 也改了？**'),
  }));
  assert.strictEqual(asked.payload.event, 'permission');
  assert.strictEqual(asked.payload.message, '等你回话：要不要顺手把 docs 也改了？');
  assert.strictEqual(asked.payload.speech, 'Qoder 在等你回话');
  // 原生端靠「等你选方案」前缀判是不是选方案（套 180s 迟到去重），这里不能撞上。
  assert.doesNotMatch(asked.payload.message, /^等你选方案/);
  // 问号所在的最后一句，不是第一句：前面汇报过的内容别再念一遍。
  const second = dryRun(s, 'stop', JSON.stringify({
    session_id: 'tq2',
    transcript_path: transcriptFile(dir, '先说结论：测试全绿。再说一句：装不装？'),
  }));
  assert.strictEqual(second.payload.message, '等你回话：再说一句：装不装？');
  assert.doesNotMatch(second.payload.message, /测试全绿/);
  fs.rmSync(dir, { recursive: true, force: true });
});

check('stop 不误判: 陈述句、问号后还有正文、URL 收尾都仍按完成念', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'agentrmc-trn-'));
  const s = installInto('.qoder');
  for (const text of [
    '改好了，测试全绿，已经装机验证。',
    '要不要我改？我先按 A 方案做了，测试全绿。',  // 问句在中间，收尾是陈述
    '参数说明看这里 https://example.com/docs?tab=env',  // URL 里的问号不算提问
    '？',  // 光一个问号，没有可念的问题
  ]) {
    const r = dryRun(s, 'stop', JSON.stringify({
      session_id: 'tq-' + text.length,
      transcript_path: transcriptFile(dir, text),
    }));
    assert.strictEqual(r.payload.event, 'stop', JSON.stringify(text) + ' 不该升级成待答');
    assert.strictEqual(r.payload.speech, undefined);
  }
  fs.rmSync(dir, { recursive: true, force: true });
});

check('stop 兜底: transcript 不存在时仍发通用文案', () => {
  const r = dryRun(
    installInto('.qoder'),
    'stop',
    JSON.stringify({ transcript_path: path.join(os.tmpdir(), 'agentrmc-none.jsonl') }),
  );
  assert.match(r.payload.message, /做完了/);
});
check('hooks-qoder 注册了 PreToolUse + matcher=AskUserQuestion', () => {
  const h = JSON.parse(fs.readFileSync(path.join(PLUGIN_ROOT, 'hooks-qoder', 'hooks.json'), 'utf8'));
  const group = h.hooks.PreToolUse[0];
  assert.strictEqual(group.matcher, 'AskUserQuestion');
  assert.strictEqual(group.async, true);
  assert.match(group.hooks[0].command, /agentrmc-launch\.cmd" question$/);
  assert.strictEqual(group.hooks[0].timeout, 10);
});

check('hooks 注册 UserPromptSubmit: 新一轮对话清旧验收', () => {
  const root = JSON.parse(
    fs.readFileSync(path.join(PLUGIN_ROOT, 'hooks', 'hooks.json'), 'utf8'),
  );
  assert.match(root.hooks.UserPromptSubmit[0].hooks[0].command, /turn-start/);
  const qoder = JSON.parse(
    fs.readFileSync(path.join(PLUGIN_ROOT, 'hooks-qoder', 'hooks.json'), 'utf8'),
  );
  assert.match(qoder.hooks.UserPromptSubmit[0].hooks[0].command, /agentrmc-launch\.cmd" turn-start$/);
});

check('hooks(ZCode) 注册了 PreToolUse + matcher=AskUserQuestion', () => {
  // ZCode 对 AskUserQuestion 不发 PermissionRequest（2026-11-08 实测：
  // 弹窗等人时桌宠全程静默），主路跟 Qoder 一样挂 PreToolUse——它在弹窗
  // 那一刻派发，不像 WorkBuddy 要等用户答完。
  const h = JSON.parse(fs.readFileSync(path.join(PLUGIN_ROOT, 'hooks', 'hooks.json'), 'utf8'));
  const group = h.hooks.PreToolUse[0];
  assert.strictEqual(group.matcher, 'AskUserQuestion');
  assert.match(group.hooks[0].command, /agentrmc-launch\.cmd" question$/);
  assert.strictEqual(group.hooks[0].timeout, 10);
});

check('turn-start DRY_RUN: 带 session 且不出声', () => {
  const r = dryRun(
    installInto('.workbuddy'),
    'turn-start',
    JSON.stringify({ session_id: 's1', cwd: 'D:/repo' }),
  );
  assert.strictEqual(r.payload.event, 'turn-start');
  assert.strictEqual(r.payload.session_id, 's1');
  assert.strictEqual(r.payload.title, 'WorkBuddy');
  assert.strictEqual(r.payload.message, '');
});

check('hooks-workbuddy 注册了 PreToolUse + matcher=AskUserQuestion（清单指向该文件）', () => {
  const h = JSON.parse(fs.readFileSync(path.join(PLUGIN_ROOT, 'hooks-workbuddy', 'hooks.json'), 'utf8'));
  const group = h.hooks.PreToolUse[0];
  assert.strictEqual(group.matcher, 'AskUserQuestion');
  assert.match(group.hooks[0].command, /agentrmc-launch\.cmd" question$/);
  assert.strictEqual(group.hooks[0].timeout, 10);
  const manifest = JSON.parse(
    fs.readFileSync(path.join(PLUGIN_ROOT, '.codebuddy-plugin', 'plugin.json'), 'utf8'),
  );
  assert.strictEqual(manifest.hooks, './hooks-workbuddy/hooks.json');
});

// —— 模型出错：错误中止的那一轮宿主**不派 Stop**（Qoder 派 StopFailure），
//    过去桌宠全程静默，人只能自己盯屏幕才发现（2026-11-05 报的这条）。
//    出声复用 permission 通道：原生只对 stop/permission 念 + 抢前台 + 落待我处理卡，
//    旧版 App 也认这个 kind，不用重装才生效。文案不能撞「等你选方案」「等你回话」
//    这两个前缀——原生按前缀判语义。
check('error: 模型出错喊一声，按 permission 通道发（出声 + 抢前台 + 待我处理卡）', () => {
  const s = installInto('.qoder-cn');
  const r = dryRun(s, 'error', JSON.stringify({
    session_id: 'boom1',
    error: 'rate_limit',
    error_details: 'Custom provider request failed: 429 模型 egg-alpha 调用失败，请提供 traceId 联系管理员核查',
  }));
  assert.strictEqual(r.payload.event, 'permission');
  assert.match(r.payload.message, /^模型出错（被限流了）：Custom provider request failed: 429/);
  assert.strictEqual(r.payload.speech, 'Qoder CN 模型出错了，被限流了');
  assert.strictEqual(r.payload.session_id, 'boom1');
  // 同一次失败宿主可能连着给两条信号（StopFailure 之后又把错误原文当回复发一条
  // stop）：只喊一声，晚到的那条必须静默——一声「模型出错了」一声「做完了」最烦。
  assert.strictEqual(dryRun(s, 'error', JSON.stringify({ session_id: 'boom1', error: 'rate_limit' })), null);
  assert.strictEqual(dryRun(s, 'stop', JSON.stringify({ session_id: 'boom1' })), null);
  // 他改口重问 = 新一轮，上一轮的出错账要结清，否则这一轮正常结束就念不出「做完了」。
  dryRun(s, 'turn-start', JSON.stringify({ session_id: 'boom1' }));
  const done = dryRun(s, 'stop', JSON.stringify({ session_id: 'boom1' }));
  assert.notStrictEqual(done, null, '新一轮正常结束必须照常念');
  assert.match(done.payload.message, /^Qoder CN/);
  // 别的会话出错不受这笔账影响。
  const other = dryRun(s, 'error', JSON.stringify({ session_id: 'boom2', error: 'overloaded' }));
  assert.strictEqual(other.payload.speech, 'Qoder CN 模型出错了，服务繁忙了');
});

check('error: 人自己按停止不算模型出错；认不出错因也别凭空喊', () => {
  const s = installInto('.qoder');
  // StopFailure 也会为「中止且没吐正文」派发，分类落 unknown + AbortError 字样。
  assert.strictEqual(dryRun(s, 'error', JSON.stringify({ session_id: 'ab1' })), null);
  assert.strictEqual(dryRun(s, 'error', JSON.stringify({
    session_id: 'ab2', error: 'unknown', error_details: 'Error: Operation aborted\n    at foo',
  })), null);
  assert.strictEqual(dryRun(s, 'error', JSON.stringify({
    session_id: 'ab3', error: 'unknown', error_details: '[Request interrupted by user]',
  })), null);
  // 真失败但分类认不出来：泛化文案也得喊到人，漏喊才是要修的事。
  const g = dryRun(s, 'error', JSON.stringify({
    session_id: 'ab4', error: 'server_error',
    error_details: '500 the model provider is temporarily unavailable, please try again later',
  }));
  assert.strictEqual(g.payload.event, 'permission');
  assert.strictEqual(g.payload.speech, 'Qoder 模型出错了，服务出错了');
  assert.match(g.payload.message, /^模型出错（服务报错）：500 /);
});

// StopFailure 只在已验证支持的宿主清单里注册：WorkBuddy 的 harness 里这个事件是
// 「Stop 钩子自己执行失败」，语义不同；ZCode 的运行时里查不到这个事件。
check('清单: StopFailure 只注册在 hooks-qoder，命令指向 error', () => {
  const qoder = JSON.parse(
    fs.readFileSync(path.join(PLUGIN_ROOT, 'hooks-qoder', 'hooks.json'), 'utf8'),
  );
  const group = qoder.hooks.StopFailure[0];
  assert.strictEqual(group.async, true);
  assert.match(group.hooks[0].command, /agentrmc-launch\.cmd" error$/);
  assert.strictEqual(group.hooks[0].name, 'agentrmc-notify-error');
  assert.strictEqual(group.hooks[0].timeout, 10);
  for (const rel of [['hooks', 'hooks.json'], ['hooks-workbuddy', 'hooks.json']]) {
    const h = JSON.parse(fs.readFileSync(path.join(PLUGIN_ROOT, ...rel), 'utf8'));
    assert.strictEqual(h.hooks.StopFailure, undefined, rel.join('/') + ' 不该注册 StopFailure');
  }
});

// —— 决策式远程授权（lib/decision.js，假桥进程内单测，2026-11-15）——
// 真机链路（allow 不弹窗 / deny 消息到工具层 / 超时回落弹窗）由探针轮实测背书
// （rc_probe/zcode-perm-probe/ + 计划文档 §4）；本环境 Bash 拉起的子进程连不上
// loopback，真 HTTP e2e 跑不了，流程逻辑与 gate 判据在这里用假桥覆盖。
const decision = require('../lib/decision');

function fakeBridge() {
  const api = {
    calls: [],
    queue: [],   // 每次 GET /request-answer/pending 弹出全部（模拟 handed 语义）
    failNext: 0, // 前 N 次请求 resolve null（模拟桥断/桌宠关）
    request(method, path, payloadObj) {
      if (api.failNext > 0) { api.failNext -= 1; return Promise.resolve(null); }
      api.calls.push({
        method,
        path: path.split('?')[0],
        query: path.split('?')[1] || '',
        body: payloadObj,
      });
      if (method === 'GET' && path.startsWith('/request-answer/pending')) {
        const items = api.queue.splice(0);
        return Promise.resolve({ status: 200, body: JSON.stringify(items) });
      }
      return Promise.resolve({ status: 200, body: '{}' });
    },
  };
  return api;
}

function decisionParams() {
  return {
    agent: 'ZCode', exe: 'ZCode.exe', sid: 'dec-1', rid: 'perm-1',
    project: 'D:/repo', toolName: 'Bash', reason: 'npm test',
    message: '等你确认 Bash：npm test', speech: 'ZCode 在等你点确认',
    eventId: 'tu-1', pluginVersion: '0.4.1',
    waitSeconds: 1, pollMs: 20, heartbeatMs: 100000,
  };
}

function decisionAnswer(id, outcome) {
  return { answer_id: 'a-' + id, session_id: 'dec-1', kind: 'approval',
    id, outcome };
}

check('decision gate: 全条件成立才接手，缺一不可', () => {
  const ok = { event: 'permission', tool: 'Bash', dryRun: false,
    sessionId: 's', requestId: 'r', enabled: true, exe: 'ZCode.exe' };
  assert.strictEqual(decision.approvalInlineGate(ok), true);
  assert.strictEqual(decision.approvalInlineGate(
    { ...ok, event: 'stop' }), false, '只接 permission');
  assert.strictEqual(decision.approvalInlineGate(
    { ...ok, tool: 'AskUserQuestion' }), false, '提问答案注入不进去');
  assert.strictEqual(decision.approvalInlineGate(
    { ...ok, dryRun: true }), false, 'DRY_RUN 照旧打印 payload');
  assert.strictEqual(decision.approvalInlineGate(
    { ...ok, sessionId: '' }), false, '缺会话没法挂工单');
  assert.strictEqual(decision.approvalInlineGate(
    { ...ok, requestId: '' }), false, '缺请求 id 没法对号');
  assert.strictEqual(decision.approvalInlineGate(
    { ...ok, enabled: false }), false, '开关关 = 纯提醒');
  assert.strictEqual(decision.approvalInlineGate(
    { ...ok, exe: 'Qoder.exe' }), false, '只开在实测过的宿主上');
  assert.strictEqual(decision.approvalInlineGate(
    { ...ok, exe: '' }), false, '空 exe 不冒险');
  // WorkBuddy：PermissionRequest 在弹窗**之前**派发（notify.js 注释有实测），
  // 决策 schema 与 Claude Code 同源，2026-11-16 放开。
  assert.strictEqual(decision.approvalInlineGate(
    { ...ok, exe: 'WorkBuddy.exe' }), true, 'WorkBuddy 走代答');
  assert.strictEqual(decision.approvalInlineGate(
    { ...ok, exe: 'WorkBuddyAI.exe' }), true, 'WorkBuddy AI 同引擎同事件');
  assert.strictEqual(decision.approvalInlineGate(
    { ...ok, exe: 'D:\\apps\\WorkBuddy.exe' }), true, '带路径的映像名也认');
  assert.strictEqual(decision.approvalInlineGate(
    { ...ok, exe: 'CodeBuddy.exe' }), false, 'CodeBuddy 时序未验证');
  assert.strictEqual(decision.approvalInlineGate(
    { ...ok, exe: 'Qoder CN.exe' }), false, 'Qoder 家族时序未验证');
});

check('question 卡 gate: question 事件 + ZCode + 有会话/题 id 才接手', () => {
  const ok = { event: 'question', dryRun: false,
    sessionId: 's', requestId: 'tu-1', exe: 'ZCode.exe' };
  assert.strictEqual(decision.questionCardGate(ok), true);
  // ZCode 对 AskUserQuestion 也会派 PermissionRequest（谁先到不定）：
  // permission 事件 + AskUserQuestion 同样接手推卡，谁先到谁推。
  assert.strictEqual(decision.questionCardGate({
    ...ok, event: 'permission', tool: 'AskUserQuestion' }), true);
  assert.strictEqual(decision.questionCardGate(
    { ...ok, event: 'permission', tool: 'Bash' }), false, '普通授权走决策流');
  assert.strictEqual(decision.questionCardGate(
    { ...ok, dryRun: true }), false);
  assert.strictEqual(decision.questionCardGate(
    { ...ok, sessionId: '' }), false);
  assert.strictEqual(decision.questionCardGate(
    { ...ok, requestId: '' }), false);
  assert.strictEqual(decision.questionCardGate(
    { ...ok, exe: 'WorkBuddy.exe' }), false,
    'WorkBuddy 的 PreToolUse(question) 在答完之后才派发，推了就是死卡');
  // 不挂 approval-inline 开关：只读展示没有代答的安全面
  assert.strictEqual(decision.questionCardGate(
    { ...ok, enabled: false }), true);
});

check('question 卡归一化: multiSelect 归一到 multi_select，缺省补齐', () => {
  const qs = decision.normalizeZcodeQuestions({
    questions: [
      { question: '出 0.5 还是 0.4.2？', header: '升版',
        options: [{ label: '0.5', description: '升 minor' }],
        multiSelect: true },
      { question: '带 lean 吗？', options: [{ label: '带' }] },
    ],
  });
  assert.strictEqual(qs.length, 2);
  assert.strictEqual(qs[0].multi_select, true);
  assert.strictEqual(qs[0].id, 'q1');
  assert.strictEqual(qs[0].header, '升版');
  assert.strictEqual(qs[0].options[0].description, '升 minor');
  assert.strictEqual(qs[1].multi_select, false);
  assert.strictEqual(qs[1].id, 'q2');
  assert.deepStrictEqual(decision.normalizeZcodeQuestions({}), []);
});

check('decision 开关: 标记文件在即开，缺省关', () => {
  const fakeFs = { statSync(p) {
    if (String(p) === '/x/approval-inline') return {};
    throw new Error('no');
  } };
  assert.strictEqual(decision.approvalInlineEnabled('/x', fakeFs), true);
  assert.strictEqual(decision.approvalInlineEnabled('/y', fakeFs), false);
});

check('decision 开关: 按宿主开关只对那一个宿主生效', () => {
  const onlyWb = { statSync(p) {
    if (String(p) === '/x/approval-inline-workbuddy') return {};
    throw new Error('no');
  } };
  assert.strictEqual(decision.approvalInlineEnabled('/x', onlyWb, 'WorkBuddy.exe'),
    true, 'approval-inline-workbuddy 认 WorkBuddy');
  assert.strictEqual(decision.approvalInlineEnabled('/x', onlyWb, 'WorkBuddyAI.exe'),
    false, '变体名不同：AI 版是 workbuddyai，得单独开');
  assert.strictEqual(decision.approvalInlineEnabled('/x', onlyWb, 'ZCode.exe'),
    false, 'ZCode 不该被 WorkBuddy 的开关带上');
  assert.strictEqual(decision.approvalInlineEnabled('/x', onlyWb),
    false, '没给 exe 时只认总开关');
});

check('decision 开关: 总开关不透支到新宿主', () => {
  // 老用户早就开着 approval-inline 给 ZCode 用；白名单里加了 WorkBuddy 之后，
  // 不能让他升级即「被开启」——新宿主必须自己那份标记文件。
  const legacy = { statSync(p) {
    if (String(p) === '/x/approval-inline') return {};
    throw new Error('no');
  } };
  assert.strictEqual(decision.approvalInlineEnabled('/x', legacy, 'ZCode.exe'),
    true, '总开关仍然管 ZCode');
  assert.strictEqual(decision.approvalInlineEnabled('/x', legacy, 'WorkBuddy.exe'),
    false, '总开关不管 WorkBuddy');
  assert.strictEqual(decision.approvalInlineEnabled('/x', legacy, 'WorkBuddyAI.exe'),
    false, '总开关不管 WorkBuddy AI');
});

async function runDecisionFlowChecks() {
  const list = [
    ['decision allow: notify→推卡→轮询→ack→撤卡→allow 决策', async () => {
      const bridge = fakeBridge();
      bridge.queue.push(decisionAnswer('perm-1', 'allowed-once'));
      const { decision: d } = await decision.runApprovalInlineFlow(
        bridge, decisionParams());
      assert.deepStrictEqual(d, { behavior: 'allow' });
      const posts = bridge.calls.filter((c) => c.method === 'POST');
      const notify = posts.find((c) => c.path === '/notify');
      assert.ok(notify, '必须先发 /notify 出声');
      assert.strictEqual(notify.body.event, 'permission');
      assert.strictEqual(notify.body.session_id, 'dec-1');
      assert.strictEqual(notify.body.raise, 'ZCode.exe');
      assert.strictEqual(notify.body.no_raise, true,
        '决策流程不抢前台（卡片能代答，拽走宿主等于作废卡片）');
      const push = posts.find(
        (c) => c.path === '/requests' && c.body.requests.length === 1);
      assert.ok(push, '必须推可答卡');
      assert.strictEqual(push.body.requests[0].id, 'perm-1');
      assert.strictEqual(push.body.requests[0].kind, 'approval');
      assert.strictEqual(push.body.requests[0].answerable, true);
      assert.strictEqual(push.body.exe, 'ZCode.exe');
      const ack = posts.find((c) => c.path === '/request-answer/ack');
      assert.ok(ack, '必须 ack 应答件');
      assert.strictEqual(ack.body.answer_id, 'a-perm-1');
      assert.strictEqual(ack.body.ok, true);
      const polls = bridge.calls.filter(
        (c) => c.path === '/request-answer/pending');
      assert.ok(polls.length >= 1, '必须轮询取件');
      assert.ok(polls.some((c) => c.query.includes('session=dec-1') &&
        c.query.includes('exe=ZCode.exe')),
        '轮询必须带 exe+session 过滤（并发授权互踩防线）');
      const cleanup = posts.filter(
        (c) => c.path === '/requests' && c.body.requests.length === 0);
      assert.ok(cleanup.length >= 1, '答完必须撤卡');
    }],
    ['decision reject: deny 决策带「桌宠拒绝」消息', async () => {
      const bridge = fakeBridge();
      bridge.queue.push(decisionAnswer('perm-1', 'rejected'));
      const { decision: d } = await decision.runApprovalInlineFlow(
        bridge, decisionParams());
      assert.strictEqual(d.behavior, 'deny');
      assert.match(d.message, /桌宠/);
    }],
    ['decision 别人的应答不吞: id 对不上就等超时，绝不 ack', async () => {
      const bridge = fakeBridge();
      bridge.queue.push(decisionAnswer('perm-other', 'allowed-once'));
      const { decision: d } = await decision.runApprovalInlineFlow(
        bridge, decisionParams());
      assert.strictEqual(d, null, '别人的应答不能当自己的');
      const acks = bridge.calls.filter((c) => c.path === '/request-answer/ack');
      assert.strictEqual(acks.length, 0, '没对上号绝不 ack');
    }],
    ['decision 超时: 无决策放手，撤卡兜底', async () => {
      const bridge = fakeBridge();
      const { decision: d } = await decision.runApprovalInlineFlow(
        bridge, decisionParams());
      assert.strictEqual(d, null, '超时 = 宿主正常弹窗');
      const cleanup = bridge.calls.filter(
        (c) => c.path === '/requests' && c.body.requests.length === 0);
      assert.ok(cleanup.length >= 1, '超时也要撤卡');
    }],
    ['decision 桥断: 立刻放手不耗满窗口，撤卡尽力而为', async () => {
      const bridge = fakeBridge();
      bridge.failNext = 3;  // notify、推卡、首 poll 全断
      const t0 = Date.now();
      const { decision: d } = await decision.runApprovalInlineFlow(
        bridge, decisionParams());
      assert.strictEqual(d, null, '桥断 = 没人能答，宿主弹窗');
      assert.ok(Date.now() - t0 < 3000,
        '桥断必须早退（不能傻等满 waitSeconds）');
      const cleanup = bridge.calls.filter(
        (c) => c.path === '/requests' && c.body.requests.length === 0);
      assert.ok(cleanup.length >= 1, '撤卡尽力而为（失败也尝试了）');
    }],
    ['question 卡: notify + 只读推卡（answerable=false），题干入卡', async () => {
      const bridge = fakeBridge();
      const { pushed } = await decision.runQuestionCardFlow(bridge, {
        agent: 'ZCode', exe: 'ZCode.exe', sid: 'qc-1', rid: 'tu-q1',
        project: 'D:/repo',
        message: '等你选方案：出 0.5 还是 0.4.2？',
        speech: 'ZCode 在等你选方案',
        eventId: 'tu-q1', pluginVersion: '0.5.0',
        questions: decision.normalizeZcodeQuestions({
          questions: [{ question: '出 0.5 还是 0.4.2？',
            options: [{ label: '0.5' }, { label: '0.4.2' }] }],
        }),
      });
      assert.strictEqual(pushed, true);
      const push = bridge.calls.find(
        (c) => c.path === '/requests' && c.body.requests.length === 1);
      assert.ok(push, '必须推卡');
      const req = push.body.requests[0];
      assert.strictEqual(req.kind, 'question');
      assert.strictEqual(req.id, 'tu-q1');
      assert.strictEqual(req.answerable, false, 'ZCode 提问只读：答案注入不进去');
      assert.strictEqual(req.questions[0].question, '出 0.5 还是 0.4.2？');
      assert.strictEqual(req.questions[0].options.length, 2);
      const notify = bridge.calls.find((c) => c.path === '/notify');
      assert.ok(notify, '通知照发（语音+待办）');
      assert.strictEqual(notify.body.bubble, false,
        '不出普通气泡：卡片本身就是「等你选方案」通知，同锚位气泡会顶掉卡');
      assert.strictEqual(notify.body.no_raise, undefined,
        '只读卡没有代答，桌宠这头照旧抢前台（答案在宿主窗口）');
    }],
    ['question-done: 撤卡推空集', async () => {
      const bridge = fakeBridge();
      await decision.runQuestionDone(bridge, {
        exe: 'ZCode.exe', sid: 'qc-1', project: 'D:/repo',
      });
      const cleanup = bridge.calls.filter(
        (c) => c.path === '/requests' && c.body.requests.length === 0);
      assert.ok(cleanup.length >= 1, '题已结必须撤卡');
    }],
  ];
  for (const [name, fn] of list) {
    try {
      await fn();
      passed += 1;
      console.log('PASS ' + name);
    } catch (e) {
      failures.push(name + ': ' + e.message);
      console.log('FAIL ' + name + ' :: ' + e.message);
    }
  }
}

(async () => {
  await runDecisionFlowChecks();
  fs.rmSync(tmp, { recursive: true, force: true });
  printSummary();
})().catch((e) => {
  failures.push('decision flow tests crashed: ' + (e && e.message));
  printSummary();
});

function printSummary() {
  const total = passed + failures.length;
  if (failures.length) {
    console.log('\n' + failures.length + ' FAILED of ' + total);
    failures.forEach((f) => console.log('  ' + f));
    process.exit(1);
  }
  console.log('\nALL PASS (' + passed + '/' + total + ')');
}
