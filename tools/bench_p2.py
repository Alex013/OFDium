#!/usr/bin/env python3
"""OFDium P2 性能基准脚本（Windows x64，仅 Python 标准库）。

用法：
    python tools/bench_p2.py --cli PATH --out DIR
    python tools/bench_p2.py --cli PATH --out DIR --only deep_clip,vector_ir_fallback

默认用例（均为 AUTO 模式、真实 CLI 子进程）：
    corpus_5m           corpus/5M.pdf（943 页矢量文字，期望全部 vector、无回退）
    corpus_30m          corpus/30M.pdf（2143 页矢量文字，期望全部 vector、无回退）
    deep_clip           脚本生成：192 层嵌套裁剪，每层一个 q + 4 个矩形子路径 + W n，
                        最后绘制 1 个矩形。深度低于 P2 上限 256（src/capture_clip.h），
                        节点数 192、累计路径命令 192*20=3840（远低于 32768/262144）；
                        旧版每次压栈复制整个裁剪栈（平方开销），新版按父索引共享。
    vector_ir_fallback  脚本生成：60000 个矢量矩形后经 /BM /Multiply 触发 BLEND_MODE，
                        AUTO 整页光栅回退；新版在 AUTO 渲染前释放失效矢量载荷。

实测口径：
    wall time：time.perf_counter()，从 Popen 前到子进程退出（约 1ms 轮询等待）；
               不包含样本生成、预热、报告/产出校验与 SHA-256 计算。
    峰值内存：Win32 GetProcessMemoryInfo（psapi）的 PROCESS_MEMORY_COUNTERS.
               PeakWorkingSetSize，在 CLI 子进程退出后经进程句柄查询一次；
               是内核维护的真实峰值，不是定时采样。单位 MB=1024*1024 字节。
    CLI 不派生子进程；因此进程峰值即整次转换峰值。每个用例运行一次，另有
    一次不计入正式用例的预热。输出仅写入 --out 指定的 build/ 下新目录；
    该目录不得是 build 本身或已存在的非空目录，避免覆盖既有基线。
    缺少 CLI/输入/产出、报告校验失败或峰值测量失败一律判失败并非 0 退出。
"""
from __future__ import annotations

import argparse
import ctypes
import hashlib
import json
import os
import platform
import re
import subprocess
import sys
import time
import zipfile
from collections import Counter
from ctypes import wintypes
from datetime import datetime
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
BUILD_ROOT = (REPO_ROOT / "build").resolve()
SCHEMA = "ofdium.bench_p2/1"

# 与 src/capture_clip.h 的 D-53 裁剪预算对齐；样本必须严格低于上限。
CLIP_PATH_LIMIT_DEPTH = 256
CLIP_PATH_LIMIT_NODES = 32768
CLIP_PATH_LIMIT_PATH_CMDS = 262144
CLIP_DEPTH = 192
CLIP_RECTS_PER_LEVEL = 4
CLIP_CMDS_PER_RECT = 5  # M + 3*L + C
CLIP_PAGE_PT = 200
CLIP_EXPECTED_PATH_CMDS = CLIP_DEPTH * CLIP_RECTS_PER_LEVEL * CLIP_CMDS_PER_RECT

VECTOR_IR_PATHS = 60000
VECTOR_IR_PAGE_PT = 200
MAX_OPS_PER_PAGE_DEFAULT = 2000000
FALLBACK_REASON = "BLEND_MODE"

CORPUS_5M_PAGES = 943
CORPUS_30M_PAGES = 2143

PAGE_ENTRY_RE = re.compile(r"^Doc_0/Pages/Page_(\d+)/Content\.xml$")


class BenchError(RuntimeError):
    """参数、环境或目录约束不满足。"""


class PROCESS_MEMORY_COUNTERS(ctypes.Structure):
    _fields_ = [
        ("cb", wintypes.DWORD),
        ("PageFaultCount", wintypes.DWORD),
        ("PeakWorkingSetSize", ctypes.c_size_t),
        ("WorkingSetSize", ctypes.c_size_t),
        ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
        ("QuotaPagedPoolUsage", ctypes.c_size_t),
        ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
        ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
        ("PagefileUsage", ctypes.c_size_t),
        ("PeakPagefileUsage", ctypes.c_size_t),
    ]


_GET_PROCESS_MEMORY_INFO = None


def get_process_memory_info():
    """延迟加载 psapi.GetProcessMemoryInfo 并固定参数/返回类型。"""
    global _GET_PROCESS_MEMORY_INFO
    if _GET_PROCESS_MEMORY_INFO is None:
        psapi = ctypes.WinDLL("psapi", use_last_error=True)
        fn = psapi.GetProcessMemoryInfo
        fn.argtypes = [wintypes.HANDLE, ctypes.POINTER(PROCESS_MEMORY_COUNTERS), wintypes.DWORD]
        fn.restype = wintypes.BOOL
        _GET_PROCESS_MEMORY_INFO = fn
    return _GET_PROCESS_MEMORY_INFO


def query_peak_working_set(proc: subprocess.Popen) -> int:
    """在子进程退出后、wait() 关闭句柄前读取其真实 PeakWorkingSetSize。"""
    handle = getattr(proc, "_handle", None)
    if handle is None:
        raise RuntimeError("当前 Python 未提供 subprocess.Popen._handle，无法测量 PeakWorkingSetSize")
    counters = PROCESS_MEMORY_COUNTERS()
    counters.cb = ctypes.sizeof(counters)
    ok = get_process_memory_info()(
        wintypes.HANDLE(int(handle)), ctypes.byref(counters), counters.cb
    )
    if not ok:
        err = ctypes.get_last_error()
        raise OSError(f"GetProcessMemoryInfo 失败（winerror={err}）")
    peak = int(counters.PeakWorkingSetSize)
    if peak <= 0:
        raise RuntimeError(f"PeakWorkingSetSize 非法: {peak}")
    return peak


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as stream:
        while True:
            chunk = stream.read(1024 * 1024)
            if not chunk:
                break
            digest.update(chunk)
    return digest.hexdigest()


