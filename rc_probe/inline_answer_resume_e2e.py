"""内联应答「等你处理 → 进行中」端到端探针（2027-01-02）。

修复背景：手机/桌面点了授权「允许」后，工单仍停在「等你处理」。
链路（真实原生端 + 真实桥，不起假服务）：
  1. UIA 打开外壳「系统」页 → 刷新配对码 → /m/pair 配一台「E2E 应答探针」设备；
  2. 桥 45915：/notify(permission) 造一张 needs-me 工单 + /requests 推一条可答授权；
  3. 手机同款 /m/action cmd=answer 提交 allowed-once（应答进入 pendingAnswers_）；
  4. 模拟 DSH 插件：GET /request-answer/pending 取件（handed=true）
     → 先 POST /requests 空集（approval/decided 的 pushRequests 就是先到）
     → 再 POST /request-answer/ack；
  5. 断言工单已由 needs-me 翻成 working（「已选择，继续处理中…」），ack 之后不回退；
  6. 清理：归档测试工单、吊销探针设备、收起配对码。

用法: python rc_probe/inline_answer_resume_e2e.py
前置：新版 AgentRMC 已装机并在跑，主窗可见。
"""
import ctypes
import ctypes.wintypes as wt
import json
import re
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
import uuid

ctypes.windll.shcore.SetProcessDpiAwareness(2)
user32 = ctypes.windll.user32

import comtypes.client  # noqa: E402

comtypes.client.GetModule("UIAutomationCore.dll")
from comtypes.gen.UIAutomationClient import (  # noqa: E402
    CUIAutomation, IUIAutomation, IUIAutomationInvokePattern)

ui = comtypes.client.CreateObject(CUIAutomation, interface=IUIAutomation)
walker = ui.ControlViewWalker
DEPTH_MAX = 26
FAILS = []
PROBE_DEVICE = "E2E 应答探针"
BRIDGE = "http://127.0.0.1:45915"
# 用 WorkBuddy.exe 而不是 DeepSeek Harness.exe：DSH 插件在跑时会每 1.2s
# 主动轮询 /request-answer/pending（exe=DeepSeek Harness.exe），把探针的
# 应答件先取走并当未知会话拒掉；WorkBuddy 的 hook 只在真实授权时轮询，
# 平时没人抢件，且 supportsInlineAnswer 同样认它。
DSH_EXE = "WorkBuddy.exe"


def check(cond, what, extra=""):
    print(("PASS " if cond else "FAIL ") + what + (f" | {extra}" if extra else ""))
    if not cond:
        FAILS.append(what)


def http(method, url, body=None, headers=None):
    data = json.dumps(body).encode("utf-8") if body is not None else None
    req = urllib.request.Request(url, data=data, method=method)
    for k, v in (headers or {}).items():
        req.add_header(k, v)
    if data is not None:
        req.add_header("Content-Type", "application/json")
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    try:
        with opener.open(req, timeout=5) as r:
            return r.status, dict(r.headers), r.read().decode("utf-8", "replace")
    except urllib.error.HTTPError as e:
        return e.code, dict(e.headers), e.read().decode("utf-8", "replace")
    except Exception as e:
        return 0, {}, str(e)


def work_item_for(session_id):
    st, _, body = http("GET", BRIDGE + "/work-items")
    if st != 200:
        return None
    try:
        items = json.loads(body).get("items") or []
    except Exception:
        return None
    for it in items:
        if isinstance(it, dict) and it.get("session_id") == session_id:
            return it
    return None


def wait_item(session_id, pred, timeout=3.0):
    deadline = time.time() + timeout
    item = None
    while time.time() < deadline:
        item = work_item_for(session_id)
        if item is not None and pred(item):
            return item
        time.sleep(0.15)
    return item


# —— 找 AgentRMC 主窗并拉前台（WebView2 的 a11y 树要前台被查询才建）——
_CB = ctypes.WINFUNCTYPE(ctypes.c_bool, wt.HWND, wt.LPARAM)
tops = []


