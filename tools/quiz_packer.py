#!/usr/bin/env python3
"""
quiz_packer.py — 考公 / 计算机 / 法规题库解析与 MQZ1 二进制打包工具

支持输入格式：
1. 结构化纯文本 (.txt / .md)：
   Q: 题目内容（支持多行）
   A: 选项A
   B: 选项B
   C: 选项C
   D: 选项D
   ANS: A  (多选可写 ABC，判断题可只写 A/B 或 对/错)
   EXP: 解析内容（可选，支持多行）
2. JSON 数组 (.json)：
   [{"q": "...", "options": ["...", "..."], "answer": "A", "explain": "..."}]
3. CSV 表格 (.csv)：
   列名支持：题目/stem, A, B, C, D, 答案/answer, 解析/explain

输出的 MQZ1 二进制格式（与 Web 蓝牙控制台及 E2 固件 mp_quiz.c 100% 字节对齐）：
- Header (40 B, Little-Endian):
  0x00..0x03 : Magic "MQZ1"
  0x04       : version = 1 (u8)
  0x05       : enc = 1 (u8, 1=GB2312, 0=ASCII)
  0x06..0x07 : count (u16 LE, 1..10000)
  0x08..0x0B : total_bytes (u32 LE)
  0x0C..0x0F : payload_crc32 (u32 LE, IEEE CRC-32 of bytes [40..total_bytes))
  0x10..0x23 : title[20] (最多 19B GB2312/ASCII + NUL)
  0x24..0x27 : reserved = 0 (u32 LE)
- Index Table (count × 8 B, starting @ 0x28):
  offset   : u32 LE (题目记录在文件中的绝对字节偏移)
  length   : u16 LE (题目记录字节长度)
  meta     : u8     (bits 0..1: 0=单选 1=多选 2=判断; bits 2..4: 选项个数 2..4)
  ans_mask : u8     (bit0=A, bit1=B, bit2=C, bit3=D)
- Question Record (@ offset):
  stem_len : u16 LE
  opt0_len : u16 LE
  opt1_len : u16 LE
  opt2_len : u16 LE
  opt3_len : u16 LE
  exp_len  : u16 LE
  随后依次紧跟 NUL 结尾字节串：stem, (非空 opt0..opt3), (非空 exp)。
"""

from __future__ import annotations

import argparse
import csv
import json
import re
import struct
import zlib
from dataclasses import dataclass, field
from pathlib import Path

MQZ_MAGIC = b"MQZ1"
MQZ_VERSION = 1
MQZ_ENC_GB2312 = 1
MQZ_HEADER_SIZE = 40
MQZ_INDEX_ENTRY_SIZE = 8

QTYPE_SINGLE = 0
QTYPE_MULTI = 1
QTYPE_JUDGE = 2

# 考公/法规/计算机常见超出 GB2312 或易乱码字符安全映射表
CHAR_NORMALIZE_MAP = str.maketrans(
    {
        "\u00a0": " ",
        "\u2002": " ",
        "\u2003": " ",
        "\u2022": "·",
        "\u2212": "-",
        "\u2013": "-",
        "\u2014": "—",
        "\u3010": "【",
        "\u3011": "】",
        "✓": "对",
        "✔": "对",
        "✗": "错",
        "✘": "错",
    }
)


@dataclass
class QuizItem:
    stem: str
    options: list[str] = field(default_factory=list)
    answer: str = "A"
    explain: str = ""
    qtype: int | None = None