def write_text_lf(path: Path, text: str) -> None:
    """UTF-8 无 BOM、LF 换行、末尾保留换行。"""
    if not text.endswith("\n"):
        text += "\n"
    with open(path, "w", encoding="utf-8", newline="\n") as stream:
        stream.write(text)


def add_check(checks: list, name: str, ok: bool, detail: str = "") -> bool:
    checks.append({"name": name, "ok": bool(ok), "detail": detail})
    return bool(ok)


def build_pdf(content: bytes, resources: str = "<< >>", width: int = 200, height: int = 200) -> bytes:
    """构造单页最小 PDF（未压缩内容流、确定性字节），供生成裁剪/回退样本。"""
    content = content if content.endswith(b"\n") else content + b"\n"
    objects = [
        b"<< /Type /Catalog /Pages 2 0 R >>",
        b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        (
            f"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 {width} {height}] "
            f"/Resources {resources} /Contents 4 0 R >>"
        ).encode("ascii"),
        b"<< /Length " + str(len(content)).encode("ascii") + b" >>\nstream\n" + content + b"endstream",
    ]
    out = bytearray(b"%PDF-1.4\n%\xe2\xe3\xcf\xd3\n")
    offsets = []
    for index, obj in enumerate(objects, 1):
        offsets.append(len(out))
        out += f"{index} 0 obj\n".encode("ascii") + obj + b"\nendobj\n"
    xref_pos = len(out)
    out += f"xref\n0 {len(objects) + 1}\n0000000000 65535 f \n".encode("ascii")
    for offset in offsets:
        out += f"{offset:010d} 00000 n \n".encode("ascii")
    out += (
        f"trailer\n<< /Size {len(objects) + 1} /Root 1 0 R >>\nstartxref\n{xref_pos}\n%%EOF\n"
    ).encode("ascii")
    return bytes(out)


def make_warmup_pdf() -> bytes:
    return build_pdf(b"0.2 0.4 0.8 rg 10 10 80 80 re f", width=100, height=100)


def make_deep_clip_pdf() -> bytes:
    """192 层嵌套裁剪：每层一个 q、4 个矩形子路径、W n；末尾画 1 个矩形后统一 Q。"""
    if not (0 < CLIP_DEPTH < CLIP_PATH_LIMIT_DEPTH):
        raise BenchError(f"CLIP_DEPTH={CLIP_DEPTH} 必须严格小于裁剪深度上限 {CLIP_PATH_LIMIT_DEPTH}")
    if CLIP_DEPTH > CLIP_PATH_LIMIT_NODES:
        raise BenchError(f"CLIP_DEPTH={CLIP_DEPTH} 超过每页裁剪节点上限 {CLIP_PATH_LIMIT_NODES}")
    if CLIP_EXPECTED_PATH_CMDS > CLIP_PATH_LIMIT_PATH_CMDS:
        raise BenchError(
            f"累计裁剪路径命令 {CLIP_EXPECTED_PATH_CMDS} 超过每页上限 {CLIP_PATH_LIMIT_PATH_CMDS}"
        )
    page = CLIP_PAGE_PT
    slot = (page - 10) // CLIP_RECTS_PER_LEVEL
    rect_w = max(1, slot - 2)
    content = bytearray()
    for _ in range(CLIP_DEPTH):
        content += b"q "
        for j in range(CLIP_RECTS_PER_LEVEL):
            x = 1 + j * slot
            content += f"{x} 1 {rect_w} {page - 10} re ".encode("ascii")
        content += b"W n "
    content += b"0.8 0.1 0.1 rg 0 0 200 200 re f "
    content += b"Q " * CLIP_DEPTH
    content += b"\n"
    return build_pdf(bytes(content), width=page, height=page)


def make_vector_ir_fallback_pdf() -> bytes:
    """60000 个矢量矩形后经 /BM /Multiply 触发 BLEND_MODE 整页回退。"""
    if VECTOR_IR_PATHS >= MAX_OPS_PER_PAGE_DEFAULT:
        raise BenchError(
            f"VECTOR_IR_PATHS={VECTOR_IR_PATHS} 不得达到每页图元预算 {MAX_OPS_PER_PAGE_DEFAULT}"
        )
    page = VECTOR_IR_PAGE_PT
    span = page - 8
    content = bytearray(b"0.2 0.4 0.8 rg\n")
    for i in range(VECTOR_IR_PATHS):
        x = (i * 37) % span
        y = (i * 53) % span
        content += f"{x} {y} 6 6 re f\n".encode("ascii")
    content += b"q /GS0 gs 1 0 0 rg 20 20 80 80 re f Q\n"
    resources = "<< /ExtGState << /GS0 << /Type /ExtGState /BM /Multiply >> >> >>"
    return build_pdf(bytes(content), resources=resources, width=page, height=page)


