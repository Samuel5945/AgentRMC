"""生成 DSH「产物交付」的测试 fixture（zstd）。

native 只 vendored 解压子集，压缩靠这里（Python zstandard）预生成入库。
产出 native/tests/fixtures/dsh_present.zstd。

日志形状照 2026-12-19 本机真实会话（session-7a53ae51…）抄的，不是编的：
  - 首行 session 事件的 cwd 在**顶层**（不在 data 里）——以前 DSH 的 project 恒空
    就是因为没人读它；
  - present 工具：tool/call 的 arguments.files[].path 是工作区相对路径；
    随后的 deliverables/presented 给绝对路径（反斜杠）；
  - 目录名带全角括号，assistant 正文按 CommonMark 把链接目标用尖括号包住。

用法：python rc_probe/gen_dsh_present_fixture.py
"""
import json
import pathlib

import zstandard

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = ROOT / "native" / "tests" / "fixtures"
OUT.mkdir(parents=True, exist_ok=True)
BASE = 1797680153998
SID = "session-7a53ae51-836b-4ed3-b4c6-84892bf2f317"
CWD = "D:\\githubrepos\\一镜到底主题构建器"
SUB = "产物\\孤峰系列（时钟居中）\\孤峰3D\\宣传片\\双版制作脚本"


def ev(type_, seq, dt, data=None, top=None):
    o = {"type": type_, "seq": seq, "time": BASE + dt}
    if data is not None:
        o["data"] = data
    for k, v in (top or {}).items():
        o[k] = v
    return json.dumps(o, ensure_ascii=False)


def user(seq, dt, mid, text):
    return ev("user/message", seq, dt,
              {"id": mid, "content": [{"type": "text", "text": text}],
               "source": {"kind": "user"}}, {"surfaceOp": "append"})


def assistant(seq, dt, turn, step, mid, text):
    return ev("assistant/message", seq, dt,
              {"turn": turn, "step": step,
               "message": {"id": mid, "role": "assistant",
                           "content": [{"type": "reasoning", "text": "不进聊天页"},
                                       {"type": "text", "text": text}]}},
              {"surfaceOp": "append"})


def presented(seq, dt, turn, call, rels):
    return ev("deliverables/presented", seq, dt,
              {"turn": turn, "callId": call,
               "files": [{"path": CWD + "\\" + r.replace("/", "\\"),
                          "description": "d"} for r in rels]})


def present_call(seq, dt, call, rels):
    return ev("tool/call", seq, dt,
              {"callId": call, "name": "present",
               "arguments": {"files": [{"path": r, "description": "d"}
                                       for r in rels]}})


def tool_result(seq, dt, call):
    return ev("tool/result", seq, dt,
              {"turn": 1, "step": 1,
               "message": {"role": "tool", "source": {"kind": "tool", "callId": call},
                           "toolCallId": call,
                           "content": [{"type": "text", "text": "Presented"}],
                           "isError": False}})


PRE = SUB + "\\预览"
FINAL = SUB + "\\成片"
rels_preview = [PRE + "\\横屏B站版_预览接触表.jpg",
                PRE + "\\录屏段_横屏_1080p.mp4"]
rels_final = [FINAL + "\\孤峰3D_宣传片_横屏B站版_1920x1080.mp4"]
rels_cover = [SUB + "\\封面\\cover_gufeng_daynight_bili_16x9_1920x1080_r02.jpg"]

lines = [
    # 真实形状：会话头在顶层，没有 data 包一层。
    ev("session", 1, 0, None,
       {"version": 4, "id": SID, "createdAt": BASE, "cwd": CWD,
        "isSeeded": False, "delegationDepth": 0, "agentPreset": "standard"}),
    ev("session/title", 3, 5, {"title": "宣传片制作"}),
    user(10, 10, "u1", "继续宣传片的制作"),
    present_call(100, 40000, "call_p1", rels_preview),
    tool_result(101, 40010, "call_p1"),
    presented(102, 40010, 1, "call_p1", rels_preview),
    # 正文：尖括号链接（路径带全角括号）。其中一张与 present 的是同一个文件。
    assistant(1284, 60000, 1, 188, "a1",
              "![横屏B站版预览接触表](<" + CWD + "\\" + rels_preview[0] + ">)\n\n"
              "动态样片：[竖屏录屏段](<" + CWD + "\\" + SUB + "\\预览\\录屏段_竖屏_1080p.mp4>)"),
    user(1400, 90000, "u2", "加了吧那就渲染成片吧"),
    present_call(1500, 130000, "call_p2", rels_final),
    tool_result(1501, 130010, "call_p2"),
    presented(1502, 130012, 4, "call_p2", rels_final),
    assistant(1879, 200000, 4, 74, "a2",
              "深色部分已经补上并渲染完成了。\n\n- [横屏成片](<" + CWD + "\\"
              + rels_final[0] + ">)"),
    # 会话最后一步就是 present（后面还没有正文）：挂到最近一条 assistant 上。
    user(1900, 260000, "u3", "我需要封面"),
    present_call(1928, 290000, "call_p3", rels_cover),
    tool_result(2000, 290012, "call_p3"),
    presented(2001, 290015, 5, "call_p3", rels_cover),
]

data = ("\n".join(lines) + "\n").encode("utf-8")
(OUT / "dsh_present.zstd").write_bytes(zstandard.ZstdCompressor().compress(data))
print("wrote", OUT / "dsh_present.zstd", len(data), "bytes plain")