def encode_hzk_gb2312(text: str, max_bytes: int | None = None) -> bytes:
    """将字符串安全编码为严格位于 HZK16 区间 (0xA1..0xF7, 0xA1..0xFE) 与 ASCII 的字节流。"""
    cleaned = text.replace("\r\n", "\n").replace("\r", "\n").translate(CHAR_NORMALIZE_MAP).strip()
    out = bytearray()
    for ch in cleaned:
        code = ord(ch)
        if ch == "\n":
            chunk = b"\n"
        elif 0x20 <= code <= 0x7E:
            chunk = bytes([code])
        elif code < 0x20:
            continue
        else:
            try:
                gb = ch.encode("gb2312")
                if len(gb) == 2 and (0xA1 <= gb[0] <= 0xF7) and (0xA1 <= gb[1] <= 0xFE):
                    chunk = gb
                else:
                    chunk = b"\xa1\xa1"
            except UnicodeEncodeError:
                chunk = b"\xa1\xa1"  # 生僻字用全角空格安全兜底，绝不错位
        if max_bytes is not None and len(out) + len(chunk) > max_bytes:
            break
        out.extend(chunk)
    return bytes(out)


def parse_answer_mask(ans_raw: str, opt_count: int) -> tuple[int, int]:
    """返回 (ans_mask, inferred_qtype)。支持 'A', 'ACD', '对/错/正确/错误/T/F'。"""
    s = ans_raw.strip().upper()
    if s in ("对", "正确", "TRUE", "T", "是", "√"):
        return 0x01, QTYPE_JUDGE
    if s in ("错", "错误", "FALSE", "F", "否", "×"):
        return 0x02, QTYPE_JUDGE

    mask = 0
    for ch in s:
        if ch in "ABCD":
            mask |= 1 << (ord(ch) - ord("A"))
    if mask == 0:
        raise ValueError(f"无法识别的答案标记: {ans_raw!r}")

    bits = bin(mask).count("1")
    if bits > 1:
        qtype = QTYPE_MULTI
    elif opt_count == 2:
        qtype = QTYPE_JUDGE
    else:
        qtype = QTYPE_SINGLE
    return mask, qtype


_RE_Q = re.compile(r"^(?:Q|题目|题干|\d+[\.、\)）])\s*[:：]?\s*(.*)$", re.IGNORECASE)
_RE_OPT = re.compile(r"^([A-D])[\.、:：\s\)）]\s*(.*)$", re.IGNORECASE)
_RE_ANS = re.compile(r"^(?:ANS|ANSWER|答案|正确答案)\s*[:：]\s*(.*)$", re.IGNORECASE)
_RE_EXP = re.compile(r"^(?:EXP|EXPLAIN|解析|答案解析)\s*[:：]\s*(.*)$", re.IGNORECASE)


def parse_txt_questions(content: str) -> list[QuizItem]:
    """解析人类易读的 TXT/Markdown 题库格式。"""
    items: list[QuizItem] = []
    cur_stem: list[str] = []
    cur_opts: dict[str, list[str]] = {}
    cur_ans: str = ""
    cur_exp: list[str] = []
    state: str = "idle"  # idle | stem | opt_X | exp

    def flush_current() -> None:
        nonlocal cur_stem, cur_opts, cur_ans, cur_exp, state
        stem_str = "\n".join(cur_stem).strip()
        if not stem_str:
            return
        opts_list = [
            "\n".join(cur_opts[k]).strip()
            for k in ("A", "B", "C", "D")
            if k in cur_opts and "\n".join(cur_opts[k]).strip()
        ]
        if not opts_list and cur_ans.strip() in ("对", "错", "正确", "错误", "T", "F", "√", "×"):
            opts_list = ["正确", "错误"]
        if len(opts_list) < 2:
            raise ValueError(f"题目缺少有效选项（至少 2 个）: {stem_str[:30]}")
        if not cur_ans.strip():
            raise ValueError(f"题目缺少 ANS/答案 行: {stem_str[:30]}")
        items.append(
            QuizItem(
                stem=stem_str,
                options=opts_list[:4],
                answer=cur_ans.strip(),
                explain="\n".join(cur_exp).strip(),
            )
        )
        cur_stem = []
        cur_opts = {}
        cur_ans = ""
        cur_exp = []
        state = "idle"

    for raw_line in content.replace("\r\n", "\n").split("\n"):
        line = raw_line.strip()
        if not line:
            if state == "exp" and cur_ans:
                continue
            continue
        if line.startswith("---") or line.startswith("==="):
            flush_current()
            continue

        m_ans = _RE_ANS.match(line)
        if m_ans:
            cur_ans = m_ans.group(1).strip()
            state = "after_ans"
            continue

        m_exp = _RE_EXP.match(line)
        if m_exp:
            cur_exp = [m_exp.group(1).strip()] if m_exp.group(1).strip() else []
            state = "exp"
            continue

        m_opt = _RE_OPT.match(line)
        if m_opt and state in ("stem", "opt_A", "opt_B", "opt_C", "opt_D"):
            key = m_opt.group(1).upper()
            cur_opts[key] = [m_opt.group(2).strip()]
            state = f"opt_{key}"
            continue

        m_q = _RE_Q.match(line)
        if m_q and (state in ("idle", "after_ans", "exp") or cur_ans):
            if cur_stem:
                flush_current()
            cur_stem = [m_q.group(1).strip()] if m_q.group(1).strip() else []
            state = "stem"
            continue

        # 续行拼接
        if state == "idle":
            cur_stem = [line]
            state = "stem"
        elif state == "stem":
            cur_stem.append(line)
        elif state.startswith("opt_"):
            cur_opts[state[-1]].append(line)
        elif state == "exp":
            cur_exp.append(line)

    if cur_stem:
        flush_current()
    return items