def make_case_specs() -> list:
    return [
        {
            "name": "corpus_5m",
            "kind": "corpus",
            "pdf": REPO_ROOT / "corpus" / "5M.pdf",
            "expected_pages": CORPUS_5M_PAGES,
            "expected_mode": "vector",
            "expected_page_reasons": [],
            "expected_reason_counts": {},
            "expected_summary_counts": {"vector": CORPUS_5M_PAGES},
            "output_kind": "corpus",
            "params": {"expected_pages": CORPUS_5M_PAGES},
        },
        {
            "name": "corpus_30m",
            "kind": "corpus",
            "pdf": REPO_ROOT / "corpus" / "30M.pdf",
            "expected_pages": CORPUS_30M_PAGES,
            "expected_mode": "vector",
            "expected_page_reasons": [],
            "expected_reason_counts": {},
            "expected_summary_counts": {"vector": CORPUS_30M_PAGES},
            "output_kind": "corpus",
            "params": {"expected_pages": CORPUS_30M_PAGES},
        },
        {
            "name": "deep_clip",
            "kind": "generated",
            "generator": make_deep_clip_pdf,
            "expected_pages": 1,
            "expected_mode": "vector",
            "expected_page_reasons": [],
            "expected_reason_counts": {},
            "expected_summary_counts": {"vector": 1},
            "output_kind": "deep_clip",
            "params": {
                "clip_depth": CLIP_DEPTH,
                "rects_per_level": CLIP_RECTS_PER_LEVEL,
                "path_cmds_per_level": CLIP_RECTS_PER_LEVEL * CLIP_CMDS_PER_RECT,
                "total_path_cmds": CLIP_EXPECTED_PATH_CMDS,
                "limit_depth": CLIP_PATH_LIMIT_DEPTH,
                "limit_nodes": CLIP_PATH_LIMIT_NODES,
                "limit_path_cmds": CLIP_PATH_LIMIT_PATH_CMDS,
            },
        },
        {
            "name": "vector_ir_fallback",
            "kind": "generated",
            "generator": make_vector_ir_fallback_pdf,
            "expected_pages": 1,
            "expected_mode": "raster_fallback",
            "expected_page_reasons": [FALLBACK_REASON],
            "expected_reason_counts": {FALLBACK_REASON: 1},
            "expected_summary_counts": {"raster_fallback": 1},
            "output_kind": "vector_ir_fallback",
            "params": {
                "vector_paths": VECTOR_IR_PATHS,
                "page_pt": VECTOR_IR_PAGE_PT,
                "trigger": "ExtGState /BM /Multiply -> BLEND_MODE",
                "max_ops_per_page": MAX_OPS_PER_PAGE_DEFAULT,
            },
        },
    ]


def is_windows_x64() -> bool:
    return sys.platform == "win32" and sys.maxsize > 2**32


def resolve_cli(cli_arg: str) -> Path:
    path = Path(cli_arg)
    if not path.is_file():
        raise BenchError(f"--cli 不存在或不是文件: {cli_arg}")
    return path.resolve()


def resolve_out_dir(out_arg: str) -> Path:
    out = Path(out_arg).resolve()
    try:
        rel = out.relative_to(BUILD_ROOT)
    except ValueError as exc:
        raise BenchError(f"--out 必须位于仓库 build/ 目录下: {out}") from exc
    if rel == Path("."):
        raise BenchError("--out 不能直接指向 build 目录本身，请指定新的子目录")
    if out.exists():
        if not out.is_dir():
            raise BenchError(f"--out 已存在且不是目录: {out}")
        if any(out.iterdir()):
            raise BenchError(f"--out 已存在且非空，拒绝覆盖既有基线: {out}")
    return out


def select_cases(specs: list, only_values: list) -> tuple:
    only_names = []
    for item in only_values:
        for part in item.split(","):
            name = part.strip()
            if name:
                only_names.append(name)
    if not only_names:
        return specs, []
    known = {spec["name"] for spec in specs}
    unknown = sorted({name for name in only_names if name not in known})
    if unknown:
        raise BenchError(f"--only 含未知用例: {', '.join(unknown)}；可选: {', '.join(sorted(known))}")
    wanted = set(only_names)
    selected = [spec for spec in specs if spec["name"] in wanted]
    return selected, sorted(wanted)


def cli_descriptor(cli: Path) -> dict:
    info = {
        "path": str(cli),
        "bytes": cli.stat().st_size,
        "sha256": sha256_file(cli),
    }
    dll_info = None
    try:
        for entry in cli.parent.iterdir():
            if entry.is_file() and entry.name.lower() == "ofdium.dll":
                dll_info = {
                    "path": str(entry.resolve()),
                    "bytes": entry.stat().st_size,
                    "sha256": sha256_file(entry),
                }
                break
    except OSError:
        dll_info = None
    info["sibling_ofdium_dll"] = dll_info
    return info


def run_cli_measured(cli: Path, args: list, stdout_path: Path, stderr_path: Path) -> dict:
    """运行 CLI 一次：wall time 到退出，退出后查询真实 PeakWorkingSetSize。"""
    command = [str(cli)] + [str(a) for a in args]
    result = {
        "command": command,
        "wall_time_s": None,
        "peak_working_set_bytes": None,
        "peak_working_set_mb": None,
        "exit_code": None,
        "spawn_error": None,
        "peak_error": None,
    }
    out_stream = None
    err_stream = None
    try:
        out_stream = open(stdout_path, "wb")
        err_stream = open(stderr_path, "wb")
    except OSError as exc:
        if out_stream is not None:
            out_stream.close()
        if err_stream is not None:
            err_stream.close()
        result["spawn_error"] = f"无法创建日志文件: {exc}"
        return result
    try:
        start = time.perf_counter()
        try:
            proc = subprocess.Popen(command, stdout=out_stream, stderr=err_stream)
        except OSError as exc:
            result["spawn_error"] = f"Popen 失败: {exc}"
            return result
        while proc.poll() is None:
            time.sleep(0.001)
        end = time.perf_counter()
        result["wall_time_s"] = round(end - start, 6)
        try:
            peak = query_peak_working_set(proc)
            result["peak_working_set_bytes"] = peak
            result["peak_working_set_mb"] = round(peak / 1048576.0, 3)
        except Exception as exc:  # 测量失败必须显式失败，不能以 0 冒充成功
            result["peak_error"] = str(exc)
        result["exit_code"] = proc.wait()
    finally:
        out_stream.close()
        err_stream.close()
    return result