def enum_(h, _):
    if user32.IsWindowVisible(h):
        n = user32.GetWindowTextLengthW(h)
        b = ctypes.create_unicode_buffer(n + 1)
        user32.GetWindowTextW(h, b, n + 1)
        if b.value == "AgentRMC Native":
            tops.append(h)
    return True


user32.EnumWindows(_CB(enum_), 0)
if not tops:
    print("AgentRMC main window not visible (launch the exe once more to wake)")
    sys.exit(1)
hwnd = tops[0]
if user32.IsIconic(hwnd):
    user32.ShowWindow(hwnd, 9)
user32.SetForegroundWindow(hwnd)
time.sleep(1.2)

_children = []


@ctypes.WINFUNCTYPE(ctypes.c_bool, wt.HWND, wt.LPARAM)
def _child_enum(h, _):
    cls = ctypes.create_unicode_buffer(64)
    user32.GetClassNameW(h, cls, 64)
    _children.append((h, cls.value))
    return True


user32.EnumChildWindows(hwnd, _child_enum, 0)
web = next((h for h, c in _children if c == "Chrome_WidgetWin_1"), None)
if web is None:
    print("WebView2 Chrome child not found (Qt fallback? run with shell)")
    sys.exit(1)
root = ui.ElementFromHandle(web)


def find_by_name_substr(substr, limit=12000):
    out = []
    stack = [(root, 0)]
    seen = 0
    while stack and seen < limit:
        el, d = stack.pop()
        seen += 1
        try:
            nm = el.CurrentName or ""
        except Exception:
            nm = ""
        if nm and substr in nm:
            out.append(el)
        if d >= DEPTH_MAX:
            continue
        try:
            child = walker.GetFirstChildElement(el)
        except Exception:
            continue
        while child:
            stack.append((child, d + 1))
            try:
                child = walker.GetNextSiblingElement(child)
            except Exception:
                break
    return out