def load_questions_from_file(path: Path) -> list[QuizItem]:
    suffix = path.suffix.lower()
    raw_text = path.read_text(encoding="utf-8-sig")
    if suffix == ".json":
        data = json.loads(raw_text)
        out: list[QuizItem] = []
        for row in data:
            opts = row.get("options") or [
                row[k] for k in ("A", "B", "C", "D") if k in row and str(row[k]).strip()
            ]
            out.append(
                QuizItem(
                    stem=str(row.get("q") or row.get("stem") or row.get("question") or ""),
                    options=[str(x) for x in opts[:4]],
                    answer=str(row.get("answer") or row.get("ans") or "A"),
                    explain=str(row.get("explain") or row.get("exp") or ""),
                )
            )
        return out
    if suffix == ".csv":
        reader = csv.DictReader(raw_text.splitlines())
        out = []
        for row in reader:
            stem = (row.get("题目") or row.get("题干") or row.get("stem") or row.get("question") or "").strip()
            if not stem:
                continue
            opts = [
                (row.get(k) or "").strip()
                for k in ("A", "B", "C", "D")
                if (row.get(k) or "").strip()
            ]
            ans = (row.get("答案") or row.get("answer") or row.get("ans") or "A").strip()
            exp = (row.get("解析") or row.get("explain") or row.get("exp") or "").strip()
            out.append(QuizItem(stem=stem, options=opts, answer=ans, explain=exp))
        return out
    return parse_txt_questions(raw_text)