def validate_report(report_path: Path, spec: dict, checks: list) -> dict:
    meta = {"path": str(report_path), "exists": False}
    if not report_path.is_file():
        add_check(checks, "report_exists", False, f"缺少侧车报告: {report_path}")
        return meta
    add_check(checks, "report_exists", True, str(report_path))
    meta["exists"] = True
    try:
        report = json.loads(report_path.read_text(encoding="utf-8"))
    except Exception as exc:
        add_check(checks, "report_valid_json", False, str(exc))
        return meta
    if not isinstance(report, dict):
        add_check(checks, "report_valid_json", False, "报告顶层不是 JSON 对象")
        return meta
    add_check(checks, "report_valid_json", True)

    expected = spec["expected_pages"]
    meta["schema"] = report.get("schema")
    add_check(checks, "report_schema", report.get("schema") == "ofdium.report/1", f"schema={report.get('schema')!r}")
    result = report.get("result") or {}
    meta["result"] = {
        "error": result.get("error"),
        "error_code": result.get("error_code"),
    }
    add_check(
        checks,
        "report_result_ok",
        result.get("error_code") == 0 and result.get("error") == "OK",
        f"error={result.get('error')!r} code={result.get('error_code')!r}",
    )
    options = report.get("options") or {}
    meta["options_mode"] = options.get("mode")
    add_check(checks, "report_options_mode_auto", options.get("mode") == "auto", f"mode={options.get('mode')!r}")

    inp = report.get("input") or {}
    add_check(
        checks,
        "report_input_page_count",
        inp.get("page_count") == expected,
        f"actual={inp.get('page_count')} expected={expected}",
    )
    add_check(
        checks,
        "report_selected_pages",
        inp.get("selected_pages") == expected and inp.get("first_page") == 1 and inp.get("last_page") == expected,
        f"selected={inp.get('selected_pages')} range={inp.get('first_page')}-{inp.get('last_page')}",
    )
    out = report.get("output") or {}
    meta["byte_size"] = out.get("byte_size")
    meta["pages_written"] = out.get("pages_written")
    add_check(
        checks,
        "report_output_pages_written",
        out.get("pages_written") == expected,
        f"actual={out.get('pages_written')} expected={expected}",
    )
    add_check(
        checks,
        "report_output_byte_size_positive",
        isinstance(out.get("byte_size"), int) and out.get("byte_size") > 0,
        f"byte_size={out.get('byte_size')!r}",
    )

    summary = report.get("summary") or {}
    meta["summary"] = summary
    pages = report.get("pages")
    if not isinstance(pages, list):
        add_check(checks, "report_pages_list", False, "pages 缺失或不是数组")
        return meta
    add_check(checks, "report_pages_list", True)
    meta["pages_len"] = len(pages)
    add_check(checks, "report_pages_count", len(pages) == expected, f"len={len(pages)} expected={expected}")
    add_check(
        checks,
        "report_summary_pages_total",
        summary.get("pages_total") == expected and summary.get("pages_total") == len(pages),
        f"pages_total={summary.get('pages_total')} len={len(pages)}",
    )

    seq_bad = [
        i for i, page in enumerate(pages)
        if not isinstance(page, dict) or page.get("index") != i or page.get("source_page") != i + 1
    ]
    add_check(checks, "report_pages_sequence", not seq_bad, f"bad_count={len(seq_bad)} first={seq_bad[:5]}")

    expected_mode = spec["expected_mode"]
    bad_modes = [
        (i, page.get("mode") if isinstance(page, dict) else None)
        for i, page in enumerate(pages)
        if not isinstance(page, dict) or page.get("mode") != expected_mode
    ]
    add_check(
        checks,
        "report_page_modes",
        not bad_modes,
        f"expected={expected_mode} mismatches={len(bad_modes)} first={bad_modes[:3]}",
    )
    mode_counts = Counter(page.get("mode") for page in pages if isinstance(page, dict))
    meta["page_mode_counts"] = dict(mode_counts)

    expected_page_reasons = spec["expected_page_reasons"]
    bad_reasons = []
    reason_counts = Counter()
    for i, page in enumerate(pages):
        if not isinstance(page, dict):
            bad_reasons.append((i, None))
            continue
        reasons = page.get("fallback_reasons")
        if reasons != expected_page_reasons:
            bad_reasons.append((i, reasons))
        if isinstance(reasons, list):
            for reason in sorted(set(reasons)):
                reason_counts[reason] += 1
    add_check(
        checks,
        "report_page_fallback_reasons",
        not bad_reasons,
        f"expected={expected_page_reasons} mismatches={len(bad_reasons)} first={bad_reasons[:3]}",
    )
    expected_reason_counts = spec["expected_reason_counts"]
    add_check(
        checks,
        "report_summary_fallback_reason_counts",
        summary.get("fallback_reason_counts") == expected_reason_counts,
        f"actual={summary.get('fallback_reason_counts')} expected={expected_reason_counts}",
    )
    add_check(
        checks,
        "report_reason_counts_consistent",
        dict(reason_counts) == expected_reason_counts,
        f"computed={dict(reason_counts)} expected={expected_reason_counts}",
    )

    expected_summary_counts = spec["expected_summary_counts"]
    summary_fields = (
        ("pages_vector", "vector"),
        ("pages_raster_fallback", "raster_fallback"),
        ("pages_raster_forced", "raster_forced"),
    )
    for field, mode in summary_fields:
        expected_count = expected_summary_counts.get(mode, 0)
        actual_count = sum(1 for page in pages if isinstance(page, dict) and page.get("mode") == mode)
        add_check(
            checks,
            f"report_summary_{field}",
            summary.get(field) == expected_count and actual_count == expected_count,
            f"report={summary.get(field)} pages={actual_count} expected={expected_count}",
        )

    grades = summary.get("grade_counts")
    grade_ok = (
        isinstance(grades, dict)
        and all(key in grades and isinstance(grades[key], int) for key in ("A", "B", "C", "D"))
        and sum(grades[key] for key in ("A", "B", "C", "D")) == expected
    )
    add_check(checks, "report_grade_counts", grade_ok, f"actual={grades} expected_sum={expected}")
    if expected_mode == "vector":
        add_check(
            checks,
            "report_vector_no_grade_cd",
            grade_ok and grades["C"] == 0 and grades["D"] == 0,
            f"grades={grades}",
        )
        bad_grades = [
            (i, page.get("grade") if isinstance(page, dict) else None)
            for i, page in enumerate(pages)
            if not isinstance(page, dict) or page.get("grade") not in ("A", "B")
        ]
        add_check(
            checks,
            "report_vector_page_grades",
            not bad_grades,
            f"mismatches={len(bad_grades)} first={bad_grades[:3]}",
        )
    else:
        add_check(
            checks,
            "report_fallback_grade_c",
            grade_ok and grades["A"] == 0 and grades["B"] == 0 and grades["C"] == 1 and grades["D"] == 0,
            f"grades={grades}",
        )
        first = pages[0] if len(pages) == 1 and isinstance(pages[0], dict) else {}
        meta["first_page"] = first
        objs = first.get("objects") or {}
        add_check(
            checks,
            "report_fallback_page_details",
            first.get("grade") == "C"
            and isinstance(first.get("raster_dpi"), int)
            and first.get("raster_dpi", 0) > 0
            and objs.get("images") == 1
            and objs.get("paths") == 0
            and objs.get("text") == 0
            and objs.get("shadings") == 0
            and objs.get("clips") == 0,
            f"grade={first.get('grade')} dpi={first.get('raster_dpi')} objects={objs}",
        )

    if spec["output_kind"] == "deep_clip":
        first = pages[0] if len(pages) == 1 and isinstance(pages[0], dict) else {}
        meta["first_page"] = first
        objs = first.get("objects") or {}
        add_check(
            checks,
            "report_deep_clip_objects",
            first.get("mode") == "vector"
            and first.get("raster_dpi") == 0
            and objs.get("clips") == CLIP_DEPTH
            and objs.get("paths") == 1
            and objs.get("text") == 0
            and objs.get("images") == 0
            and objs.get("shadings") == 0,
            f"objects={objs} expected_clips={CLIP_DEPTH}",
        )
    return meta


