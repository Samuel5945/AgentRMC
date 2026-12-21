'use strict';
// 回归：通知 hook 的脚本自身必须在宿主旧 3s 超时之前退；桥慢 / 桥断时不能丢通知。
// 跑法：node test/hook_timeout.test.js

const assert = require('assert');
const fs = require('fs');
const http = require('http');
const net = require('net');
const os = require('os');
const path = require('path');
const { spawn } = require('child_process');

const PLUGIN_ROOT = path.resolve(__dirname, '..');
const HOOK = path.join(PLUGIN_ROOT, 'hooks', 'agentrmc-notify.js');
const NOTIFY_DEADLINE_MS = 1600;
let passed = 0;
const failures = [];

function check(name, cond, detail) {
  try {
    assert.ok(cond, detail || 'assertion failed');
    passed += 1;
    console.log('PASS ' + name);
  } catch (e) {
    failures.push(name + ': ' + e.message);
    console.log('FAIL ' + name + ' :: ' + e.message);
  }
}

function runHook(port) {
  const spoolDir = fs.mkdtempSync(path.join(os.tmpdir(), 'agentrmc-hook-timeout-'));
  const started = Date.now();
  return new Promise((resolve, reject) => {
    const child = spawn(process.execPath, [HOOK, 'turn-start'], {
      env: {
        ...process.env,
        AGENTRMC_PORT: String(port),
        AGENTRMC_SPOOL_DIR: spoolDir,
        AGENTRMC_DRY_RUN: '0',
      },
      stdio: ['pipe', 'ignore', 'pipe'],
      windowsHide: true,
    });
    let stderr = '';
    child.stderr.on('data', (chunk) => { stderr += chunk; });
    const guard = setTimeout(() => child.kill(), 8000);
    child.on('error', reject);
    child.on('close', (code, signal) => {
      clearTimeout(guard);
      let spool = '';
      try {
        spool = fs.readFileSync(path.join(spoolDir, 'pending-events.jsonl'), 'utf8');
      } catch {}
      fs.rmSync(spoolDir, { recursive: true, force: true });
      resolve({ code, signal, elapsed: Date.now() - started, spool, stderr });
    });
    child.stdin.end(JSON.stringify({ session_id: 'hook-timeout-test', cwd: PLUGIN_ROOT }));
  });
}

function closeServer(server) {
  return new Promise((resolve) => {
    try { server.close(resolve); } catch { resolve(); }
    if (typeof server.closeAllConnections === 'function') server.closeAllConnections();
  });
}

function startServer(handler) {
  return new Promise((resolve) => {
    const server = http.createServer(handler);
    server.listen(0, '127.0.0.1', () => resolve(server));
  });
}

(async () => {
  // 正常快速桥：立即退，不落盘。
  {
    let hits = 0;
    const server = await startServer((req, res) => {
      hits += 1;
      req.resume();
      req.on('end', () => {
        res.writeHead(204, { 'Content-Length': '0', Connection: 'close' });
        res.end();
      });
    });
    const r = await runHook(server.address().port);
    await closeServer(server);
    check('fast bridge: exits promptly without spooling',
      r.code === 0 && hits === 1 && r.elapsed < 1200 && !r.spool.trim(),
      JSON.stringify({ ...r, hits }));
  }

  // 桥很慢：脚本的 1.2s 请求超时必须落盘并退，不能拖到宿主超时。
  {
    let hits = 0;
    const timers = new Set();
    const server = await startServer((req, res) => {
      hits += 1;
      req.resume();
      req.on('end', () => {
        const timer = setTimeout(() => {
          if (!res.destroyed) {
            res.writeHead(204, { 'Content-Length': '0', Connection: 'close' });
            res.end();
          }
        }, 3000);
        timers.add(timer);
        res.on('close', () => { clearTimeout(timer); timers.delete(timer); });
      });
    });
    const r = await runHook(server.address().port);
    for (const timer of timers) clearTimeout(timer);
    await closeServer(server);
    check('slow bridge: spools to disk and exits inside the script deadline',
      r.code === 0 && hits === 1 && r.elapsed < NOTIFY_DEADLINE_MS + 700 &&
        r.spool.includes('"event":"turn-start"'),
      JSON.stringify({ ...r, hits }));
  }

  // 桥没开：立刻落盘并退，不能等宿主超时。
  {
    const server = await startServer(() => {});
    const port = server.address().port;
    await closeServer(server);
    const r = await runHook(port);
    check('dead bridge: spools and exits promptly',
      r.code === 0 && r.elapsed < 1200 && r.spool.includes('"event":"turn-start"'),
      JSON.stringify(r));
  }

  // 响应只到一半就卡住：不能只等 end，超时必须自己 destroy 并落盘退出。
  {
    const sockets = new Set();
    const server = net.createServer((socket) => {
      sockets.add(socket);
      socket.on('close', () => sockets.delete(socket));
      let sent = false;
      socket.on('data', () => {
        if (sent) return;
        sent = true;
        socket.write('HTTP/1.1 200 OK\r\nContent-Length: 10\r\nConnection: close\r\n\r\n123');
      });
    });
    await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
    const r = await runHook(server.address().port);
    for (const socket of sockets) socket.destroy();
    await closeServer(server);
    check('partial response: timeout aborts, spools, and exits',
      r.code === 0 && r.elapsed < NOTIFY_DEADLINE_MS + 700 &&
        r.spool.includes('"event":"turn-start"'),
      JSON.stringify(r));
  }

  if (failures.length) {
    console.log('FAILURES: ' + failures.length + '\n' + failures.join('\n'));
    process.exit(1);
  }
  console.log('ALL PASS (' + passed + '/' + passed + ')');
  process.exit(0);
})().catch((e) => {
  console.error(e && e.stack || e);
  process.exit(1);
});