def pack_mqz1(title: str, items: list[QuizItem]) -> bytes:
    """将题目列表打包为 MQZ1 二进制字节流。"""
    if not items:
        raise ValueError("题库为空，至少需要 1 道题")
    if len(items) > 10000:
        raise ValueError(f"单套题库上限 10000 题，当前 {len(items)} 题")

    title_gb = encode_hzk_gb2312(title or "未命名题库", max_bytes=19)
    if len(title_gb) < 2:
        title_gb = (title_gb + b"  ")[:2]
    title_padded = title_gb.ljust(20, b"\x00")

    count = len(items)
    records_start = MQZ_HEADER_SIZE + count * MQZ_INDEX_ENTRY_SIZE

    index_buf = bytearray()
    records_buf = bytearray()

    for item in items:
        opt_count = len(item.options)
        if opt_count < 2 or opt_count > 4:
            raise ValueError(f"选项数量必须在 2..4 之间: {item.stem[:24]}")
        ans_mask, inferred_qtype = parse_answer_mask(item.answer, opt_count)
        qtype = item.qtype if item.qtype is not None else inferred_qtype

        stem_b = encode_hzk_gb2312(item.stem, max_bytes=1200)
        opts_b = [
            encode_hzk_gb2312(item.options[i], max_bytes=400) if i < opt_count else b""
            for i in range(4)
        ]
        exp_b = encode_hzk_gb2312(item.explain, max_bytes=1600) if item.explain.strip() else b""

        rec = bytearray()
        rec.extend(struct.pack(
            "<6H",
            len(stem_b),
            len(opts_b[0]),
            len(opts_b[1]),
            len(opts_b[2]),
            len(opts_b[3]),
            len(exp_b),
        ))
        rec.extend(stem_b + b"\x00")
        for ob in opts_b:
            if len(ob) > 0:
                rec.extend(ob + b"\x00")
        if len(exp_b) > 0:
            rec.extend(exp_b + b"\x00")

        rec_off = records_start + len(records_buf)
        rec_len = len(rec)
        meta = (qtype & 0x03) | ((opt_count & 0x07) << 2)
        index_buf.extend(struct.pack("<IHBB", rec_off, rec_len, meta, ans_mask))
        records_buf.extend(rec)

    body = bytes(index_buf) + bytes(records_buf)
    total_bytes = MQZ_HEADER_SIZE + len(body)
    crc32 = zlib.crc32(body) & 0xFFFFFFFF

    header = struct.pack(
        "<4sBBHII20sI",
        MQZ_MAGIC,
        MQZ_VERSION,
        MQZ_ENC_GB2312,
        count,
        total_bytes,
        crc32,
        title_padded,
        0,
    )
    assert len(header) == MQZ_HEADER_SIZE
    return header + body


def inspect_mqz1(blob: bytes) -> dict:
    """校验并反解析 MQZ1 二进制包摘要，用于单元测试与包体核验。"""
    if len(blob) < MQZ_HEADER_SIZE:
        raise ValueError("文件过短，不是合法的 MQZ1 题库")
    magic, ver, enc, count, total_bytes, crc32, title_raw, _ = struct.unpack(
        "<4sBBHII20sI", blob[:MQZ_HEADER_SIZE]
    )
    if magic != MQZ_MAGIC:
        raise ValueError(f"魔数不匹配: {magic!r}")
    if total_bytes != len(blob):
        raise ValueError(f"长度不匹配: header={total_bytes}, actual={len(blob)}")
    calc_crc = zlib.crc32(blob[MQZ_HEADER_SIZE:]) & 0xFFFFFFFF
    if calc_crc != crc32:
        raise ValueError(f"CRC32 校验失败: 0x{calc_crc:08X} != 0x{crc32:08X}")
    title = title_raw.split(b"\x00", 1)[0].decode("gb2312", errors="replace")
    return {
        "version": ver,
        "enc": enc,
        "count": count,
        "total_bytes": total_bytes,
        "crc32": f"0x{crc32:08X}",
        "title": title,
    }


def main() -> None:
    ap = argparse.ArgumentParser(description="喵喵机 E2/E2S 考公/计算机/法规题库打包工具 (MQZ1)")
    ap.add_argument("input", type=Path, help="输入题库文件 (.txt / .md / .json / .csv)")
    ap.add_argument("-o", "--output", type=Path, default=None, help="输出 .mqz.bin 路径")
    ap.add_argument("-t", "--title", type=str, default="", help="设备端显示的题库标题（最多 9 个汉字/19 字节）")
    args = ap.parse_args()

    items = load_questions_from_file(args.input)
    title = args.title.strip() or args.input.stem
    blob = pack_mqz1(title, items)
    info = inspect_mqz1(blob)

    out_path = args.output or args.input.with_suffix(".mqz.bin")
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(blob)
    print(
        f"[OK] 已打包题库《{info['title']}》: 共 {info['count']} 题, "
        f"{info['total_bytes']} B, CRC32={info['crc32']} -> {out_path}"
    )


if __name__ == "__main__":
    main()
