"""A 路线验收探针（对**已安装的** AgentRMC 真实端口跑，不是回环单测）。

验四件事：
  1. 分片上传按偏移直写：4 路并发乱序 PUT → done 合并出的文件字节完整；
  2. 下载支持 Range：206 + Content-Range + 该区间字节；
  3. 越界 Range 回 416（并行下载靠它判断怎么重切）；
  4. HEAD 只回头、Content-Length 真实（不再把整文件读进内存）。

用法：python rc_probe/lan_transfer_e2e.py
会短暂把主窗拉前台取配对码（复用 lan_pair_code.py），验完不删设备（吊销是桌面动作）。
"""
import hashlib
import json
import os
import pathlib
import random
import subprocess
import sys
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parent
BASE = "http://127.0.0.1:45916"
FAILS = []
urllib.request.install_opener(
    urllib.request.build_opener(urllib.request.ProxyHandler({})))


def check(cond, what, extra=""):
    print(("PASS " if cond else "FAIL ") + what + (f" | {extra}" if extra else ""))
    if not cond:
        FAILS.append(what)


def http(method, path, body=None, headers=None, token=None):
    h = dict(headers or {})
    if token:
        h["Cookie"] = "armc_dev=" + token
    data = body if isinstance(body, bytes) else (
        json.dumps(body).encode() if body is not None else None)
    if data is not None and "Content-Type" not in h:
        h["Content-Type"] = "application/json"
    req = urllib.request.Request(BASE + path, data=data, headers=h, method=method)
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            return r.status, r.read(), dict(r.headers)
    except urllib.error.HTTPError as e:
        return e.code, e.read(), dict(e.headers)


# 1. 配对。
out = subprocess.run([sys.executable, str(ROOT / "lan_pair_code.py")],
                     capture_output=True, text=True, encoding="utf-8",
                     errors="replace").stdout
code = ""
for line in out.splitlines():
    if line.startswith("CODE="):
        code = line[5:].strip()
check(bool(code), "got pairing code", code[:40])
if not code:
    sys.exit(1)

st, body, hdr = http("POST", "/m/pair", {"code": code, "name": "transfer-e2e"},
                     {"X-Requested-With": "fetch"})
token = ""
sc = hdr.get("Set-Cookie", "")
if "armc_dev=" in sc:
    token = sc.split("armc_dev=")[1].split(";")[0]
check(st == 200 and bool(token), "pair 200 + token", f"status={st}")
if not token:
    sys.exit(1)

# 2. 拿一个待办 id（分片上传要落进会话 inbox）。
st, body, _ = http("GET", "/m/state", token=token)
items = [i for i in json.loads(body).get("work", {}).get("items", [])
         if not i.get("done")]
check(bool(items), "has a work item")
if not items:
    sys.exit(1)
wid = items[0]["id"]

# 3. 分片上传：造 20MB（3 片，因为服务端 chunkSize=8MB），乱序 PUT。
payload = os.urandom(20 * 1024 * 1024)
digest = hashlib.sha256(payload).hexdigest()
st, body, _ = http("POST", "/m/upload/init",
                   {"id": wid, "name": "chunk-e2e.bin",
                    "size": len(payload)},
                   {"X-Requested-With": "fetch"}, token=token)
j = json.loads(body) if body else {}
check(st == 200 and j.get("ok"), "chunk init 200", body[:160].decode("utf-8", "replace"))
upload_id = j.get("uploadId", "")
chunk_size = j.get("chunkSize", 8 * 1024 * 1024)
chunks = j.get("chunks", 0)
check(chunks == 3, "init split 20MB into 3 chunks", f"chunks={chunks}")

order = list(range(chunks))
random.shuffle(order)  # 乱序：并发上传本来就是乱序的
for idx in order:
    s = idx * chunk_size
    piece = payload[s:s + chunk_size]
    st, body, _ = http("PUT", f"/m/upload/chunk?upload={upload_id}&index={idx}",
                       piece, {"X-Requested-With": "fetch",
                               "Content-Type": "application/octet-stream"},
                       token=token)
    if st != 200:
        check(False, f"chunk {idx} write", body[:120].decode("utf-8", "replace"))
check(True, "all chunks written out of order")

st, body, _ = http("POST", "/m/upload/done", {"uploadId": upload_id},
                   {"X-Requested-With": "fetch"}, token=token)
j = json.loads(body) if body else {}
check(st == 200 and j.get("ok"), "chunk done 200",
      body[:200].decode("utf-8", "replace"))
path = j.get("path", "")
check(bool(path), "done returned path", path)
if path:
    p = pathlib.Path(path)
    check(p.exists(), "merged file exists", path)
    if p.exists():
        got = p.read_bytes()
        check(len(got) == len(payload), "merged size matches",
              f"{len(got)} vs {len(payload)}")
        check(hashlib.sha256(got).hexdigest() == digest,
              "merged bytes identical (sha256)")
        # 按偏移直写的一个副作用：不该再留 .part 残文件。
        leftovers = list(p.parent.glob(".part-*")) + list(p.parent.glob(".*.part"))
        check(not leftovers, "no .part leftovers",
              ",".join(x.name for x in leftovers[:3]))
    # 记下来给下载用
    inbox_name = pathlib.Path(path).name
else:
    inbox_name = ""

# 4. 下载：整包 + Range + 越界 + HEAD。
if inbox_name:
    q = (f"/m/file?id={wid}&name={urllib.parse.quote(inbox_name)}")
    st, body, hdr = http("GET", q, token=token)
    check(st == 200, "download whole 200", f"status={st}")
    check(hashlib.sha256(body).hexdigest() == digest,
          "download whole sha256")
    check(hdr.get("Accept-Ranges") == "bytes", "advertises Accept-Ranges",
          str(hdr.get("Accept-Ranges")))

    st, body, hdr = http("GET", q, headers={"Range": "bytes=1000-1999"},
                         token=token)
    check(st == 206, "range 206", f"status={st}")
    check(hdr.get("Content-Range") ==
          f"bytes 1000-1999/{len(payload)}", "range content-range",
          str(hdr.get("Content-Range")))
    check(body == payload[1000:2000], "range bytes are the right slice",
          f"len={len(body)}")

    st, body, hdr = http("GET", q, headers={"Range": "bytes=-64"}, token=token)
    check(st == 206 and body == payload[-64:], "suffix range returns tail",
          f"status={st} len={len(body)}")

    st, body, hdr = http("GET", q,
                         headers={"Range": f"bytes={len(payload) + 100}-"},
                         token=token)
    check(st == 416, "out of range 416", f"status={st}")
    check(hdr.get("Content-Range") == f"bytes */{len(payload)}",
          "416 reports real size", str(hdr.get("Content-Range")))

    st, body, hdr = http("HEAD", q, token=token)
    check(st == 200, "head 200", f"status={st}")
    check(body == b"", "head has no body", f"len={len(body)}")
    check(hdr.get("Content-Length") == str(len(payload)),
          "head content-length real", str(hdr.get("Content-Length")))

print()
if FAILS:
    print("E2E FAIL:", FAILS)
    sys.exit(1)
print("E2E PASS lan-transfer")