def validate_output(ofd_path: Path, spec: dict, checks: list, report_meta: dict) -> dict:
    info = {"path": str(ofd_path), "exists": False}
    if not ofd_path.is_file():
        add_check(checks, "output_exists", False, f"缺少 OFD 产出: {ofd_path}")
        return info
    info["exists"] = True
    size = ofd_path.stat().st_size
    info["bytes"] = size
    info["sha256"] = sha256_file(ofd_path)
    add_check(checks, "output_exists", True, str(ofd_path))
    add_check(checks, "output_nonempty", size > 0, f"bytes={size}")
    report_size = report_meta.get("byte_size")
    if report_size is not None:
        add_check(
            checks,
            "output_size_matches_report",
            size == report_size,
            f"file={size} report={report_size}",
        )

    names = []
    try:
        with zipfile.ZipFile(ofd_path) as archive:
            names = archive.namelist()
            archive.read("OFD.xml")
    except Exception as exc:
        add_check(checks, "output_zip_valid", False, str(exc))
        return info
    add_check(checks, "output_zip_valid", True, "可打开且可读 OFD.xml")
    required_ok = "OFD.xml" in names and "Doc_0/Document.xml" in names
    add_check(checks, "output_required_entries", required_ok, "需要 OFD.xml 与 Doc_0/Document.xml")

    page_entries = sorted(
        int(match.group(1))
        for name in names
        if (match := PAGE_ENTRY_RE.match(name)) is not None
    )
    expected_pages = spec["expected_pages"]
    info["page_entries"] = len(page_entries)
    add_check(
        checks,
        "output_page_entries",
        page_entries == list(range(expected_pages)),
        f"entries={len(page_entries)} expected={expected_pages}",
    )

    if spec["output_kind"] == "deep_clip":
        try:
            with zipfile.ZipFile(ofd_path) as archive:
                content = archive.read("Doc_0/Pages/Page_0/Content.xml").decode("utf-8", errors="replace")
            clip_count = content.count("<ofd:Clip>")
            path_objects = content.count("<ofd:PathObject")
            info["clip_count"] = clip_count
            info["path_objects"] = path_objects
            add_check(
                checks,
                "output_clip_count",
                clip_count == CLIP_DEPTH,
                f"clips={clip_count} expected={CLIP_DEPTH}",
            )
            add_check(
                checks,
                "output_path_object_count",
                path_objects == 1,
                f"path_objects={path_objects} expected=1",
            )
        except Exception as exc:
            add_check(checks, "output_deep_clip_content", False, str(exc))

    if spec["output_kind"] == "vector_ir_fallback":
        try:
            with zipfile.ZipFile(ofd_path) as archive:
                content = archive.read("Doc_0/Pages/Page_0/Content.xml").decode("utf-8", errors="replace")
            image_entries = [name for name in names if name.startswith("Doc_0/Res/image_")]
            has_image = "<ofd:ImageObject" in content
            has_path = "<ofd:PathObject" in content
            info["image_entries"] = len(image_entries)
            add_check(
                checks,
                "output_fallback_image",
                has_image and not has_path and len(image_entries) >= 1,
                f"image_object={has_image} path_object={has_path} image_entries={len(image_entries)}",
            )
        except Exception as exc:
            add_check(checks, "output_fallback_content", False, str(exc))
    return info