def center(el):
    r = el.CurrentBoundingRectangle
    return (r.left + (r.right - r.left) // 2, r.top + (r.bottom - r.top) // 2)


def click(x, y):
    user32.SetCursorPos(x, y)
    time.sleep(0.15)
    user32.mouse_event(0x0002, 0, 0, 0, 0)
    time.sleep(0.06)
    user32.mouse_event(0x0004, 0, 0, 0, 0)
    time.sleep(0.6)


def invoke_el(el):
    try:
        unk = el.GetCurrentPattern(10000)  # UIA_InvokePatternId
        unk.QueryInterface(IUIAutomationInvokePattern).Invoke()
        return True
    except Exception:
        try:
            click(*center(el))
            return True
        except Exception:
            return False


def activate(substr, tries=8):
    for _ in range(tries):
        els = find_by_name_substr(substr)
        btns = [e for e in els if e.CurrentControlType == 0xC350]
        el = btns[0] if btns else (els[0] if els else None)
        if el is not None and invoke_el(el):
            return True
        time.sleep(0.8)
    return False


def text_of(substr, tries=10):
    for _ in range(tries):
        for el in find_by_name_substr(substr):
            try:
                nm = el.CurrentName
                if nm and substr in nm:
                    return nm
            except Exception:
                pass
        time.sleep(0.8)
    return ""


def revoke_probe_device():
    revoked = False
    deadline = time.time() + 12
    while not revoked and time.time() < deadline:
        names = find_by_name_substr(PROBE_DEVICE)
        if names:
            try:
                nr = names[0].CurrentBoundingRectangle
                ny = nr.top + (nr.bottom - nr.top) / 2
            except Exception:
                ny = None
            if ny is not None:
                for b in find_by_name_substr("吊销"):
                    if b.CurrentControlType != 0xC350:
                        continue
                    try:
                        br = b.CurrentBoundingRectangle
                        by = br.top + (br.bottom - br.top) / 2
                    except Exception:
                        continue
                    if abs(by - ny) < 12 and invoke_el(b):
                        revoked = True
                        break
        if not revoked:
            time.sleep(1.0)
    return revoked


token = ""
cookie_name = ""
base = ""
work_id = ""
session_id = "session-e2e-" + uuid.uuid4().hex[:12]
request_id = "req-e2e-" + uuid.uuid4().hex[:10]
answer_id = ""
cleanup_ok = False

try:
    # 1) 系统页 → 配对
    check(activate("系统"), "open system tab")
    time.sleep(0.8)
    if not text_of("监听中", tries=3):
        check(activate("开启后局域网"), "toggle lan on")
        time.sleep(1.0)
    check(bool(text_of("监听中", tries=6)), "lan listening")
    if find_by_name_substr("收起二维码"):
        activate("收起二维码")
        time.sleep(0.6)
    check(activate("显示配对二维码"), "show pairing qr")
    time.sleep(0.8)
    code_text = text_of("配对词") or text_of("配对码")
    m = re.search(r"[0-9a-f]{32}", code_text)
    if m:
        code = m.group(0)
    else:
        words = re.search(r"配对词[：:\s]+((?:[\u4e00-\u9fff]{2}\s*){6})", code_text)
        code = " ".join(re.findall(r"[\u4e00-\u9fff]{2}", words.group(1))) if words else ""
    check(bool(code), "pairing code readable", code_text[:60])
    url_text = text_of("手机浏览器打开")
    urls = re.findall(r"http://[0-9.]+:\d+/m/", url_text)
    if not urls:
        for probe in ("http://", "192.168", "172.", "10."):
            alt = text_of(probe, tries=2)
            urls = re.findall(r"http://[0-9.]+:\d+/m/", alt)
            if urls:
                url_text = alt
                break
    check(bool(urls), "lan url readable", url_text[:60])
    if not code or not urls:
        raise RuntimeError("pairing info unavailable")
    base = re.match(r"http://[0-9.]+:\d+", urls[0]).group(0)
    host = re.match(r"http://([0-9.]+):", base).group(1)
    st, hd, _ = http("POST", base + "/m/pair", {"code": code, "name": PROBE_DEVICE},
                     {"X-Requested-With": "fetch"})
    cookie = hd.get("Set-Cookie", "")
    cm = re.search(r"\s*([^=;\s]+)=([0-9a-f]{16,})", cookie)
    if cm:
        cookie_name, token = cm.group(1), cm.group(2)
    check(st == 200 and bool(token), "pair exchanges token", f"http={st}")
    if not token:
        raise RuntimeError("no token")
    auth = {"Cookie": f"{cookie_name}={token}"}

    # 2) 桥：造 needs-me 工单 + 一条可答授权
    nonce = uuid.uuid4().hex[:10]
    st, _, _ = http("POST", BRIDGE + "/notify", {
        "event": "permission",
        "title": "WorkBuddy",
        "message": "等你确认 pwsh",
        "raise": DSH_EXE,
        "session_id": session_id,
        "project": "E2E 探针",
        "event_id": "e2e-" + nonce,
        "speech": "。",
        "no_raise": True,
        "bubble": False,
    })
    check(st == 204, "notify(permission) accepted", f"http={st}")
    st, _, _ = http("POST", BRIDGE + "/requests", {
        "exe": DSH_EXE, "session_id": session_id, "project": "E2E 探针",
        "requests": [{"kind": "approval", "id": request_id, "toolName": "pwsh",
                      "reason": "E2E 探针", "answerable": True}],
    })
    check(st == 204, "requests(approval) accepted", f"http={st}")
    item = wait_item(session_id, lambda it: it.get("stage") == "needs-me")
    work_id = str((item or {}).get("id") or "")
    check(bool(work_id) and item.get("stage") == "needs-me",
          "needs-me work item created", f"id={work_id[:8]} stage={(item or {}).get('stage')}")

    # 3) 手机同款动作：提交授权「允许」
    st, _, body = http("POST", base + "/m/action", {
        "cmd": "answer", "id": work_id, "requestId": request_id,
        "outcome": "allowed-once",
    }, {"X-Requested-With": "fetch", **auth})
    check(st == 200, "mobile answer action accepted", f"http={st} body={body[:120]}")
    item = wait_item(session_id, lambda it: True, timeout=1.0)
    check((item or {}).get("stage") == "needs-me",
          "answer queued: still needs-me until plugin confirms",
          f"stage={(item or {}).get('stage')}")

    # 4) 模拟 DSH 插件：取件 → 先推空集 → 再 ack
    st, _, body = http(
        "GET",
        BRIDGE + "/request-answer/pending?exe=" + urllib.parse.quote(DSH_EXE),
    )
    pending = []
    try:
        pending = json.loads(body or "[]")
    except Exception:
        pass
    mine = [p for p in pending if isinstance(p, dict)
            and p.get("id") == request_id and p.get("session_id") == session_id]
    check(st == 200 and len(mine) == 1, "plugin picks up queued answer",
          f"http={st} n={len(mine)}")
    answer_id = str((mine[0] if mine else {}).get("answer_id") or "")
    check(bool(answer_id), "answer_id returned")
    st2, _, body2 = http(
        "GET",
        BRIDGE + "/request-answer/pending?exe=" + urllib.parse.quote(DSH_EXE),
    )
    again = []
    try:
        again = json.loads(body2 or "[]")
    except Exception:
        pass
    check(st2 == 200 and not any(isinstance(p, dict) and p.get("id") == request_id
                                 for p in again),
          "answer is handed once (not re-issued)")

    # 关键时序：approval/decided 触发的 pushRequests 空集先到（handed=true）
    st, _, _ = http("POST", BRIDGE + "/requests", {
        "exe": DSH_EXE, "session_id": session_id, "project": "E2E 探针",
        "requests": [],
    })
    check(st == 204, "empty /requests pushed (before ack)", f"http={st}")
    item = wait_item(session_id, lambda it: it.get("stage") == "working", timeout=2.5)
    check((item or {}).get("stage") == "working",
          "empty /requests resumes work item to working",
          f"stage={(item or {}).get('stage')} msg={(item or {}).get('message')}")
    check((item or {}).get("kind") == "progress",
          "resumed work item kind becomes progress",
          f"kind={(item or {}).get('kind')}")

    # 5) 迟到的 ack：不该把状态改坏
    st, _, _ = http("POST", BRIDGE + "/request-answer/ack",
                    {"answer_id": answer_id, "ok": True})
    time.sleep(0.4)
    item = work_item_for(session_id)
    check((item or {}).get("stage") == "working",
          "late ack keeps item working",
          f"ack_http={st} stage={(item or {}).get('stage')}")
    print(f"info: ack after empty requests -> http={st} (404 expected: pending answer dropped)")
finally:
    # 6) 清理：归档测试工单、撤销探针设备、收起配对码
    if work_id:
        st, _, _ = http("POST", BRIDGE + "/work-items/ack", {"id": work_id})
        print(f"info: cleanup work item ack -> http={st}")
    if base:
        try:
            http("POST", BRIDGE + "/requests", {
                "exe": DSH_EXE, "session_id": session_id, "project": "E2E 探针",
                "requests": [],
            })
        except Exception:
            pass
    if token:
        revoked = revoke_probe_device()
        check(revoked, "revoke probe device via UI")
        if revoked:
            st = 200
            deadline = time.time() + 10
            while time.time() < deadline:
                st, _, _ = http("GET", base + "/m/state",
                                headers={"Cookie": f"{cookie_name}={token}"})
                if st == 401:
                    break
                time.sleep(0.5)
            check(st == 401, "revoked token 401", str(st))
        # 收起配对二维码（配对弹层）
        if find_by_name_substr("收起二维码"):
            activate("收起二维码")
            time.sleep(0.4)
    if work_id:
        item = work_item_for(session_id)
        check(not item or item.get("done") or item.get("stage") == "done",
              "test work item archived",
              f"stage={(item or {}).get('stage')} done={(item or {}).get('done')}")

print()
if FAILS:
    print(f"E2E FAIL: {len(FAILS)} step(s): {FAILS}")
    sys.exit(1)
print("E2E PASS inline-answer-resume")