def run_case(cli: Path, out_dir: Path, spec: dict) -> dict:
    name = spec["name"]
    case_dir = out_dir / "cases" / name
    case_dir.mkdir(parents=True, exist_ok=True)
    checks = []
    record = {
        "name": name,
        "kind": spec["kind"],
        "params": spec["params"],
        "expected": {
            "pages": spec["expected_pages"],
            "mode": spec["expected_mode"],
            "page_reasons": spec["expected_page_reasons"],
            "reason_counts": spec["expected_reason_counts"],
        },
        "input": {},
        "measurement": None,
        "report": None,
        "output": None,
        "checks": checks,
        "ok": False,
    }

    if spec["kind"] == "generated":
        pdf_bytes = spec["generator"]()
        pdf_path = case_dir / f"{name}.pdf"
        pdf_path.write_bytes(pdf_bytes)
        record["input"] = {
            "kind": "generated",
            "path": str(pdf_path),
            "bytes": len(pdf_bytes),
            "sha256": hashlib.sha256(pdf_bytes).hexdigest(),
        }
        add_check(checks, "input_exists", pdf_path.is_file(), str(pdf_path))
    else:
        pdf_path = spec["pdf"]
        input_info = {"kind": "corpus", "path": str(pdf_path), "exists": pdf_path.is_file()}
        if pdf_path.is_file():
            input_info["bytes"] = pdf_path.stat().st_size
            input_info["sha256"] = sha256_file(pdf_path)
        record["input"] = input_info
        input_ok = add_check(checks, "input_exists", pdf_path.is_file(), str(pdf_path))
        if not input_ok:
            record["error"] = f"输入文件不存在: {pdf_path}"
            return record

    ofd_path = case_dir / f"{name}.ofd"
    report_path = case_dir / f"{name}.ofd.report.json"
    args = [pdf_path, ofd_path, "--mode", "auto"]
    measurement = run_cli_measured(cli, args, case_dir / "stdout.txt", case_dir / "stderr.txt")
    record["measurement"] = measurement
    add_check(
        checks,
        "cli_exit_code_zero",
        measurement["exit_code"] == 0,
        f"exit_code={measurement['exit_code']} spawn_error={measurement['spawn_error']!r}",
    )
    add_check(
        checks,
        "measurement_wall_time",
        isinstance(measurement["wall_time_s"], (int, float)) and measurement["wall_time_s"] > 0,
        f"wall_time_s={measurement['wall_time_s']}",
    )
    add_check(
        checks,
        "measurement_peak_working_set",
        isinstance(measurement["peak_working_set_bytes"], int) and measurement["peak_working_set_bytes"] > 0,
        f"peak_error={measurement['peak_error']!r}",
    )
    report_meta = validate_report(report_path, spec, checks)
    record["report"] = report_meta
    record["output"] = validate_output(ofd_path, spec, checks, report_meta)
    record["ok"] = all(item["ok"] for item in checks)
    if not record["ok"]:
        failed = [item["name"] for item in checks if not item["ok"]]
        record["error"] = "失败检查项: " + ", ".join(failed)
    return record


def failed_case_record(spec: dict, message: str) -> dict:
    return {
        "name": spec["name"],
        "kind": spec["kind"],
        "params": spec["params"],
        "expected": {
            "pages": spec["expected_pages"],
            "mode": spec["expected_mode"],
            "page_reasons": spec["expected_page_reasons"],
            "reason_counts": spec["expected_reason_counts"],
        },
        "input": {},
        "measurement": None,
        "report": None,
        "output": None,
        "checks": [{"name": "internal_error", "ok": False, "detail": message}],
        "ok": False,
        "error": message,
    }


def build_summary(cases: list) -> dict:
    results = []
    for case in cases:
        measurement = case.get("measurement") or {}
        output = case.get("output") or {}
        report = case.get("report") or {}
        results.append(
            {
                "name": case["name"],
                "ok": case["ok"],
                "pages": case["expected"]["pages"],
                "mode": case["expected"]["mode"],
                "fallback_reason_counts": case["expected"]["reason_counts"],
                "wall_time_s": measurement.get("wall_time_s"),
                "peak_working_set_bytes": measurement.get("peak_working_set_bytes"),
                "peak_working_set_mb": measurement.get("peak_working_set_mb"),
                "exit_code": measurement.get("exit_code"),
                "output_bytes": output.get("bytes"),
                "output_sha256": output.get("sha256"),
                "report_schema": report.get("schema"),
                "error": case.get("error"),
            }
        )
    passed = sum(1 for case in cases if case["ok"])
    failed = len(cases) - passed
    all_passed = bool(cases) and failed == 0
    return {
        "status": "passed" if all_passed else "failed",
        "cases_total": len(cases),
        "cases_passed": passed,
        "cases_failed": failed,
        "all_passed": all_passed,
        "results": results,
    }


def render_markdown(bench: dict) -> str:
    lines = []
    summary = bench["summary"]
    selection = bench["selection"]
    cli = bench["cli"]
    lines.append("# OFDium P2 性能基准摘要")
    lines.append("")
    status_cn = "通过" if bench["status"] == "passed" else "失败"
    lines.append(
        f"- 状态：**{status_cn}**（{summary['cases_passed']}/{summary['cases_total']} 用例通过）"
    )
    lines.append(f"- CLI：`{cli['path']}`")
    lines.append(f"- CLI SHA-256：`{cli['sha256']}`")
    dll = cli.get("sibling_ofdium_dll")
    if dll:
        lines.append(f"- OFDium.dll SHA-256：`{dll['sha256']}`（`{dll['path']}`）")
    else:
        lines.append("- OFDium.dll：CLI 同目录未发现（可能为静态链接）")
    lines.append(f"- 输出目录：`{bench['out_dir']}`")
    lines.append(f"- 生成时间：{bench['generated_at']}")
    if selection.get("full_default_suite"):
        lines.append("- 用例选择：默认全量 4 个用例")
    else:
        lines.append(
            "- 用例选择：**子集运行**（`--only " + ",".join(selection.get("only") or []) + "`），不代表全量通过"
        )
    lines.append("")
    lines.append("## 测量口径")
    lines.append("")
    lines.append("- wall time：`time.perf_counter()`，从 `Popen` 前到 CLI 子进程退出（约 1ms 轮询），不含生成/预热/校验/哈希。")
    lines.append("- 峰值内存：Win32 `GetProcessMemoryInfo`（psapi）的 `PeakWorkingSetSize`，子进程退出后经句柄查询一次（真实峰值，非采样）；MB=1024*1024 字节。")
    lines.append("- 每个用例单次运行；预热一次不计入正式用例；CLI 不派生子进程。")
    lines.append("- 缺少 CLI/输入/产出、报告字段不一致、峰值测量失败均判失败并以非 0 退出。")
    lines.append("")
    lines.append("## 用例结果")
    lines.append("")
    lines.append("| 用例 | 结果 | 页数 | 期望模式 | 期望回退原因 | wall (s) | PeakWorkingSet (MB) | 输出字节 | SHA-256 前 12 位 |")
    lines.append("|---|---|---:|---|---|---:|---:|---:|---|")
    for result in summary["results"]:
        ok_text = "PASS" if result["ok"] else "FAIL"
        wall = "-" if result["wall_time_s"] is None else f"{result['wall_time_s']:.3f}"
        peak = "-" if result["peak_working_set_mb"] is None else f"{result['peak_working_set_mb']:.3f}"
        size = "-" if result["output_bytes"] is None else str(result["output_bytes"])
        digest = "-" if not result["output_sha256"] else result["output_sha256"][:12]
        reasons = result["fallback_reason_counts"] or {}
        reason_text = ", ".join(f"{key}:{value}" for key, value in sorted(reasons.items())) or "-"
        lines.append(
            f"| {result['name']} | {ok_text} | {result['pages']} | {result['mode']} | {reason_text} | "
            f"{wall} | {peak} | {size} | {digest} |"
        )
    warmup = bench.get("warmup")
    if warmup:
        wm = warmup.get("measurement") or {}
        warm_wall = "-" if wm.get("wall_time_s") is None else f"{wm['wall_time_s']:.3f}"
        warm_peak = "-" if wm.get("peak_working_set_mb") is None else f"{wm['peak_working_set_mb']:.3f}"
        lines.append("")
        lines.append(
            f"预热（不计入用例）：`{'PASS' if warmup.get('ok') else 'FAIL'}`，"
            f"wall={warm_wall}s，PeakWorkingSet={warm_peak}MB，exit_code={wm.get('exit_code')}"
        )
    if bench.get("error"):
        lines.append("")
        lines.append(f"- 顶层错误：{bench['error']}")
    lines.append("")
    lines.append("## 校验明细")
    for case in bench["cases"]:
        lines.append("")
        lines.append(f"### {case['name']}（{'PASS' if case['ok'] else 'FAIL'}）")
        lines.append("")
        for check in case["checks"]:
            mark = "x" if check["ok"] else " "
            detail = f"：{check['detail']}" if check["detail"] else ""
            lines.append(f"- [{mark}] `{check['name']}`{detail}")
        if case.get("error"):
            lines.append(f"- 错误：{case['error']}")
    lines.append("")
    lines.append("## 固定样本参数")
    lines.append("")
    lines.append(
        f"- `deep_clip`：{CLIP_DEPTH} 层嵌套裁剪（上限 {CLIP_PATH_LIMIT_DEPTH}，余量 "
        f"{CLIP_PATH_LIMIT_DEPTH - CLIP_DEPTH}），每层 {CLIP_RECTS_PER_LEVEL} 个矩形子路径共 "
        f"{CLIP_RECTS_PER_LEVEL * CLIP_CMDS_PER_RECT} 条命令，累计路径命令 {CLIP_EXPECTED_PATH_CMDS}"
        f"（上限 {CLIP_PATH_LIMIT_PATH_CMDS}），节点 {CLIP_DEPTH}（上限 {CLIP_PATH_LIMIT_NODES}）。"
    )
    lines.append(
        f"- `vector_ir_fallback`：{VECTOR_IR_PATHS} 个矢量矩形（默认每页预算 "
        f"{MAX_OPS_PER_PAGE_DEFAULT}）后以 `/BM /Multiply` 触发 `{FALLBACK_REASON}`。"
    )
    lines.append(f"- `corpus_5m`：期望 {CORPUS_5M_PAGES} 页全矢量无回退；`corpus_30m`：期望 {CORPUS_30M_PAGES} 页全矢量无回退。")
    return "\n".join(lines) + "\n"


def write_outputs(out_dir: Path, bench: dict) -> None:
    write_text_lf(out_dir / "bench.json", json.dumps(bench, ensure_ascii=False, indent=2))
    write_text_lf(out_dir / "summary.md", render_markdown(bench))


def parse_args(argv: list) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="OFDium P2 性能基准：CLI 子进程真实 PeakWorkingSetSize 与 wall time 测量"
    )
    parser.add_argument("--cli", required=True, help="ofdium-cli.exe 路径")
    parser.add_argument("--out", required=True, help="输出目录，必须是仓库 build/ 下的新目录")
    parser.add_argument(
        "--only",
        action="append",
        default=[],
        help="仅运行指定用例（可逗号分隔或重复传入）；仅供开发小样验证，默认全量",
    )
    return parser.parse_args(argv)


def main(argv: list) -> int:
    args = parse_args(argv)
    if not is_windows_x64():
        print("错误: 本脚本仅支持 Windows x64（PeakWorkingSetSize 通过 Win32 psapi 获取）", file=sys.stderr)
        return 2
    try:
        cli = resolve_cli(args.cli)
        specs = make_case_specs()
        selected, only_names = select_cases(specs, args.only)
        out_dir = resolve_out_dir(args.out)
    except BenchError as exc:
        print(f"错误: {exc}", file=sys.stderr)
        return 2
    try:
        out_dir.mkdir(parents=True, exist_ok=True)
    except OSError as exc:
        print(f"错误: 无法创建输出目录 {out_dir}: {exc}", file=sys.stderr)
        return 2

    try:
        cli_info = cli_descriptor(cli)
    except OSError as exc:
        print(f"错误: 无法读取 CLI 信息: {exc}", file=sys.stderr)
        return 2

    bench = {
        "schema": SCHEMA,
        "status": "failed",
        "generated_at": datetime.now().astimezone().isoformat(timespec="seconds"),
        "selection": {
            "full_default_suite": not only_names,
            "only": only_names or None,
        },
        "measurement": {
            "wall_time": "time.perf_counter(), Popen 前到 CLI 子进程退出（约 1ms 轮询）",
            "peak_memory": "Win32 GetProcessMemoryInfo(psapi) PeakWorkingSetSize，退出后经进程句柄查询一次",
            "peak_memory_unit": "bytes；MB=1024*1024 字节",
            "scope": "单次运行/用例；生成、预热、报告与产出校验、SHA-256 不计入 wall time",
            "repeatability": "固定输入与参数；报告/产出校验全部通过才算通过",
        },
        "environment": {
            "platform": platform.platform(),
            "machine": platform.machine(),
            "python": sys.version,
            "python_executable": sys.executable,
            "cpu_count": os.cpu_count(),
        },
        "cli": cli_info,
        "out_dir": str(out_dir),
        "fixture_budget": {
            "clip_depth": CLIP_DEPTH,
            "clip_limit_depth": CLIP_PATH_LIMIT_DEPTH,
            "clip_nodes": CLIP_DEPTH,
            "clip_limit_nodes": CLIP_PATH_LIMIT_NODES,
            "clip_path_cmds": CLIP_EXPECTED_PATH_CMDS,
            "clip_limit_path_cmds": CLIP_PATH_LIMIT_PATH_CMDS,
            "vector_paths": VECTOR_IR_PATHS,
            "max_ops_per_page": MAX_OPS_PER_PAGE_DEFAULT,
        },
        "warmup": None,
        "cases": [],
        "summary": {},
    }

    # 预热一次：让操作系统缓存 CLI/DLL 映像，结果不计入正式用例。
    warm_dir = out_dir / "warmup"
    warm_dir.mkdir(parents=True, exist_ok=True)
    warm_pdf = warm_dir / "warmup.pdf"
    warm_ofd = warm_dir / "warmup.ofd"
    try:
        warm_pdf.write_bytes(make_warmup_pdf())
        warm_measure = run_cli_measured(
            cli,
            [warm_pdf, warm_ofd, "--mode", "auto"],
            warm_dir / "stdout.txt",
            warm_dir / "stderr.txt",
        )
        warm_ok = (
            warm_measure.get("exit_code") == 0
            and isinstance(warm_measure.get("peak_working_set_bytes"), int)
            and warm_measure.get("peak_working_set_bytes", 0) > 0
            and warm_ofd.is_file()
            and warm_ofd.stat().st_size > 0
        )
        bench["warmup"] = {
            "ok": bool(warm_ok),
            "measurement": warm_measure,
        }
    except Exception as exc:
        warm_ok = False
        bench["warmup"] = {"ok": False, "error": str(exc), "measurement": {}}

    if not warm_ok:
        bench["error"] = "预热失败，未运行正式用例（请检查 CLI/DLL 是否可运行）"
        bench["summary"] = build_summary([])
        try:
            write_outputs(out_dir, bench)
        except OSError as exc:
            print(f"错误: 写输出失败: {exc}", file=sys.stderr)
        print(f"错误: {bench['error']}", file=sys.stderr)
        print(f"输出: {out_dir / 'bench.json'} / {out_dir / 'summary.md'}", file=sys.stderr)
        return 1

    cases = []
    for spec in selected:
        try:
            record = run_case(cli, out_dir, spec)
        except Exception as exc:
            record = failed_case_record(spec, f"用例异常: {exc}")
        cases.append(record)
        measurement = record.get("measurement") or {}
        output = record.get("output") or {}
        peak_mb = measurement.get("peak_working_set_mb")
        wall = measurement.get("wall_time_s")
        print(
            f"[{'PASS' if record['ok'] else 'FAIL'}] {record['name']}: "
            f"wall={wall if wall is not None else '-'}s "
            f"peak={peak_mb if peak_mb is not None else '-'}MB "
            f"out={output.get('bytes', '-')}B"
            + (f" error={record.get('error')}" if record.get("error") else ""),
            flush=True,
        )

    bench["cases"] = cases
    bench["summary"] = build_summary(cases)
    bench["status"] = bench["summary"]["status"]
    try:
        write_outputs(out_dir, bench)
    except OSError as exc:
        print(f"错误: 写输出失败: {exc}", file=sys.stderr)
        return 1
    print(
        f"完成: {bench['summary']['cases_passed']}/{bench['summary']['cases_total']} 通过；"
        f"输出 {out_dir / 'bench.json'} 与 {out_dir / 'summary.md'}",
        flush=True,
    )
    if not only_names:
        print("提示: 默认全量运行（含 corpus/5M.pdf 与 corpus/30M.pdf）", flush=True)
    else:
        print("注意: --only 子集运行，不代表全量通过", flush=True)
    return 0 if bench["summary"]["all_passed"] else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
