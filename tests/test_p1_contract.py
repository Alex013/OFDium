#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""OFDium P1 黑盒契约回归。

约束与设计依据：
- 只通过真实 OFDium.dll 的纯 C ABI（ctypes）与 ofdium-cli.exe 做黑盒验证，不链接内部实现；
- 报告契约见 docs/05 §3.7（ofdium.report/1），原因码见 docs/04 §7.2 与 docs/09；
- 结构项（元数据/书签/链接）按 D-44 输出，不因 AUTO 回退或强制 RASTER 而静默丢失；
- 失败/取消/回退均须产出结构一致的侧车报告，取消不得提交半成品或残留临时文件；
- 日志与报告一致性：MuPDF 打开告警须同时写入报告与 on_log（D-48），日志中出现的稳定
  原因码必须能在报告中找到，成功转换不得产生 ERROR 级日志；
- V-03/V-04/V-05 自有最小 PDF 样本允许“精确矢量表达”或“显式整页回退”（带完整原因码），
  不允许静默丢失或近似错误却标记为正常矢量页；AUTO 与 VECTOR_ONLY 的结论必须一致；
- 所有临时产物只写到 --work-dir 下（默认 build/p1-contract），不改仓库其他位置。

用法：
  python tests/test_p1_contract.py --dll build/p1-reference-2a5a78b/OFDium.dll \
      --cli build/p1-reference-2a5a78b/ofdium-cli.exe --work-dir build/p1-contract
  python tests/test_p1_contract.py --dll ... --cli ... --work-dir build/p1-contract --generate-only
"""
from __future__ import annotations

import argparse
import ctypes
import json
import math
import posixpath
import re
import shutil
import subprocess
import sys
import zipfile
import zlib
from pathlib import Path
import xml.etree.ElementTree as ET

REPO_ROOT = Path(__file__).resolve().parent.parent

OFD_NS = "http://www.ofdspec.org/2016"
U32_MAX = 0xFFFFFFFF

ERR_OK = 0
ERR_INVALID_ARGUMENT = 1
ERR_IO = 2
ERR_OPEN_PDF = 3
ERR_PASSWORD_REQUIRED = 4
ERR_WRONG_PASSWORD = 5
ERR_UNSUPPORTED_INPUT = 6
ERR_UNSUPPORTED_FEATURE = 7
ERR_CANCELLED = 8
ERR_BUDGET_EXCEEDED = 9
ERR_OUT_OF_MEMORY = 10
ERR_INTERNAL = 11

ERROR_NAMES = {
    ERR_OK: "OK",
    ERR_INVALID_ARGUMENT: "INVALID_ARGUMENT",
    ERR_IO: "IO",
    ERR_OPEN_PDF: "OPEN_PDF",
    ERR_PASSWORD_REQUIRED: "PASSWORD_REQUIRED",
    ERR_WRONG_PASSWORD: "WRONG_PASSWORD",
    ERR_UNSUPPORTED_INPUT: "UNSUPPORTED_INPUT",
    ERR_UNSUPPORTED_FEATURE: "UNSUPPORTED_FEATURE",
    ERR_CANCELLED: "CANCELLED",
    ERR_BUDGET_EXCEEDED: "BUDGET_EXCEEDED",
    ERR_OUT_OF_MEMORY: "OUT_OF_MEMORY",
    ERR_INTERNAL: "INTERNAL",
}

MODE_AUTO = 0
MODE_VECTOR_ONLY = 1
MODE_RASTER = 2
MODE_NAMES = {0: "auto", 1: "vector_only", 2: "raster"}

FONT_POLICY_AUTO = 0
FONT_POLICY_PREFER_TEXT = 1
FONT_POLICY_PREFER_VISUAL = 2
FONT_POLICY_NAMES = {0: "auto", 1: "prefer_text", 2: "prefer_visual"}

RASTER_PNG = 0
RASTER_JPEG = 1

STAGE_OPENING = 0
STAGE_ANALYZING = 1
STAGE_CONVERTING = 2
STAGE_FINALIZING = 3
STAGE_WRITING_REPORT = 4

LOG_DEBUG = 0
LOG_INFO = 1
LOG_WARNING = 2
LOG_ERROR = 3

# docs/04 §7.2 与 docs/09 的稳定原因码/告警码（只用于日志一致性校验与已知码识别）。
KNOWN_REASON_CODES = {
    "BLEND_MODE", "GROUP_TRANSPARENCY", "SOFT_MASK", "PATTERN", "MESH_SHADING",
    "SHADING", "STROKE_CLIP", "TEXT_CLIP", "IMAGE_CLIP", "COMPLEX_CLIP",
    "PAGE_BUDGET_EXCEEDED", "RASTER_DPI_CLAMPED", "VECTOR_WRITE_FAILED",
    "RASTER_RENDER_FAILED", "FONT_SYSTEM_REFERENCE", "FONT_PROGRAM_UNUSABLE",
    "FONT_SUBSTITUTED", "FONT_OUTLINED", "FONT_SUBSET_FAILED", "TYPE3_FONT", "UNICODE_UNMAPPED",
    "IMAGE_REENCODED", "IMAGE_DECODE_FALLBACK", "COLOR_CONVERTED",
    "LAYERS_FLATTENED", "ANNOTATION_FLATTENED", "PDF_REPAIRED", "MUPDF_WARNING",
    "UNSUPPORTED_EVENT", "VERTICAL_TEXT", "ROTATED_TEXT", "MIRRORED_TEXT",
    "ROTATED_IMAGE",
}
INFO_GRADE_CODES = {"FONT_SYSTEM_REFERENCE", "IMAGE_REENCODED", "RASTER_DPI_CLAMPED"}
CODE_PATTERN = re.compile(r"^[A-Z][A-Z0-9_]{1,}$")

RASTER_OBJECTS = {"text": 0, "paths": 0, "images": 1, "shadings": 0, "clips": 0}


class ContractError(AssertionError):
    pass


def need(cond: bool, message: str) -> None:
    if not cond:
        raise ContractError(message)


def need_eq(actual, expected, message: str) -> None:
    if actual != expected:
        raise ContractError(f"{message}: expected {expected!r}, got {actual!r}")


def public_header_version() -> tuple[str, str, int, int, int]:
    """解析公开头文件版本宏，校验数值宏与 VERSION_STRING 一致（D-55 单一版本源）。"""
    header = (REPO_ROOT / "include" / "ofdium" / "ofdium.h").read_text(encoding="utf-8")
    abi_m = re.search(r"#define\s+OFDIUM_ABI_VERSION\s+(\d+)u?", header)
    ver_m = re.search(r'#define\s+OFDIUM_VERSION_STRING\s+"([^"]+)"', header)
    need(abi_m is not None, "OFDIUM_ABI_VERSION macro not found in public header")
    need(ver_m is not None, "OFDIUM_VERSION_STRING macro not found in public header")
    numeric: list[int] = []
    for part in ("MAJOR", "MINOR", "PATCH"):
        part_m = re.search(rf"#define\s+OFDIUM_VERSION_{part}\s+(\d+)u?", header)
        need(part_m is not None, f"OFDIUM_VERSION_{part} macro not found in public header")
        numeric.append(int(part_m.group(1)))
    version = ver_m.group(1)
    numeric_version = ".".join(str(v) for v in numeric)
    need_eq(version, numeric_version, "OFDIUM_VERSION_STRING must match numeric macros")
    return version, abi_m.group(1), numeric[0], numeric[1], numeric[2]


# ---------------------------------------------------------------------------
# C ABI 结构（布局按 docs/05 §2.2 冻结表；x64 下 56/32/12 字节）。
# ---------------------------------------------------------------------------

PROGRESS_FN = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p)
LOG_FN = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_char_p, ctypes.c_void_p)


class OfdiumOptions(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("mode", ctypes.c_int32),
        ("font_policy", ctypes.c_int32),
        ("first_page", ctypes.c_uint32),
        ("last_page", ctypes.c_uint32),
        ("fallback_dpi", ctypes.c_uint32),
        ("fallback_format", ctypes.c_int32),
        ("jpeg_quality", ctypes.c_uint32),
        ("max_ops_per_page", ctypes.c_uint32),
        ("flags", ctypes.c_uint32),
        ("max_raster_pixels", ctypes.c_uint64),
        ("password", ctypes.c_char_p),
    ]


class OfdiumCallbacks(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("on_progress", PROGRESS_FN),
        ("on_log", LOG_FN),
        ("user_data", ctypes.c_void_p),
    ]


class OfdiumProgress(ctypes.Structure):
    _fields_ = [
        ("stage", ctypes.c_int32),
        ("page_index", ctypes.c_uint32),
        ("page_count", ctypes.c_uint32),
    ]


def acp_bytes(path) -> bytes:
    return str(path).encode("mbcs", errors="strict")


class Recorder:
    """采集进度与日志回调，并可指定在某阶段/页请求取消。"""

    def __init__(self, cancel_on=None):
        self.events = []
        self.logs = []
        self.callback_errors = []
        self.cancelled = False
        self.progress_after_cancel = 0
        self.cancel_on = cancel_on
        self._token = ctypes.create_string_buffer(b"p1-contract")
        self.expected_user_data = ctypes.addressof(self._token)
        self._progress_cb = PROGRESS_FN(self._on_progress)
        self._log_cb = LOG_FN(self._on_log)

    def _on_progress(self, ptr, user_data):
        try:
            if not ptr:
                self.callback_errors.append("progress callback got null pointer")
                return 0
            p = ctypes.cast(ptr, ctypes.POINTER(OfdiumProgress)).contents
            ev = {
                "stage": int(p.stage),
                "page_index": int(p.page_index),
                "page_count": int(p.page_count),
                "user_data": user_data,
            }
            if self.cancelled:
                self.progress_after_cancel += 1
            self.events.append(ev)
            if self.cancel_on is not None and not self.cancelled and self.cancel_on(ev):
                self.cancelled = True
                return 1
            return 0
        except Exception as exc:  # 回调不得把异常抛回 C
            self.callback_errors.append(repr(exc))
            return 0

    def _on_log(self, level, message, user_data):
        try:
            raw = ctypes.string_at(message) if message else b""
            self.logs.append({
                "level": int(level),
                "message": raw.decode("utf-8", errors="replace"),
                "raw": raw,
                "user_data": user_data,
            })
        except Exception as exc:
            self.callback_errors.append(repr(exc))


class OfdiumDll:
    def __init__(self, path: Path):
        self.path = Path(path)
        need(self.path.is_file(), f"DLL not found: {self.path}")
        self.lib = ctypes.CDLL(str(self.path))
        self.lib.ofdium_options_init.argtypes = [ctypes.POINTER(OfdiumOptions)]
        self.lib.ofdium_options_init.restype = None
        self.lib.ofdium_callbacks_init.argtypes = [ctypes.POINTER(OfdiumCallbacks)]
        self.lib.ofdium_callbacks_init.restype = None
        self.lib.ofdium_abi_version.argtypes = []
        self.lib.ofdium_abi_version.restype = ctypes.c_uint32
        self.lib.ofdium_version_string.argtypes = []
        self.lib.ofdium_version_string.restype = ctypes.c_char_p
        self.lib.ofdium_error_string.argtypes = [ctypes.c_int]
        self.lib.ofdium_error_string.restype = ctypes.c_char_p
        self.lib.ofdium_convert_file.argtypes = [
            ctypes.c_char_p,
            ctypes.c_char_p,
            ctypes.POINTER(OfdiumOptions),
            ctypes.POINTER(OfdiumCallbacks),
            ctypes.c_char_p,
            ctypes.c_size_t,
        ]
        self.lib.ofdium_convert_file.restype = ctypes.c_int
        self.abi_version = int(self.lib.ofdium_abi_version())
        self.version = self.lib.ofdium_version_string().decode("utf-8")
        header_version, header_abi, _, _, _ = public_header_version()
        need_eq(header_version, "1.0.0", "D-55/D-59 public header version must align with Git tag v1.0.0")
        need_eq(header_abi, "1", "D-55 ABI stays v1")
        need_eq(self.version, header_version, "ofdium_version_string() must match public header")
        need_eq(self.abi_version, int(header_abi), "ofdium_abi_version() must match public header")
        need_eq(ctypes.sizeof(OfdiumOptions), 56, "sizeof(ofdium_options) ABI")
        need_eq(ctypes.sizeof(OfdiumCallbacks), 32, "sizeof(ofdium_callbacks) ABI")
        need_eq(ctypes.sizeof(OfdiumProgress), 12, "sizeof(ofdium_progress) ABI")

    def error_string(self, code: int) -> str:
        return self.lib.ofdium_error_string(int(code)).decode("utf-8")

    def convert(self, pdf, ofd, opt=None, recorder: Recorder | None = None, err_size: int = 8192):
        options = OfdiumOptions()
        self.lib.ofdium_options_init(ctypes.byref(options))
        keep = []
        if opt is not None:
            allowed = {
                "mode", "font_policy", "first_page", "last_page", "fallback_dpi",
                "fallback_format", "jpeg_quality", "max_ops_per_page", "flags",
                "max_raster_pixels", "password", "struct_size",
            }
            for key in opt:
                need(key in allowed, f"unknown test option: {key}")
            if "mode" in opt:
                options.mode = int(opt["mode"])
            if "font_policy" in opt:
                options.font_policy = int(opt["font_policy"])
            if "first_page" in opt:
                options.first_page = int(opt["first_page"])
            if "last_page" in opt:
                options.last_page = int(opt["last_page"])
            if "fallback_dpi" in opt:
                options.fallback_dpi = int(opt["fallback_dpi"])
            if "fallback_format" in opt:
                options.fallback_format = int(opt["fallback_format"])
            if "jpeg_quality" in opt:
                options.jpeg_quality = int(opt["jpeg_quality"])
            if "max_ops_per_page" in opt:
                options.max_ops_per_page = int(opt["max_ops_per_page"])
            if "flags" in opt:
                options.flags = int(opt["flags"])
            if "max_raster_pixels" in opt:
                options.max_raster_pixels = int(opt["max_raster_pixels"])
            if "struct_size" in opt:
                options.struct_size = int(opt["struct_size"])
            if opt.get("password") is not None:
                pw = opt["password"]
                if isinstance(pw, str):
                    pw = pw.encode("mbcs", errors="strict")
                pw_buf = ctypes.create_string_buffer(pw)
                keep.append(pw_buf)
                options.password = ctypes.cast(pw_buf, ctypes.c_char_p)

        callbacks = None
        if recorder is not None:
            callbacks = OfdiumCallbacks()
            self.lib.ofdium_callbacks_init(ctypes.byref(callbacks))
            callbacks.on_progress = recorder._progress_cb
            callbacks.on_log = recorder._log_cb
            callbacks.user_data = ctypes.c_void_p(recorder.expected_user_data)

        err_buf = ctypes.create_string_buffer(err_size)
        options_ptr = ctypes.byref(options) if opt is not None else None
        callbacks_ptr = ctypes.byref(callbacks) if callbacks is not None else None
        rc = int(self.lib.ofdium_convert_file(
            acp_bytes(pdf), acp_bytes(ofd), options_ptr, callbacks_ptr, err_buf, err_size))
        raw = err_buf.raw
        nul = raw.find(b"\x00")
        if nul >= 0:
            raw = raw[:nul]
        err_text = raw.decode("utf-8", errors="replace")
        return rc, err_text


# ---------------------------------------------------------------------------
# 报告与 OFD 包解析、校验
# ---------------------------------------------------------------------------

def _no_dup_pairs(pairs):
    obj = {}
    for key, value in pairs:
        if key in obj:
            raise ContractError(f"duplicate JSON key: {key}")
        obj[key] = value
    return obj


def resolved_options(opt: dict | None) -> dict:
    o = {
        "mode": MODE_AUTO,
        "font_policy": FONT_POLICY_AUTO,
        "first_page": 0,
        "last_page": 0,
        "fallback_dpi": 0,
        "fallback_format": RASTER_PNG,
        "jpeg_quality": 0,
        "max_ops_per_page": 0,
        "flags": 0,
        "max_raster_pixels": 0,
        "password": None,
    }
    if opt:
        o.update(opt)
    return {
        "mode": int(o["mode"]),
        "font_policy": int(o["font_policy"]),
        "first_page": int(o["first_page"]),
        "last_page": int(o["last_page"]),
        "fallback_dpi": int(o["fallback_dpi"]) or 300,
        "fallback_format": int(o["fallback_format"]),
        "jpeg_quality": int(o["jpeg_quality"]) or 90,
        "max_ops_per_page": int(o["max_ops_per_page"]) or 2000000,
        "max_raster_pixels": int(o["max_raster_pixels"]) or 64000000,
    }


def computed_grade(page: dict) -> str:
    # 与 docs/05 §3.7 的结构预判等级规则一致。
    if page["mode"] == "vector":
        if page["fallback_reasons"]:
            return "D"
        for w in page["warnings"]:
            if w["code"] not in INFO_GRADE_CODES:
                return "B"
        return "A"
    if page["mode"] in ("raster_fallback", "raster_forced"):
        return "C"
    return "D"


def validate_report(ctx: "Context", rep: dict, rc: int, err_text: str, ofd_path: Path, opt: dict | None) -> None:
    need(isinstance(rep, dict), "report top-level must be a JSON object")
    for key in ("schema", "tool", "result", "input", "output", "options", "summary", "pages", "warnings"):
        need(key in rep, f"report missing top-level key {key}")
    need_eq(rep["schema"], "ofdium.report/1", "report.schema")

    tool = rep["tool"]
    need(isinstance(tool, dict), "report.tool must be object")
    need_eq(tool.get("name"), "OFDium", "tool.name")
    need_eq(tool.get("version"), ctx.dll.version, "tool.version must match ofdium_version_string()")
    need_eq(tool.get("mupdf_version"), "1.28.7", "tool.mupdf_version (D-16)")

    result = rep["result"]
    need(isinstance(result, dict), "report.result must be object")
    need_eq(result.get("error_code"), int(rc), "result.error_code must match C return code")
    need_eq(result.get("error"), ERROR_NAMES.get(rc, "?"), "result.error name")
    msg = result.get("message")
    need(isinstance(msg, str), "result.message must be string")
    if rc == ERR_OK:
        need_eq(msg, "", "successful report.result.message must be empty")
        need_eq(err_text, "", "successful C API error buffer must be empty")
    else:
        need(msg != "", "failure/cancel report.result.message must not be empty")
        need_eq(msg, err_text, "report.result.message must match C API error_message")
        need("\ufffd" not in err_text, "error message must be valid UTF-8")

    expected_opts = resolved_options(opt)
    ro = rep["options"]
    need(isinstance(ro, dict), "report.options must be object")
    need_eq(ro.get("mode"), MODE_NAMES[expected_opts["mode"]], "options.mode")
    need_eq(ro.get("font_policy"), FONT_POLICY_NAMES[expected_opts["font_policy"]], "options.font_policy")
    need_eq(ro.get("fallback_dpi"), expected_opts["fallback_dpi"], "options.fallback_dpi")
    need_eq(ro.get("fallback_format"), "jpeg" if expected_opts["fallback_format"] == RASTER_JPEG else "png",
            "options.fallback_format")
    need_eq(ro.get("jpeg_quality"), expected_opts["jpeg_quality"], "options.jpeg_quality")
    need_eq(ro.get("max_raster_pixels"), expected_opts["max_raster_pixels"], "options.max_raster_pixels")
    need_eq(ro.get("max_ops_per_page"), expected_opts["max_ops_per_page"], "options.max_ops_per_page")

    inp = rep["input"]
    need(isinstance(inp, dict), "report.input must be object")
    pc = inp.get("page_count")
    sp = inp.get("selected_pages")
    fp = inp.get("first_page")
    lp = inp.get("last_page")
    encrypted = inp.get("encrypted")
    for name, val in (("page_count", pc), ("selected_pages", sp), ("first_page", fp), ("last_page", lp)):
        need(isinstance(val, int) and not isinstance(val, bool) and val >= 0, f"input.{name} must be non-negative int")
    need(isinstance(encrypted, bool), "input.encrypted must be bool")

    out = rep["output"]
    need(isinstance(out, dict), "report.output must be object")
    pages_written = out.get("pages_written")
    byte_size = out.get("byte_size")
    need(isinstance(pages_written, int) and pages_written >= 0, "output.pages_written must be non-negative int")
    need(isinstance(byte_size, int) and byte_size >= 0, "output.byte_size must be non-negative int")

    pages = rep["pages"]
    need(isinstance(pages, list), "report.pages must be list")

    if rc == ERR_OK:
        need(ofd_path.is_file(), "success must commit output OFD file")
        need(pc >= 1, "success input.page_count must be >= 1")
        need(fp >= 1 and lp >= fp and lp <= pc, f"success page range invalid: {fp}-{lp}/{pc}")
        need_eq(sp, lp - fp + 1, "success selected_pages must equal last-first+1")
        need_eq(len(pages), sp, "success report.pages must contain all selected pages")
        need_eq(pages_written, sp, "success output.pages_written must equal selected_pages")
        need_eq(byte_size, ofd_path.stat().st_size, "success output.byte_size must equal OFD file size")
        need(byte_size > 0, "success output.byte_size must be > 0")
    else:
        need_eq(pages_written, 0, "failure/cancel output.pages_written must be 0")
        need_eq(byte_size, 0, "failure/cancel output.byte_size must be 0")
        if sp > 0:
            need(fp >= 1 and lp >= fp and lp <= pc, f"selected range inconsistent: {fp}-{lp}/{pc}")
            need_eq(sp, lp - fp + 1, "selected_pages must equal last-first+1")
        need(len(pages) <= max(sp, 0), "failure/cancel pages must not exceed selected pages")

    page_warning_events = []
    computed_reasons = {}
    grades = {"A": 0, "B": 0, "C": 0, "D": 0}
    for i, page in enumerate(pages):
        need(isinstance(page, dict), f"pages[{i}] must be object")
        need_eq(page.get("index"), i, f"pages[{i}].index must be sequential from 0")
        src = page.get("source_page")
        need(isinstance(src, int) and src >= 1, f"pages[{i}].source_page must be >= 1")
        if fp >= 1:
            need_eq(src, fp + i, f"pages[{i}].source_page must map to output index")
        mode = page.get("mode")
        need(mode in ("vector", "raster_fallback", "raster_forced"), f"pages[{i}].mode invalid: {mode!r}")
        need(isinstance(page.get("scan_page"), bool), f"pages[{i}].scan_page must be bool")
        reasons = page.get("fallback_reasons")
        need(isinstance(reasons, list), f"pages[{i}].fallback_reasons must be list")
        for r in reasons:
            need(isinstance(r, str) and CODE_PATTERN.match(r), f"pages[{i}] invalid reason code: {r!r}")
        need_eq(reasons, sorted(set(reasons)), f"pages[{i}].fallback_reasons must be sorted unique")
        if mode == "raster_fallback":
            need(len(reasons) > 0, f"pages[{i}] raster_fallback must have non-empty fallback_reasons")
        if mode == "raster_forced":
            need_eq(reasons, [], f"pages[{i}] raster_forced must not carry fallback_reasons")
        if mode == "vector" and rc == ERR_OK:
            need_eq(reasons, [], f"pages[{i}] successful vector page must not carry fallback_reasons")
        dpi = page.get("raster_dpi")
        need(isinstance(dpi, int) and not isinstance(dpi, bool), f"pages[{i}].raster_dpi must be int")
        if mode == "vector":
            need_eq(dpi, 0, f"pages[{i}] vector page raster_dpi must be 0")
        else:
            need(72 <= dpi <= 1200, f"pages[{i}] raster_dpi out of range: {dpi}")

        objs = page.get("objects")
        need(isinstance(objs, dict), f"pages[{i}].objects must be object")
        for key in ("text", "paths", "images", "shadings", "clips"):
            val = objs.get(key)
            need(isinstance(val, int) and not isinstance(val, bool) and val >= 0,
                 f"pages[{i}].objects.{key} must be non-negative int")
        if mode != "vector":
            for key, expected in RASTER_OBJECTS.items():
                need_eq(objs.get(key), expected, f"pages[{i}].objects.{key} for raster page")

        fonts = page.get("fonts")
        need(isinstance(fonts, list), f"pages[{i}].fonts must be list")
        seen_fonts = []
        for f in fonts:
            need(isinstance(f, dict), f"pages[{i}].fonts entries must be objects")
            name = f.get("name")
            need(isinstance(name, str) and name != "", f"pages[{i}].fonts[].name must be non-empty string")
            need(name not in seen_fonts, f"pages[{i}].fonts[] names must be deduplicated")
            seen_fonts.append(name)
            strategy = f.get("strategy")
            need(strategy in ("embedded", "system_reference", "substituted", "outlined"),
                 f"pages[{i}].fonts[].strategy invalid: {strategy!r}")
            subset = f.get("subset")
            need(isinstance(subset, bool), f"pages[{i}].fonts[].subset must be bool")
            if strategy == "system_reference":
                need_eq(subset, False, f"pages[{i}] system_reference font subset must be false")

        warns = page.get("warnings")
        need(isinstance(warns, list), f"pages[{i}].warnings must be list")
        for w in warns:
            need(isinstance(w, dict), f"pages[{i}].warnings entries must be objects")
            code = w.get("code")
            need(isinstance(code, str) and CODE_PATTERN.match(code), f"pages[{i}] invalid warning code: {code!r}")
            need(isinstance(w.get("message"), str), f"pages[{i}].warnings[].message must be string")
            if "page" in w and w["page"] is not None:
                need_eq(w["page"], src, f"pages[{i}].warnings[].page must match source page when present")
            page_warning_events.append((src, code, w["message"]))

        grade = page.get("grade")
        need(grade in grades, f"pages[{i}].grade invalid: {grade!r}")
        calc_grade = computed_grade(page)
        need_eq(grade, calc_grade, f"pages[{i}].grade must follow contract rule")
        grades[grade] += 1
        for r in set(reasons):
            computed_reasons[r] = computed_reasons.get(r, 0) + 1

    warnings = rep["warnings"]
    need(isinstance(warnings, list), "report.warnings must be list")
    for w in warnings:
        need(isinstance(w, dict), "report.warnings entries must be objects")
        code = w.get("code")
        need(isinstance(code, str) and CODE_PATTERN.match(code), f"report.warnings invalid code: {code!r}")
        need(isinstance(w.get("message"), str), "report.warnings[].message must be string")
        wp = w.get("page")
        if wp is not None:
            need(isinstance(wp, int) and not isinstance(wp, bool), "warnings[].page must be int or null")
            need(pc == 0 or 1 <= wp <= pc, f"warnings[].page out of range: {wp} (page_count={pc})")
        else:
            need(pc >= 0, "warnings[].page null allowed for document-level warnings")
    global_page_events = [(w["page"], w["code"], w["message"]) for w in warnings if w.get("page") is not None]
    need_eq(sorted(global_page_events), sorted(page_warning_events),
            "global warnings[] page events must mirror pages[].warnings[]")

    summary = rep["summary"]
    need(isinstance(summary, dict), "report.summary must be object")
    for key in ("pages_total", "pages_vector", "pages_raster_fallback", "pages_raster_forced",
                "scan_pages", "warning_count", "fallback_reason_counts", "grade_counts"):
        need(key in summary, f"summary missing key {key}")
    need_eq(summary["pages_total"], len(pages), "summary.pages_total")
    # D-52：D 级诊断页只计入 pages_total/grade_counts，不计入三类已完成输出模式页数。
    completed_pages = [p for p in pages if p["grade"] != "D"]
    need_eq(summary["pages_vector"], sum(1 for p in completed_pages if p["mode"] == "vector"),
            "summary.pages_vector")
    need_eq(summary["pages_raster_fallback"], sum(1 for p in completed_pages if p["mode"] == "raster_fallback"),
            "summary.pages_raster_fallback")
    need_eq(summary["pages_raster_forced"], sum(1 for p in completed_pages if p["mode"] == "raster_forced"),
            "summary.pages_raster_forced")
    need_eq(summary["pages_vector"] + summary["pages_raster_fallback"] + summary["pages_raster_forced"],
            summary["pages_total"] - grades["D"],
            "summary mode page counts must sum to pages_total minus D-grade diagnostic pages")
    need_eq(summary["scan_pages"], sum(1 for p in pages if p["scan_page"]), "summary.scan_pages")
    need_eq(summary["warning_count"], len(warnings), "summary.warning_count")
    frc = summary["fallback_reason_counts"]
    need(isinstance(frc, dict), "summary.fallback_reason_counts must be object")
    need_eq(list(frc.keys()), sorted(frc.keys()), "fallback_reason_counts keys must be sorted alphabetically")
    need_eq(frc, computed_reasons, "summary.fallback_reason_counts must match pages")
    gc = summary["grade_counts"]
    need(isinstance(gc, dict), "summary.grade_counts must be object")
    for key in ("A", "B", "C", "D"):
        need_eq(gc.get(key), grades[key], f"summary.grade_counts[{key}]")
    need_eq(sum(gc.get(k, 0) for k in ("A", "B", "C", "D")), len(pages),
            "summary.grade_counts must sum to pages_total")


def validate_logs(rep: dict, rec: Recorder, rc: int) -> None:
    need(not rec.callback_errors, f"callback errors: {rec.callback_errors}")
    for ev in rec.events:
        need_eq(ev["user_data"], rec.expected_user_data, "progress callback user_data must be passed through")
    for ev in rec.logs:
        need_eq(ev["user_data"], rec.expected_user_data, "log callback user_data must be passed through")
        level = ev["level"]
        need(level in (LOG_DEBUG, LOG_INFO, LOG_WARNING, LOG_ERROR), f"invalid log level: {level}")
        msg = ev["message"]
        need(isinstance(msg, str) and msg != "", "log message must be non-empty UTF-8 text")
        need("\x00" not in msg and "\ufffd" not in msg, f"log message is not valid UTF-8: {ev['raw']!r}")
        if rc == ERR_OK:
            need(level != LOG_ERROR, f"successful conversion must not emit ERROR log: {msg}")
        # 日志中出现的稳定原因码必须能在报告里找到对应记录（不静默、不失配）。
        for code in set(re.findall(r"\b[A-Z][A-Z0-9_]{2,}\b", msg)):
            if code not in KNOWN_REASON_CODES:
                continue
            present = (
                code == rep["result"]["error"]
                or any(w["code"] == code for w in rep["warnings"])
                or any(code in p["fallback_reasons"] for p in rep["pages"])
            )
            need(present, f"on_log references code {code} missing from report: {msg}")
    # D-48：MuPDF 打开阶段告警（PDF_REPAIRED/MUPDF_WARNING）必须同时经 on_log 通知。
    for w in rep["warnings"]:
        if w.get("page") is None and w["code"] in ("PDF_REPAIRED", "MUPDF_WARNING"):
            mirrored = any(ev["level"] in (LOG_WARNING, LOG_ERROR) and w["code"] in ev["message"]
                           for ev in rec.logs)
            need(mirrored, f"report warning {w['code']} must be mirrored via on_log WARNING/ERROR")


def validate_progress(rec: Recorder, selected_pages: int, require_complete: bool) -> None:
    need(not rec.callback_errors, f"callback errors: {rec.callback_errors}")
    need(len(rec.events) > 0, "progress callback must be invoked at least once")
    prev_stage = -1
    seen_pages = []
    stages = []
    for ev in rec.events:
        need_eq(ev["user_data"], rec.expected_user_data, "progress callback user_data must be passed through")
        stage = ev["stage"]
        need(0 <= stage <= STAGE_WRITING_REPORT, f"invalid progress stage: {stage}")
        need(stage >= prev_stage, f"progress stages must be monotonic: {stages} -> {stage}")
        prev_stage = stage
        stages.append(stage)
        if stage == STAGE_CONVERTING:
            need_eq(ev["page_count"], selected_pages, "CONVERTING page_count must equal selected pages")
            idx = ev["page_index"]
            need(0 <= idx < selected_pages, f"CONVERTING page_index out of range: {idx}")
            need(not seen_pages or idx >= seen_pages[-1], f"CONVERTING page_index must be monotonic: {seen_pages}")
            seen_pages.append(idx)
        else:
            need_eq(ev["page_index"], U32_MAX, "non-CONVERTING page_index must be UINT32_MAX")
            need(ev["page_count"] in (0, selected_pages),
                 f"non-CONVERTING page_count must be 0 or selected: {ev['page_count']}")
    if require_complete:
        need(stages[0] == STAGE_OPENING, f"first progress stage must be OPENING, got {stages}")
        for st in (STAGE_OPENING, STAGE_ANALYZING, STAGE_FINALIZING, STAGE_WRITING_REPORT):
            need(st in stages, f"successful conversion missing progress stage {st}: {stages}")
        need(set(seen_pages) == set(range(selected_pages)),
             f"CONVERTING callbacks must cover all selected pages: {seen_pages}")


def qn(tag: str) -> str:
    return f"{{{OFD_NS}}}{tag}"


def parse_xml_bytes(raw: bytes, label: str) -> ET.Element:
    need(not raw.startswith(b"\xef\xbb\xbf"), f"XML must not have BOM: {label}")
    try:
        return ET.fromstring(raw)
    except ET.ParseError as exc:
        raise ContractError(f"XML parse error in {label}: {exc}") from exc


def parse_actions(actions_elem) -> list:
    actions = []
    if actions_elem is None:
        return actions
    for act in actions_elem.findall(qn("Action")):
        event = act.attrib.get("Event")
        uri_el = act.find(qn("URI"))
        goto_el = act.find(qn("Goto"))
        if uri_el is not None:
            uri = uri_el.attrib.get("URI")
            need(isinstance(uri, str) and uri != "", f"URI action missing URI attribute in {event!r}")
            actions.append({"kind": "uri", "uri": uri, "event": event})
        elif goto_el is not None:
            dest = goto_el.find(qn("Dest"))
            need(dest is not None, "Goto action missing Dest")
            pid_raw = dest.attrib.get("PageID")
            need(pid_raw is not None and pid_raw.isdigit(), f"Goto Dest PageID invalid: {pid_raw!r}")
            actions.append({
                "kind": "goto",
                "page_id": int(pid_raw),
                "dest_type": dest.attrib.get("Type"),
                "event": event,
            })
        else:
            raise ContractError("Action without URI/Goto target")
    return actions


class OfdPackage:
    """解析 OFD ZIP/XML 包，提供元数据、书签树、链接注释等黑盒结构。"""

    def __init__(self, path: Path):
        self.path = Path(path)
        raw = self.path.read_bytes()
        need(raw.startswith(b"PK\x03\x04"), f"OFD is not a ZIP archive: {self.path}")
        with zipfile.ZipFile(self.path) as zf:
            bad = zf.testzip()
            need(bad is None, f"ZIP CRC failure at {bad}")
            infos = zf.infolist()
            names = [info.filename for info in infos]
            need_eq(len(names), len(set(names)), "ZIP entry names must be unique")
            for info in infos:
                name = info.filename
                need(not info.is_dir() and not name.endswith("/"), f"ZIP must not contain directory entries: {name}")
                need(not name.startswith("/") and "\\" not in name and ":" not in name,
                     f"ZIP entry path must be relative POSIX: {name}")
                need(".." not in name.split("/"), f"ZIP entry path must not contain '..': {name}")
            self.files = {name: zf.read(name) for name in names}

        need("OFD.xml" in self.files, "OFD.xml missing")
        self.ofd_root = parse_xml_bytes(self.files["OFD.xml"], "OFD.xml")
        need_eq(self.ofd_root.tag, qn("OFD"), "OFD.xml root element")
        need_eq(self.ofd_root.attrib.get("Version"), "1.0", "OFD.xml Version")
        need_eq(self.ofd_root.attrib.get("DocType"), "OFD", "OFD.xml DocType")
        docroot = self.ofd_root.find(qn("DocBody") + "/" + qn("DocRoot"))
        need(docroot is not None and docroot.text, "OFD.xml missing DocRoot")
        self.doc_root_name = docroot.text.strip()
        need(self.doc_root_name in self.files, f"DocRoot not found in package: {self.doc_root_name}")
        self.root_base = posixpath.dirname(self.doc_root_name)
        self.doc_root = parse_xml_bytes(self.files[self.doc_root_name], self.doc_root_name)
        need_eq(self.doc_root.tag, qn("Document"), "Document.xml root element")

        # 所有 XML 条目都必须可解析且无 BOM。
        for name, data in self.files.items():
            if name.endswith(".xml"):
                parse_xml_bytes(data, name)

        self.info = self._parse_doc_info()
        self.pages = self._parse_pages()          # [(page_id, baseloc)]
        self.page_ids = [pid for pid, _ in self.pages]
        self.outline = self._parse_outline()
        self._validate_outline_actions(self.outline)
        self.annotations = self._parse_annotations()

        # 页面 BaseLoc 必须指向存在的 Content.xml 且可解析。
        for pid, baseloc in self.pages:
            entry = posixpath.normpath(posixpath.join(self.root_base, baseloc))
            need(entry in self.files, f"page {pid} BaseLoc missing in ZIP: {baseloc}")
            root = parse_xml_bytes(self.files[entry], entry)
            need_eq(root.tag, qn("Page"), f"page content root: {entry}")

    def _parse_doc_info(self) -> dict:
        docbody = self.ofd_root.find(qn("DocBody"))
        info = docbody.find(qn("DocInfo")) if docbody is not None else None
        need(info is not None, "OFD.xml missing DocInfo")

        def text_of(tag):
            el = info.find(qn(tag))
            return el.text if el is not None else None

        keywords_el = info.find(qn("Keywords"))
        keywords = [k.text or "" for k in keywords_el.findall(qn("Keyword"))] if keywords_el is not None else []
        return {
            "doc_id": text_of("DocID"),
            "title": text_of("Title"),
            "author": text_of("Author"),
            "subject": text_of("Subject"),
            "creation_date": text_of("CreationDate"),
            "mod_date": text_of("ModDate"),
            "keywords": keywords,
            "creator": text_of("Creator"),
            "creator_version": text_of("CreatorVersion"),
        }

    def _parse_pages(self):
        common = self.doc_root.find(qn("CommonData"))
        need(common is not None, "Document.xml missing CommonData")
        pages_el = self.doc_root.find(qn("Pages"))
        need(pages_el is not None, "Document.xml missing Pages")
        pages = []
        seen_ids = set()
        for pg in pages_el.findall(qn("Page")):
            pid_raw = pg.attrib.get("ID")
            need(pid_raw is not None and pid_raw.isdigit(), f"Page ID invalid: {pid_raw!r}")
            pid = int(pid_raw)
            need(pid not in seen_ids, f"duplicate page ID: {pid}")
            seen_ids.add(pid)
            baseloc = pg.attrib.get("BaseLoc")
            need(isinstance(baseloc, str) and baseloc != "", f"Page {pid} missing BaseLoc")
            pages.append((pid, baseloc))
        return pages

    def _outline_node(self, elem) -> dict:
        title = elem.attrib.get("Title", "")
        actions = parse_actions(elem.find(qn("Actions")))
        children = [self._outline_node(child) for child in elem.findall(qn("OutlineElem"))]
        return {"title": title, "actions": actions, "children": children}

    def _parse_outline(self) -> list:
        outlines = self.doc_root.find(qn("Outlines"))
        if outlines is None:
            return []
        return [self._outline_node(elem) for elem in outlines.findall(qn("OutlineElem"))]

    def _validate_outline_actions(self, nodes: list) -> None:
        for node in nodes:
            for act in node["actions"]:
                if act["kind"] == "goto":
                    need_eq(act["dest_type"], "Fit", "Outline Goto Dest Type must be Fit (D-44)")
                    need(act["page_id"] in self.page_ids,
                         f"Outline Goto targets non-existent PageID {act['page_id']}")
            self._validate_outline_actions(node["children"])

    def _parse_annotations(self) -> dict:
        ann_ref = self.doc_root.find(qn("Annotations"))
        if ann_ref is None or not (ann_ref.text or "").strip():
            return {}
        index_name = posixpath.normpath(posixpath.join(self.root_base, ann_ref.text.strip()))
        need(index_name in self.files, f"Annotations index missing: {index_name}")
        index_root = parse_xml_bytes(self.files[index_name], index_name)
        need_eq(index_root.tag, qn("Annotations"), "Annotations.xml root")
        result = {}
        seen_page_ids = set()
        for pg in index_root.findall(qn("Page")):
            pid_raw = pg.attrib.get("PageID")
            need(pid_raw is not None and pid_raw.isdigit(), "Annotations PageID invalid")
            pid = int(pid_raw)
            need(pid in self.page_ids, f"Annotations references unknown PageID {pid}")
            need(pid not in seen_page_ids, f"Annotations index lists page {pid} twice")
            seen_page_ids.add(pid)
            fileloc_el = pg.find(qn("FileLoc"))
            need(fileloc_el is not None and fileloc_el.text, f"Annotations page {pid} missing FileLoc")
            entry = posixpath.normpath(posixpath.join(self.root_base, fileloc_el.text.strip()))
            need(entry in self.files, f"Annotation file missing: {entry}")
            root = parse_xml_bytes(self.files[entry], entry)
            need_eq(root.tag, qn("PageAnnot"), "PageAnnot root")
            actions = []
            for annot in root.findall(qn("Annot")):
                need_eq(annot.attrib.get("Type"), "Link", "page annotation Type must be Link")
                appearance = annot.find(qn("Appearance"))
                need(appearance is not None, "Link annotation missing Appearance")
                found_actions = []
                for path_obj in appearance.findall(qn("PathObject")):
                    found_actions.extend(parse_actions(path_obj.find(qn("Actions"))))
                need(len(found_actions) > 0, "Link annotation has no click action")
                actions.extend(found_actions)
            for act in actions:
                if act["kind"] == "goto":
                    need_eq(act["dest_type"], "Fit", "Link Goto Dest Type must be Fit")
                    need(act["page_id"] in self.page_ids,
                         f"Link annotation targets non-existent PageID {act['page_id']}")
            result[pid] = actions
        return result

    def page_content(self, index: int) -> ET.Element:
        _, baseloc = self.pages[index]
        entry = posixpath.normpath(posixpath.join(self.root_base, baseloc))
        return parse_xml_bytes(self.files[entry], entry)

    def page_annotations(self, page_id: int) -> list:
        return self.annotations.get(page_id, [])


def find_outline_child(nodes: list, title: str):
    matches = [n for n in nodes if n["title"] == title]
    if not matches:
        return None
    need_eq(len(matches), 1, f"duplicate outline title {title!r}")
    return matches[0]


def goto_target(node: dict):
    gotos = [a for a in node["actions"] if a["kind"] == "goto"]
    if not gotos:
        return None
    need_eq(len(gotos), 1, f"outline {node['title']!r} has multiple Goto actions")
    return gotos[0]["page_id"]


def check_all_goto_targets(nodes: list, valid_page_ids: set) -> None:
    for node in nodes:
        for act in node["actions"]:
            if act["kind"] == "goto":
                need(act["page_id"] in valid_page_ids,
                     f"outline {node['title']!r} Goto target {act['page_id']} not in {valid_page_ids}")
        check_all_goto_targets(node["children"], valid_page_ids)


def check_structure_metadata(pkg: OfdPackage) -> None:
    need_eq(pkg.info["title"], "OFDium 测试文档", "DocInfo Title")
    need_eq(pkg.info["author"], "OFDium Team", "DocInfo Author")
    need_eq(pkg.info["subject"], "P5 structure test", "DocInfo Subject")
    need_eq(pkg.info["creation_date"], "2024-01-02", "DocInfo CreationDate")
    need_eq(pkg.info["mod_date"], "2024-06-07", "DocInfo ModDate")
    need_eq(pkg.info["keywords"], ["OFD", "PDF", "测试"], "DocInfo Keywords")
    need_eq(pkg.info["creator"], "OFDium", "DocInfo Creator")
    header_version, _, _, _, _ = public_header_version()
    need_eq(pkg.info["creator_version"], header_version, "DocInfo CreatorVersion must match public header")


def check_structure_full(pkg: OfdPackage) -> None:
    need_eq(len(pkg.page_ids), 2, "full structure output page count")
    p0, p1 = pkg.page_ids
    need_eq(len(pkg.outline), 2, "top-level outline count")
    ch1 = find_outline_child(pkg.outline, "Chapter 1")
    ch2 = find_outline_child(pkg.outline, "Chapter 2")
    need(ch1 is not None and ch2 is not None, "Chapter 1/2 bookmarks must exist")
    need_eq(goto_target(ch1), p0, "Chapter 1 Goto target")
    need_eq(goto_target(ch2), p1, "Chapter 2 Goto target")
    need_eq([c["title"] for c in ch2["children"]], ["Section 2.1"], "Chapter 2 nested bookmark")
    need_eq(goto_target(ch2["children"][0]), p1, "Section 2.1 Goto target")
    # 页 1（输出页 0）保留 URI 链接原文（含 & 已正确转义回原文）。
    need_eq(pkg.page_annotations(p0), [{"kind": "uri", "uri": "https://example.com/ofdium?x=1&y=2", "event": "CLICK"}],
            "page 1 URI link annotation")
    # 页 2（输出页 1）保留内部 Goto，目标重映射为输出页 0。
    need_eq(pkg.page_annotations(p1), [{"kind": "goto", "page_id": p0, "dest_type": "Fit", "event": "CLICK"}],
            "page 2 internal Goto link annotation")


# ---------------------------------------------------------------------------
# 自有最小 PDF 样本（V-03 / V-04 / V-05 正反样本）
# ---------------------------------------------------------------------------

def _pdf_stream(data: bytes, extra: bytes = b"") -> bytes:
    return b"<< /Length " + str(len(data)).encode("ascii") + b" " + extra + b">>\nstream\n" + data + b"\nendstream"


def build_pdf(objects: list) -> bytes:
    out = bytearray(b"%PDF-1.4\n%\xe2\xe3\xcf\xd3\n")
    offsets = [0]
    for i, body in enumerate(objects, start=1):
        offsets.append(len(out))
        out += f"{i} 0 obj\n".encode("ascii")
        out += body
        if not body.endswith(b"\n"):
            out += b"\n"
        out += b"endobj\n"
    xref = len(out)
    out += f"xref\n0 {len(objects) + 1}\n".encode("ascii")
    out += b"0000000000 65535 f \n"
    for off in offsets[1:]:
        out += f"{off:010d} 00000 n \n".encode("ascii")
    out += (f"trailer\n<< /Size {len(objects) + 1} /Root 1 0 R >>\nstartxref\n{xref}\n%%EOF\n").encode("ascii")
    return bytes(out)


def pdf_single_page(content: bytes, w: int = 300, h: int = 200) -> bytes:
    compressed = zlib.compress(content)
    objects = [
        b"<< /Type /Catalog /Pages 2 0 R >>",
        b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        (b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 " + str(w).encode("ascii") + b" " +
         str(h).encode("ascii") + b"] /Resources << /Font << /F1 5 0 R >> >> /Contents 4 0 R >>"),
        _pdf_stream(compressed, b"/Filter /FlateDecode"),
        b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>",
    ]
    return build_pdf(objects)


def pdf_v05_gradient_softmask() -> bytes:
    # 亮度软蒙版（/SMask /S /Luminosity）内部是轴向渐变（DeviceGray 黑→白），
    # 蒙版作用于一个蓝色填充矩形：结果应为从左到右由白渐显到蓝。
    form_content = zlib.compress(b"/Sh0 sh\n")
    main_content = zlib.compress(b"q\n/GS0 gs\n0 0 1 rg\n20 20 260 160 re f\nQ\n")
    objects = [
        b"<< /Type /Catalog /Pages 2 0 R >>",
        b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        (b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Resources << /Font << /F1 5 0 R >> "
         b"/ExtGState << /GS0 6 0 R >> /Shading << /Sh0 8 0 R >> >> /Contents 4 0 R >>"),
        _pdf_stream(main_content, b"/Filter /FlateDecode"),
        b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>",
        b"<< /Type /ExtGState /SMask << /Type /Mask /S /Luminosity /G 7 0 R >> >>",
        (b"<< /Type /XObject /Subtype /Form /FormType 1 /BBox [0 0 300 200] "
         b"/Group << /Type /Group /S /Transparency /CS /DeviceGray >> "
         b"/Resources << /Shading << /Sh0 8 0 R >> >> /Length " + str(len(form_content)).encode("ascii") +
         b" /Filter /FlateDecode >>\nstream\n" + form_content + b"\nendstream"),
        (b"<< /ShadingType 2 /ColorSpace /DeviceGray /Coords [20 20 280 20] "
         b"/Function << /FunctionType 2 /Domain [0 1] /C0 [0] /C1 [1] /N 1 >> /Extend [true true] >>"),
    ]
    return build_pdf(objects)


def pdf_v05_plain_shading() -> bytes:
    main_content = zlib.compress(b"q\n/Sh0 sh\nQ\n")
    objects = [
        b"<< /Type /Catalog /Pages 2 0 R >>",
        b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        (b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] "
         b"/Resources << /Shading << /Sh0 6 0 R >> >> /Contents 4 0 R >>"),
        _pdf_stream(main_content, b"/Filter /FlateDecode"),
        b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>",
        (b"<< /ShadingType 2 /ColorSpace /DeviceGray /Coords [20 20 280 20] "
         b"/Function << /FunctionType 2 /Domain [0 1] /C0 [0] /C1 [1] /N 1 >> /Extend [true true] >>"),
    ]
    return build_pdf(objects)


def build_feature_samples() -> list:
    samples = [
        {
            "name": "v03_evenodd_clip",
            "purpose": "V-03 正例：偶奇规则回字形裁剪 + 与矩形裁剪求交，填充应只显示左半环带",
            "review": "PDF 渲染与 OFD 渲染应只在左半区域出现蓝色环带，内孔与右半不得着色；矢量须保留洞，否则必须显式回退。",
            "data": pdf_single_page(b"""q
0 0 1 rg
20 20 160 160 re
60 60 80 80 re
W* n
0 0 150 200 re
W n
-10 -10 320 220 re f
Q
"""),
        },
        {
            "name": "v03_degenerate_clip",
            "purpose": "V-03 反例：零长度线段作为裁剪区（零面积），页面应完全空白",
            "review": "PDF 与 OFD 均应为空白页（不得铺满红色）；若整页回退须记录 COMPLEX_CLIP。",
            "data": pdf_single_page(b"""q
50 50 m 50 50 l
W n
1 0 0 rg
0 0 200 200 re f
Q
""", 200, 200),
        },
        {
            "name": "v04_skew_text",
            "purpose": "V-04 正例：斜切文字（Tm 剪变 0.45），文字外观不得丢失剪变",
            "review": "PDF 与 OFD 的文字应同样向右斜切；若矢量文字 CTM 正交（丢剪变）即为错误，须保留非正交 CTM、轮廓化并标注，或显式回退。",
            "data": pdf_single_page(b"""q
0 0 0 rg
BT
/F1 28 Tf
1 0.45 0 1 35 100 Tm
(Skew Text) Tj
ET
Q
"""),
        },
        {
            "name": "v04_nonuniform_stroke",
            "purpose": "V-04 正例：非等比缩放（x2.0,y0.5）后的矩形描边，横竖边线宽应不同",
            "review": "PDF 中矩形左右边线宽约为上下边 4 倍（8pt vs 2pt）；OFD 若仅单一均匀 LineWidth 即为错误，须转填充轮廓、按边拆分不同线宽，或显式回退。",
            "data": pdf_single_page(b"""q
2 0 0 0.5 30 30 cm
0 0 1 RG
4 w
0 0 60 40 re
S
Q
"""),
        },
        {
            "name": "v04_uniform_control",
            "purpose": "V-04 对照：正常文字 + 均匀描边，应保持矢量且无回退",
            "review": "PDF 与 OFD 应显示正常文字与均匀蓝色矩形描边；不得因 V-04 修复而一刀切回退。",
            "data": pdf_single_page(b"""q
0 0 0 rg
BT
/F1 28 Tf
1 0 0 1 35 120 Tm
(Uniform Text) Tj
ET
1 0 0 RG
4 w
30 30 120 80 re
S
Q
"""),
        },
        {
            "name": "v05_gradient_softmask",
            "purpose": "V-05 正例：轴向渐变作为亮度软蒙版作用于蓝色矩形",
            "review": "PDF 中蓝色矩形应从左到右由白/透明渐显到纯蓝；OFD 须精确表达渐变蒙版，或 AUTO 显式回退 SOFT_MASK（整页光栅结果应与 PDF 一致）。",
            "data": pdf_v05_gradient_softmask(),
        },
        {
            "name": "v05_plain_shading",
            "purpose": "V-05 对照：普通轴向渐变（无蒙版），应保持矢量渐变且无回退",
            "review": "PDF 与 OFD 应显示全页从左黑到右白的线性渐变；不得因 V-05 修复而误回退。",
            "data": pdf_v05_plain_shading(),
        },
    ]
    return samples


# ---------------------------------------------------------------------------
# 测试上下文与用例
# ---------------------------------------------------------------------------

class Context:
    def __init__(self, args):
        self.data_dir = Path(args.data_dir).resolve()
        self.work_dir = Path(args.work_dir).resolve()
        self.samples_dir = self.work_dir / "p1_contract_samples"
        self.runs_dir = self.work_dir / "p1_contract_runs"
        self.dll = OfdiumDll(Path(args.dll).resolve())
        self.cli = Path(args.cli).resolve() if args.cli else None
        if self.cli is not None and not self.cli.is_file():
            raise RuntimeError(f"CLI not found: {self.cli}")
        self.work_dir.mkdir(parents=True, exist_ok=True)
        for d in (self.samples_dir, self.runs_dir):
            if d.exists():
                shutil.rmtree(d)
            d.mkdir(parents=True, exist_ok=True)
        self.manifest = None

    def case_dir(self, name: str) -> Path:
        d = self.runs_dir / name
        if d.exists():
            shutil.rmtree(d)
        d.mkdir(parents=True, exist_ok=True)
        return d

    @staticmethod
    def report_path(ofd) -> Path:
        return Path(str(ofd) + ".report.json")

    def read_report(self, ofd) -> dict:
        path = self.report_path(ofd)
        need(path.is_file(), f"sidecar report missing: {path}")
        raw = path.read_bytes()
        need(not raw.startswith(b"\xef\xbb\xbf"), "report JSON must not have UTF-8 BOM")
        try:
            text = raw.decode("utf-8")
        except UnicodeDecodeError as exc:
            raise ContractError(f"report JSON is not valid UTF-8: {exc}") from exc
        try:
            rep = json.loads(text, object_pairs_hook=_no_dup_pairs)
        except json.JSONDecodeError as exc:
            raise ContractError(f"report JSON invalid: {exc}") from exc
        need(isinstance(rep, dict), "report JSON top-level must be object")
        return rep

    def convert_checked(self, case_name: str, pdf: Path, opt: dict | None, cancel_on=None):
        d = self.case_dir(case_name)
        out = d / "out.ofd"
        rec = Recorder(cancel_on=cancel_on)
        rc, err = self.dll.convert(pdf, out, opt if opt is not None else {}, rec)
        return d, out, rc, err, rec

    def repo_file(self, rel: str) -> Path:
        return REPO_ROOT / rel


CASES = []


def case(name: str):
    def deco(fn):
        CASES.append((name, fn))
        return fn
    return deco


def write_text_utf8(path: Path, text: str) -> None:
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(text)


def generate_samples(ctx: Context) -> dict:
    """生成自有最小 PDF，并用真实 DLL/CLI 转出 AUTO 与 VECTOR_ONLY 产物供像素复核。"""
    pdf_dir = ctx.samples_dir / "pdf"
    auto_dir = ctx.samples_dir / "auto"
    vo_dir = ctx.samples_dir / "vector_only"
    for d in (pdf_dir, auto_dir, vo_dir):
        d.mkdir(parents=True, exist_ok=True)
    manifest = {
        "schema": "ofdium.p1.samples/1",
        "note": "生成的 PDF/OFD 仅位于构建产物目录，供独立像素复核；不是仓库固定样本。",
        "pixel_review": "以相同 DPI 将 pdf/<name>.pdf 与 auto/<name>.ofd 渲染为位图逐像素对比（基线可参考 tools/ofdium_metrics.py 的渲染流程）。",
        "samples": [],
    }
    for sample in build_feature_samples():
        name = sample["name"]
        pdf_path = pdf_dir / f"{name}.pdf"
        pdf_path.write_bytes(sample["data"])
        entry = {
            "name": name,
            "purpose": sample["purpose"],
            "review": sample["review"],
            "pdf": str(pdf_path),
            "runs": {},
        }
        for mode_key, cli_mode, opt in (
            ("auto", "auto", {"mode": MODE_AUTO}),
            ("vector_only", "vector-only", {"mode": MODE_VECTOR_ONLY}),
        ):
            out_dir = auto_dir if mode_key == "auto" else vo_dir
            ofd_path = out_dir / f"{name}.ofd"
            run_info = {"ofd": str(ofd_path), "rc": None, "error": "", "report": str(ctx.report_path(ofd_path))}
            if ctx.cli is not None:
                proc = subprocess.run(
                    [str(ctx.cli), str(pdf_path), str(ofd_path), "--mode", cli_mode],
                    capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120)
                run_info["rc"] = proc.returncode
                run_info["error"] = (proc.stderr or "").strip()
                run_info["stdout"] = (proc.stdout or "").strip()
            else:
                rc, err = ctx.dll.convert(pdf_path, ofd_path, opt)
                # CLI 约定：成功返回 0，失败返回 1；这里统一为退出码语义。
                run_info["rc"] = 0 if rc == ERR_OK else 1
                run_info["error"] = err
                run_info["dll_rc"] = rc
            rep_path = ctx.report_path(ofd_path)
            if rep_path.is_file():
                try:
                    rep = ctx.read_report(ofd_path)
                    run_info["result"] = rep.get("result")
                    run_info["pages"] = [
                        {
                            "index": p.get("index"),
                            "source_page": p.get("source_page"),
                            "mode": p.get("mode"),
                            "grade": p.get("grade"),
                            "fallback_reasons": p.get("fallback_reasons"),
                            "raster_dpi": p.get("raster_dpi"),
                            "objects": p.get("objects"),
                        }
                        for p in rep.get("pages", [])
                    ]
                except Exception as exc:
                    run_info["report_error"] = str(exc)
            entry["runs"][mode_key] = run_info
        manifest["samples"].append(entry)
    manifest_path = ctx.samples_dir / "manifest.json"
    write_text_utf8(manifest_path, json.dumps(manifest, ensure_ascii=False, indent=2) + "\n")
    ctx.manifest = manifest
    return manifest


def feature_pdf(ctx: Context, name: str) -> Path:
    p = ctx.samples_dir / "pdf" / f"{name}.pdf"
    need(p.is_file(), f"generated sample PDF missing: {p}")
    return p


def content_path_and_objects(content_root: ET.Element):
    path_objects = list(content_root.iter(qn("PathObject")))
    text_objects = list(content_root.iter(qn("TextObject")))
    clip_paths = []
    for clip in content_root.iter(qn("Clip")):
        clip_paths.extend(clip.iter(qn("Path")))
    return path_objects, text_objects, clip_paths


def count_subpaths(abbrev: str) -> int:
    return len(re.findall(r"(?:^|\s)M(?=\s)", abbrev))


def parse_ctm(text: str | None):
    if not text:
        return [1.0, 0.0, 0.0, 1.0, 0.0, 0.0]
    parts = text.split()
    need(len(parts) == 6, f"CTM must have 6 numbers: {text!r}")
    try:
        return [float(p) for p in parts]
    except ValueError as exc:
        raise ContractError(f"invalid CTM numbers: {text!r}") from exc


def check_vector_only_consistency(ctx: Context, base_case: str, pdf: Path, auto_rep: dict, base_opt: dict | None):
    """AUTO 向量页 -> VECTOR_ONLY 必须成功；AUTO 回退页 -> VECTOR_ONLY 必须显式失败。"""
    opt = dict(base_opt or {})
    opt["mode"] = MODE_VECTOR_ONLY
    d, out, rc, err, rec = ctx.convert_checked(base_case + "_vector_only", pdf, opt)
    auto_pages = auto_rep["pages"]
    need(len(auto_pages) >= 1, "AUTO report has no pages")
    fallback_pages = [p for p in auto_pages if p["mode"] == "raster_fallback"]
    if not fallback_pages:
        need_eq(rc, ERR_OK, "AUTO vector outcome must also succeed in VECTOR_ONLY")
        rep = ctx.read_report(out)
        validate_report(ctx, rep, rc, err, out, opt)
        validate_logs(rep, rec, rc)
        OfdPackage(out)
        for p in rep["pages"]:
            need_eq(p["mode"], "vector", "VECTOR_ONLY successful page mode")
            need_eq(p["fallback_reasons"], [], "VECTOR_ONLY successful page reasons")
        return
    first = fallback_pages[0]
    reasons = first["fallback_reasons"]
    src = first["source_page"]
    expected_rc = ERR_BUDGET_EXCEEDED if "PAGE_BUDGET_EXCEEDED" in reasons else ERR_UNSUPPORTED_FEATURE
    need_eq(rc, expected_rc, f"VECTOR_ONLY must fail consistently with AUTO fallback reasons {reasons}")
    need(not out.exists(), "VECTOR_ONLY failure must not commit output")
    rep = ctx.read_report(out)
    validate_report(ctx, rep, rc, err, out, opt)
    validate_logs(rep, rec, rc)
    need_eq(rep["result"]["error"], ERROR_NAMES[expected_rc], "VECTOR_ONLY result.error")
    msg = rep["result"]["message"]
    need(re.search(rf"\b{src}\b", msg) is not None, f"VECTOR_ONLY error message must include page {src}: {msg}")
    need(any(r in msg for r in reasons), f"VECTOR_ONLY error message must include reason code: {msg}")
    hit = [p for p in rep["pages"] if p["source_page"] == src]
    need(len(hit) == 1, f"VECTOR_ONLY report must record triggering page {src}")
    need_eq(hit[0]["mode"], "vector", "VECTOR_ONLY failed page mode")
    need_eq(hit[0]["grade"], "D", "VECTOR_ONLY failed page grade")
    need_eq(hit[0]["fallback_reasons"], reasons, "VECTOR_ONLY report reasons must match AUTO fallback reasons")
    need_eq(sorted(p.name for p in d.iterdir()), ["out.ofd.report.json"],
            "VECTOR_ONLY failure must leave only report and no temp files")


# ---------------------------------------------------------------------------
# 用例：ABI 基础
# ---------------------------------------------------------------------------

@case("abi_basics")
def test_abi_basics(ctx: Context):
    version, abi, major, minor, patch = public_header_version()
    need_eq((major, minor, patch), (1, 0, 0), "D-55/D-59 numeric version macros")
    need_eq(version, "1.0.0", "D-55/D-59 OFDIUM_VERSION_STRING")
    need_eq(abi, "1", "D-55 OFDIUM_ABI_VERSION")
    need_eq(ctx.dll.abi_version, 1, "OFDIUM_ABI_VERSION")
    need_eq(ctx.dll.version, version, "ofdium_version_string() must match public header")
    for code, name in ERROR_NAMES.items():
        need_eq(ctx.dll.error_string(code), name, f"ofdium_error_string({code})")
    need_eq(ctx.dll.error_string(99), "UNKNOWN", "ofdium_error_string(invalid)")

    options = OfdiumOptions()
    ctx.dll.lib.ofdium_options_init(ctypes.byref(options))
    need_eq(options.struct_size, 56, "options_init struct_size")
    need_eq(options.mode, MODE_AUTO, "options_init mode default")
    need_eq(options.font_policy, FONT_POLICY_AUTO, "options_init font_policy default")
    need_eq(options.first_page, 0, "options_init first_page default")
    need_eq(options.last_page, 0, "options_init last_page default")
    need_eq(options.fallback_dpi, 0, "options_init fallback_dpi default")
    need_eq(options.fallback_format, RASTER_PNG, "options_init fallback_format default")
    need_eq(options.jpeg_quality, 0, "options_init jpeg_quality default")
    need_eq(options.max_ops_per_page, 0, "options_init max_ops_per_page default")
    need_eq(options.flags, 0, "options_init flags default")
    need_eq(options.max_raster_pixels, 0, "options_init max_raster_pixels default")
    need(not options.password, "options_init password default NULL")

    callbacks = OfdiumCallbacks()
    ctx.dll.lib.ofdium_callbacks_init(ctypes.byref(callbacks))
    need_eq(callbacks.struct_size, 32, "callbacks_init struct_size")
    need(not callbacks.on_progress and not callbacks.on_log and not callbacks.user_data,
         "callbacks_init must zero callbacks")


# ---------------------------------------------------------------------------
# 用例：结构样本（AUTO / 选页 / 强制 RASTER）
# ---------------------------------------------------------------------------

@case("structure_auto_full")
def test_structure_auto_full(ctx: Context):
    pdf = ctx.data_dir / "structure.pdf"
    d, out, rc, err, rec = ctx.convert_checked("structure_auto_full", pdf, {})
    need_eq(rc, ERR_OK, f"structure AUTO conversion failed: {err}")
    rep = ctx.read_report(out)
    validate_report(ctx, rep, rc, err, out, {})
    validate_logs(rep, rec, rc)
    validate_progress(rec, 2, True)
    need_eq(rep["input"], {"page_count": 2, "selected_pages": 2, "first_page": 1, "last_page": 2,
                           "encrypted": False}, "structure input metadata")
    need(all(p["mode"] == "vector" for p in rep["pages"]), "structure AUTO pages should be vector")
    pkg = OfdPackage(out)
    check_structure_metadata(pkg)
    check_structure_full(pkg)


@case("structure_auto_page2_selected")
def test_structure_auto_page2(ctx: Context):
    pdf = ctx.data_dir / "structure.pdf"
    opt = {"first_page": 2, "last_page": 2}
    d, out, rc, err, rec = ctx.convert_checked("structure_auto_page2", pdf, opt)
    need_eq(rc, ERR_OK, f"structure page2 conversion failed: {err}")
    rep = ctx.read_report(out)
    validate_report(ctx, rep, rc, err, out, opt)
    validate_logs(rep, rec, rc)
    validate_progress(rec, 1, True)
    need_eq(rep["input"], {"page_count": 2, "selected_pages": 1, "first_page": 2, "last_page": 2,
                           "encrypted": False}, "structure selected input metadata")
    need_eq(rep["pages"][0]["source_page"], 2, "selected page source_page")
    pkg = OfdPackage(out)
    need_eq(len(pkg.page_ids), 1, "selected output page count")
    pid = pkg.page_ids[0]
    check_structure_metadata(pkg)
    # Chapter 1 目标是源页 1，选中页为 2 时必须过滤其 Goto（保留无动作节点或整体移除都可）。
    for node in pkg.outline:
        for act in node["actions"]:
            need(act["kind"] != "goto" or act["page_id"] == pid,
                 f"outline action must not point to filtered page: {act}")
    ch1 = find_outline_child(pkg.outline, "Chapter 1")
    if ch1 is not None:
        need_eq([a for a in ch1["actions"] if a["kind"] == "goto"], [],
                "Chapter 1 Goto to filtered page 1 must be removed")
    ch2 = find_outline_child(pkg.outline, "Chapter 2")
    need(ch2 is not None, "Chapter 2 bookmark must be retained on selected page 2")
    need_eq(goto_target(ch2), pid, "Chapter 2 must remap to output page")
    need_eq([c["title"] for c in ch2["children"]], ["Section 2.1"], "Section 2.1 bookmark retained")
    need_eq(goto_target(ch2["children"][0]), pid, "Section 2.1 must remap to output page")
    # 源页 2 的唯一链接指向源页 1（范围外），必须被过滤。
    need_eq(pkg.page_annotations(pid), [], "out-of-range internal link must be filtered")
    check_all_goto_targets(pkg.outline, set(pkg.page_ids))


@case("structure_auto_page1_selected")
def test_structure_auto_page1(ctx: Context):
    pdf = ctx.data_dir / "structure.pdf"
    opt = {"first_page": 1, "last_page": 1}
    d, out, rc, err, rec = ctx.convert_checked("structure_auto_page1", pdf, opt)
    need_eq(rc, ERR_OK, f"structure page1 conversion failed: {err}")
    rep = ctx.read_report(out)
    validate_report(ctx, rep, rc, err, out, opt)
    validate_logs(rep, rec, rc)
    pkg = OfdPackage(out)
    need_eq(len(pkg.page_ids), 1, "selected page1 output count")
    pid = pkg.page_ids[0]
    check_structure_metadata(pkg)
    check_all_goto_targets(pkg.outline, set(pkg.page_ids))
    ch1 = find_outline_child(pkg.outline, "Chapter 1")
    need(ch1 is not None, "Chapter 1 bookmark must exist on page 1 selection")
    need_eq(goto_target(ch1), pid, "Chapter 1 Goto target")
    # 目标是源页 2 的书签/子书签不得指向不存在的页；若保留则不能带 Goto。
    for title in ("Chapter 2", "Section 2.1"):
        node = find_outline_child(pkg.outline, title)
        if node is not None:
            need_eq([a for a in node["actions"] if a["kind"] == "goto"], [],
                    f"{title} Goto to filtered page 2 must be removed")
    need_eq(pkg.page_annotations(pid),
            [{"kind": "uri", "uri": "https://example.com/ofdium?x=1&y=2", "event": "CLICK"}],
            "page 1 URI link must be preserved on selected page 1")


@case("structure_raster_full_preserves_structure")
def test_structure_raster_full(ctx: Context):
    pdf = ctx.data_dir / "structure.pdf"
    opt = {"mode": MODE_RASTER, "fallback_dpi": 72}
    d, out, rc, err, rec = ctx.convert_checked("structure_raster_full", pdf, opt)
    need_eq(rc, ERR_OK, f"structure RASTER conversion failed: {err}")
    rep = ctx.read_report(out)
    validate_report(ctx, rep, rc, err, out, opt)
    validate_logs(rep, rec, rc)
    validate_progress(rec, 2, True)
    need_eq(rep["summary"]["pages_raster_forced"], 2, "RASTER pages count")
    for page in rep["pages"]:
        need_eq(page["mode"], "raster_forced", "RASTER page mode")
        need_eq(page["grade"], "C", "RASTER page grade")
        need_eq(page["raster_dpi"], 72, "RASTER page dpi must use fallback_dpi")
        need_eq(page["fallback_reasons"], [], "RASTER page must not carry fallback reasons")
        need_eq(page["objects"], RASTER_OBJECTS, "RASTER page objects counts")
    pkg = OfdPackage(out)
    check_structure_metadata(pkg)
    check_structure_full(pkg)  # 强制 RASTER 也不得丢失书签/链接
    for i in range(2):
        content = pkg.page_content(i)
        need(any(True for _ in content.iter(qn("ImageObject"))), f"RASTER page {i} missing ImageObject")


@case("structure_raster_page2_selected")
def test_structure_raster_page2(ctx: Context):
    pdf = ctx.data_dir / "structure.pdf"
    opt = {"mode": MODE_RASTER, "fallback_dpi": 72, "first_page": 2, "last_page": 2}
    d, out, rc, err, rec = ctx.convert_checked("structure_raster_page2", pdf, opt)
    need_eq(rc, ERR_OK, f"structure RASTER page2 failed: {err}")
    rep = ctx.read_report(out)
    validate_report(ctx, rep, rc, err, out, opt)
    validate_logs(rep, rec, rc)
    need_eq(rep["input"]["selected_pages"], 1, "RASTER selected_pages")
    need_eq(rep["pages"][0]["mode"], "raster_forced", "RASTER page2 mode")
    need_eq(rep["pages"][0]["source_page"], 2, "RASTER page2 source_page")
    pkg = OfdPackage(out)
    need_eq(len(pkg.page_ids), 1, "RASTER selected output page count")
    pid = pkg.page_ids[0]
    check_structure_metadata(pkg)
    check_all_goto_targets(pkg.outline, set(pkg.page_ids))
    ch2 = find_outline_child(pkg.outline, "Chapter 2")
    need(ch2 is not None, "RASTER selected page2 must retain Chapter 2 bookmark")
    need_eq(goto_target(ch2), pid, "RASTER Chapter 2 Goto remap")
    need_eq(goto_target(ch2["children"][0]), pid, "RASTER Section 2.1 Goto remap")
    need_eq(pkg.page_annotations(pid), [], "RASTER out-of-range internal link must be filtered")


@case("structure_deterministic")
def test_structure_deterministic(ctx: Context):
    pdf = ctx.data_dir / "structure.pdf"
    d = ctx.case_dir("structure_deterministic")
    out1 = d / "a.ofd"
    out2 = d / "b.ofd"
    rec1 = Recorder()
    rec2 = Recorder()
    rc1, err1 = ctx.dll.convert(pdf, out1, {}, rec1)
    rc2, err2 = ctx.dll.convert(pdf, out2, {}, rec2)
    need_eq(rc1, ERR_OK, f"determinism run 1 failed: {err1}")
    need_eq(rc2, ERR_OK, f"determinism run 2 failed: {err2}")
    need_eq(out1.read_bytes(), out2.read_bytes(), "two runs must produce byte-identical OFD (D-10)")
    need_eq(ctx.report_path(out1).read_bytes(), ctx.report_path(out2).read_bytes(),
            "two runs must produce byte-identical report (D-10)")
    rep = ctx.read_report(out1)
    validate_report(ctx, rep, rc1, err1, out1, {})
    validate_logs(rep, rec1, rc1)


# ---------------------------------------------------------------------------
# 用例：失败 / 取消 / 回退 报告与日志一致性
# ---------------------------------------------------------------------------

def only_entries(d: Path, expected: list, label: str) -> None:
    actual = sorted(p.name for p in d.iterdir())
    need_eq(actual, sorted(expected), f"{label}: unexpected directory entries / temp residue")


@case("failure_missing_input_report")
def test_failure_missing_input(ctx: Context):
    d = ctx.case_dir("failure_missing_input")
    out = d / "missing.ofd"
    rec = Recorder()
    rc, err = ctx.dll.convert(d / "no_such_input.pdf", out, {}, rec)
    need_eq(rc, ERR_IO, "missing input must return IO")
    need(not out.exists(), "missing input must not create output")
    rep = ctx.read_report(out)
    validate_report(ctx, rep, rc, err, out, {})
    validate_logs(rep, rec, rc)
    need_eq(rep["result"]["error"], "IO", "missing input report result")
    need_eq(rep["input"]["page_count"], 0, "missing input report page_count")
    need_eq(rep["pages"], [], "missing input report pages")
    only_entries(d, ["missing.ofd.report.json"], "missing input failure")


@case("failure_password_and_open_pdf")
def test_failure_password_and_open_pdf(ctx: Context):
    pdf = ctx.data_dir / "encrypted_rc4.pdf"
    # 1) 未提供口令
    d1, out1, rc, err, rec = ctx.convert_checked("failure_password_required", pdf, {})
    need_eq(rc, ERR_PASSWORD_REQUIRED, "encrypted PDF without password")
    need(not out1.exists(), "password-required failure must not output")
    rep = ctx.read_report(out1)
    validate_report(ctx, rep, rc, err, out1, {})
    validate_logs(rep, rec, rc)
    need_eq(rep["result"]["error"], "PASSWORD_REQUIRED", "password required report error")
    need_eq(rep["pages"], [], "password required report pages")
    only_entries(d1, ["out.ofd.report.json"], "password required failure")

    # 2) 错误口令
    d2, out2, rc, err, rec = ctx.convert_checked("failure_wrong_password", pdf, {"password": "bad"})
    need_eq(rc, ERR_WRONG_PASSWORD, "encrypted PDF wrong password")
    need(not out2.exists(), "wrong-password failure must not output")
    rep = ctx.read_report(out2)
    validate_report(ctx, rep, rc, err, out2, {"password": "bad"})
    validate_logs(rep, rec, rc)
    need_eq(rep["result"]["error"], "WRONG_PASSWORD", "wrong password report error")
    only_entries(d2, ["out.ofd.report.json"], "wrong password failure")

    # 3) 非 PDF 输入
    d3 = ctx.case_dir("failure_open_pdf")
    bad_pdf = d3 / "not_pdf.pdf"
    bad_pdf.write_bytes(b"this is not a pdf file\n")
    out3 = d3 / "out.ofd"
    rec = Recorder()
    rc, err = ctx.dll.convert(bad_pdf, out3, {}, rec)
    need_eq(rc, ERR_OPEN_PDF, "non-PDF input must return OPEN_PDF")
    need(not out3.exists(), "non-PDF failure must not output")
    rep = ctx.read_report(out3)
    validate_report(ctx, rep, rc, err, out3, {})
    validate_logs(rep, rec, rc)
    need_eq(rep["result"]["error"], "OPEN_PDF", "open PDF report error")
    need_eq(rep["pages"], [], "open PDF report pages")
    only_entries(d3, ["not_pdf.pdf", "out.ofd.report.json"], "open PDF failure")


@case("failure_invalid_range_report")
def test_failure_invalid_range(ctx: Context):
    pdf = ctx.data_dir / "simple.pdf"
    # 打开后范围越界：INVALID_ARGUMENT 且写报告，input.page_count 已知。
    d, out, rc, err, rec = ctx.convert_checked("failure_range_after_open", pdf, {"first_page": 5})
    need_eq(rc, ERR_INVALID_ARGUMENT, "out-of-range first_page")
    need(not out.exists(), "invalid range must not output")
    rep = ctx.read_report(out)
    validate_report(ctx, rep, rc, err, out, {"first_page": 5})
    validate_logs(rep, rec, rc)
    need_eq(rep["result"]["error"], "INVALID_ARGUMENT", "invalid range report error")
    need_eq(rep["input"]["page_count"], 2, "invalid range report must retain known page_count")
    need_eq(rep["pages"], [], "invalid range report pages")
    only_entries(d, ["out.ofd.report.json"], "invalid range after open")
    # 打开前参数校验失败（first > last）：按契约不写报告。
    d2 = ctx.case_dir("failure_range_pre_open")
    out2 = d2 / "out.ofd"
    rec2 = Recorder()
    rc2, err2 = ctx.dll.convert(pdf, out2, {"first_page": 2, "last_page": 1}, rec2)
    need_eq(rc2, ERR_INVALID_ARGUMENT, "pre-open invalid range")
    need(err2 != "", "pre-open invalid range must set error message")
    need(not out2.exists() and not ctx.report_path(out2).exists(),
         "pre-open parameter validation failure must not write output or report")
    only_entries(d2, [], "pre-open parameter failure")


@case("budget_fallback_and_vector_only")
def test_budget_fallback_and_vector_only(ctx: Context):
    pdf = ctx.data_dir / "simple.pdf"
    # AUTO：超图元预算 -> 显式整页回退 PAGE_BUDGET_EXCEEDED
    opt_auto = {"max_ops_per_page": 1}
    d1, out1, rc, err, rec = ctx.convert_checked("budget_auto_fallback", pdf, opt_auto)
    need_eq(rc, ERR_OK, f"AUTO budget fallback must succeed: {err}")
    rep = ctx.read_report(out1)
    validate_report(ctx, rep, rc, err, out1, opt_auto)
    validate_logs(rep, rec, rc)
    need_eq(len(rep["pages"]), 2, "AUTO budget pages")
    for page in rep["pages"]:
        need_eq(page["mode"], "raster_fallback", "budget fallback page mode")
        need("PAGE_BUDGET_EXCEEDED" in page["fallback_reasons"], "budget fallback reason code")
        need_eq(page["grade"], "C", "budget fallback page grade")
    need_eq(rep["summary"]["fallback_reason_counts"], {"PAGE_BUDGET_EXCEEDED": 2},
            "budget fallback reason counts")
    OfdPackage(out1)

    # VECTOR_ONLY：超图元预算 -> BUDGET_EXCEEDED，报告记录页号与原因码，不提交输出。
    opt_vo = {"mode": MODE_VECTOR_ONLY, "max_ops_per_page": 1}
    d2, out2, rc, err, rec = ctx.convert_checked("budget_vector_only", pdf, opt_vo)
    need_eq(rc, ERR_BUDGET_EXCEEDED, "VECTOR_ONLY over op budget")
    need(not out2.exists(), "VECTOR_ONLY failure must not output")
    rep = ctx.read_report(out2)
    validate_report(ctx, rep, rc, err, out2, opt_vo)
    validate_logs(rep, rec, rc)
    need_eq(rep["result"]["error"], "BUDGET_EXCEEDED", "budget vector-only report error")
    hit = [p for p in rep["pages"] if p["source_page"] == 1]
    need(len(hit) == 1, "VECTOR_ONLY budget report must include triggering page 1")
    need_eq(hit[0]["fallback_reasons"], ["PAGE_BUDGET_EXCEEDED"], "VECTOR_ONLY budget reasons")
    need_eq(hit[0]["grade"], "D", "VECTOR_ONLY budget page grade")
    need("PAGE_BUDGET_EXCEEDED" in err and re.search(r"\b1\b", err) is not None,
         f"VECTOR_ONLY budget error must contain page/reason: {err}")
    only_entries(d2, ["out.ofd.report.json"], "VECTOR_ONLY budget failure")


@case("io_and_report_write_failure_logs")
def test_io_and_report_write_logs(ctx: Context):
    pdf = ctx.data_dir / "simple.pdf"
    # 1) 输出目录不存在：IO，不自动创建目录；报告也写不出，必须通过 on_log 告警。
    d = ctx.case_dir("failure_output_dir_missing")
    out = d / "no_such_dir" / "out.ofd"
    rec = Recorder()
    rc, err = ctx.dll.convert(pdf, out, {}, rec)
    need_eq(rc, ERR_IO, "missing output directory must return IO")
    need(err != "", "missing output directory must set error message")
    need(not (d / "no_such_dir").exists(), "converter must not create missing output directory")
    need(not ctx.report_path(out).exists(), "report cannot exist in missing output directory")
    need(any(ev["level"] in (LOG_WARNING, LOG_ERROR) for ev in rec.logs),
         "report write failure must be alerted through on_log")
    for ev in rec.logs:
        need("\ufffd" not in ev["message"] and ev["message"] != "", "invalid log message")
    only_entries(d, [], "missing output dir failure")

    # 2) 输出可写但报告路径被目录占用：转换仍 OK，输出提交，仅日志告警（报告失败不改变状态）。
    d2 = ctx.case_dir("report_write_blocked")
    out2 = d2 / "out.ofd"
    report_path = ctx.report_path(out2)
    report_path.mkdir()
    rec = Recorder()
    rc, err = ctx.dll.convert(pdf, out2, {}, rec)
    need_eq(rc, ERR_OK, f"report write failure must not change status: {err}")
    need_eq(err, "", "successful conversion error buffer must be empty")
    need(out2.is_file(), "output must be committed even if report write fails")
    need(report_path.is_dir(), "blocked report path must remain a directory")
    OfdPackage(out2)
    need(any(ev["level"] in (LOG_WARNING, LOG_ERROR) for ev in rec.logs),
         "report write failure must be alerted through on_log WARNING/ERROR")
    for ev in rec.logs:
        need(ev["level"] in (LOG_DEBUG, LOG_INFO, LOG_WARNING, LOG_ERROR), f"invalid log level: {ev['level']}")
        need(ev["message"] != "" and "\ufffd" not in ev["message"], "invalid log message")
    need(not any(p.name.endswith(".tmp") or ".ofdium." in p.name for p in d2.iterdir()),
         "report write failure must not leave temp files")
    only_entries(d2, ["out.ofd", "out.ofd.report.json"], "report write blocked")


@case("cancel_stages_and_atomicity")
def test_cancel_stages(ctx: Context):
    pdf = ctx.data_dir / "simple.pdf"
    old_content = b"OLD-CONTENT-MUST-SURVIVE"
    cases = [
        ("opening", STAGE_OPENING, None),
        ("analyzing", STAGE_ANALYZING, None),
        ("converting_p0", STAGE_CONVERTING, 0),
        ("converting_p1", STAGE_CONVERTING, 1),
        ("finalizing", STAGE_FINALIZING, None),
    ]
    for label, stage, page_idx in cases:
        d = ctx.case_dir("cancel_" + label)
        out = d / "out.ofd"
        out.write_bytes(old_content)

        def cancel_rule(ev, _stage=stage, _idx=page_idx):
            return ev["stage"] == _stage and (_stage != STAGE_CONVERTING or ev["page_index"] == _idx)

        rec = Recorder(cancel_on=cancel_rule)
        rc, err = ctx.dll.convert(pdf, out, {}, rec)
        need_eq(rc, ERR_CANCELLED, f"cancel at {label} must return CANCELLED")
        need(rec.cancelled, f"cancel at {label} must hit progress callback")
        need_eq(rec.progress_after_cancel, 0, f"cancel at {label}: no progress callback after cancel")
        need_eq(out.read_bytes(), old_content, f"cancel at {label} must preserve pre-existing target")
        rep = ctx.read_report(out)
        validate_report(ctx, rep, rc, err, out, {})
        validate_logs(rep, rec, rc)
        validate_progress(rec, 2, False)
        need_eq(rep["result"]["error"], "CANCELLED", f"cancel at {label} report error")
        need_eq(rep["output"], {"pages_written": 0, "byte_size": 0}, f"cancel at {label} output block")
        if stage == STAGE_OPENING:
            need_eq(rep["input"]["page_count"], 0, "cancel at OPENING before open page_count")
        else:
            need_eq(rep["input"]["page_count"], 2, f"cancel at {label} page_count")
        if stage == STAGE_CONVERTING:
            need(len(rep["pages"]) <= page_idx,
                 f"cancel at page {page_idx} must only contain completed earlier pages")
            for p in rep["pages"]:
                need(p["source_page"] <= page_idx, f"cancel report must not include in-flight page: {p}")
        only_entries(d, ["out.ofd", "out.ofd.report.json"], f"cancel at {label}")


@case("cancel_writing_report_keeps_committed_output")
def test_cancel_writing_report(ctx: Context):
    pdf = ctx.data_dir / "simple.pdf"
    d = ctx.case_dir("cancel_writing_report")
    out = d / "out.ofd"
    rec = Recorder(cancel_on=lambda ev: ev["stage"] == STAGE_WRITING_REPORT)
    rc, err = ctx.dll.convert(pdf, out, {}, rec)
    need_eq(rc, ERR_OK, "cancel request after commit (WRITING_REPORT) must not change success")
    need_eq(err, "", "successful conversion error buffer must be empty")
    need(rec.cancelled, "WRITING_REPORT cancel callback must have fired")
    need_eq(rec.progress_after_cancel, 0, "no progress callbacks after WRITING_REPORT cancel")
    need(out.is_file(), "output must be committed")
    rep = ctx.read_report(out)
    validate_report(ctx, rep, rc, err, out, {})
    validate_logs(rep, rec, rc)
    validate_progress(rec, 2, True)
    need_eq(rep["result"]["error"], "OK", "report must record committed success")
    OfdPackage(out)


@case("fallback_pattern_report_and_logs")
def test_fallback_pattern(ctx: Context):
    pdf = ctx.data_dir / "pattern_fill.pdf"
    d1, out1, rc, err, rec = ctx.convert_checked("fallback_pattern_auto", pdf, {})
    need_eq(rc, ERR_OK, f"pattern AUTO fallback must succeed: {err}")
    rep = ctx.read_report(out1)
    validate_report(ctx, rep, rc, err, out1, {})
    validate_logs(rep, rec, rc)
    need_eq(len(rep["pages"]), 1, "pattern fallback page count")
    page = rep["pages"][0]
    need_eq(page["mode"], "raster_fallback", "pattern page mode")
    need_eq(page["fallback_reasons"], ["PATTERN"], "pattern fallback reason")
    need_eq(page["grade"], "C", "pattern fallback grade")
    need_eq(page["objects"], RASTER_OBJECTS, "pattern fallback objects")
    need_eq(rep["summary"]["fallback_reason_counts"], {"PATTERN": 1}, "pattern reason summary")
    pkg = OfdPackage(out1)
    content = pkg.page_content(0)
    need(any(True for _ in content.iter(qn("ImageObject"))), "pattern fallback page must contain ImageObject")

    opt_vo = {"mode": MODE_VECTOR_ONLY}
    d2, out2, rc, err, rec = ctx.convert_checked("fallback_pattern_vector_only", pdf, opt_vo)
    need_eq(rc, ERR_UNSUPPORTED_FEATURE, "pattern VECTOR_ONLY must return UNSUPPORTED_FEATURE")
    need(not out2.exists(), "VECTOR_ONLY failure must not commit output")
    rep = ctx.read_report(out2)
    validate_report(ctx, rep, rc, err, out2, opt_vo)
    validate_logs(rep, rec, rc)
    page = rep["pages"][0]
    need_eq(page["mode"], "vector", "VECTOR_ONLY failed page mode")
    need_eq(page["fallback_reasons"], ["PATTERN"], "VECTOR_ONLY failed page reasons")
    need_eq(page["grade"], "D", "VECTOR_ONLY failed page grade")
    need("PATTERN" in err and re.search(r"\b1\b", err) is not None,
         f"VECTOR_ONLY error must contain page and reason: {err}")
    need_eq(rep["result"]["message"], err, "report message matches error buffer")
    only_entries(d2, ["out.ofd.report.json"], "pattern vector-only failure")


@case("mupdf_repair_report_log_consistency")
def test_mupdf_repair_logs(ctx: Context):
    src = ctx.data_dir / "simple.pdf"
    data = src.read_bytes()
    matches = list(re.finditer(rb"startxref\s+(\d+)\s+%%EOF", data, re.S))
    need(len(matches) >= 1, "simple.pdf missing startxref trailer")
    m = matches[-1]
    corrupted = data[:m.start(1)] + b"999999" + data[m.end(1):]
    d = ctx.case_dir("repair_consistency")
    pdf = d / "repaired.pdf"
    pdf.write_bytes(corrupted)
    out = d / "repaired.ofd"
    rec = Recorder()
    rc, err = ctx.dll.convert(pdf, out, {}, rec)
    need_eq(rc, ERR_OK, f"repaired PDF must convert OK: {err}")
    rep = ctx.read_report(out)
    validate_report(ctx, rep, rc, err, out, {})
    validate_logs(rep, rec, rc)
    repair_warnings = [w for w in rep["warnings"]
                       if w["page"] is None and w["code"] in ("PDF_REPAIRED", "MUPDF_WARNING")]
    need(len(repair_warnings) >= 1, "corrupted xref PDF report must record PDF_REPAIRED/MUPDF_WARNING")
    codes = {w["code"] for w in repair_warnings}
    need(any(ev["level"] in (LOG_WARNING, LOG_ERROR) and any(c in ev["message"] for c in codes)
             for ev in rec.logs), "repair report warning must be mirrored to on_log")
    OfdPackage(out)

    if ctx.cli is not None:
        d2 = ctx.case_dir("repair_cli")
        cli_out = d2 / "repaired_cli.ofd"
        proc = subprocess.run(
            [str(ctx.cli), str(pdf), str(cli_out), "--mode", "auto"],
            capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120)
        need_eq(proc.returncode, 0, f"CLI repaired PDF conversion failed: {proc.stderr}")
        need(proc.stderr.strip() == "", f"D-48: MuPDF warnings must not print to CLI stderr: {proc.stderr!r}")
        need("wrote" in proc.stdout, f"CLI stdout missing wrote line: {proc.stdout!r}")
        rep2 = ctx.read_report(cli_out)
        validate_report(ctx, rep2, ERR_OK, "", cli_out, {})
        codes2 = {w["code"] for w in rep2["warnings"]
                  if w["page"] is None and w["code"] in ("PDF_REPAIRED", "MUPDF_WARNING")}
        need(len(codes2) >= 1, "CLI repaired report must record PDF_REPAIRED/MUPDF_WARNING")
        only_entries(d2, ["repaired_cli.ofd", "repaired_cli.ofd.report.json"], "repaired CLI run")


# ---------------------------------------------------------------------------
# 用例：V-03 / V-04 / V-05 自有最小样本（正反样本 + AUTO/VECTOR_ONLY 一致性）
# ---------------------------------------------------------------------------

@case("generated_samples_manifest")
def test_generated_manifest(ctx: Context):
    manifest_path = ctx.samples_dir / "manifest.json"
    need(manifest_path.is_file(), f"sample manifest missing: {manifest_path}")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    names = {s["name"] for s in manifest.get("samples", [])}
    expected = {
        "v03_evenodd_clip", "v03_degenerate_clip", "v04_skew_text", "v04_nonuniform_stroke",
        "v04_uniform_control", "v05_gradient_softmask", "v05_plain_shading",
    }
    need(expected.issubset(names), f"manifest missing samples: {expected - names}")
    for sample in manifest["samples"]:
        pdf = Path(sample["pdf"])
        need(pdf.is_file() and pdf.read_bytes().startswith(b"%PDF-"), f"generated PDF invalid: {pdf}")
        auto = sample["runs"]["auto"]
        need_eq(auto["rc"], 0, f"generated sample {sample['name']} AUTO conversion must succeed")
        need(Path(auto["ofd"]).is_file(), f"generated sample AUTO OFD missing: {auto['ofd']}")
        OfdPackage(Path(auto["ofd"]))


def feature_auto_convert(ctx: Context, name: str):
    pdf = feature_pdf(ctx, name)
    d, out, rc, err, rec = ctx.convert_checked("feature_" + name, pdf, {"mode": MODE_AUTO})
    need_eq(rc, ERR_OK, f"{name} AUTO conversion failed: {err}")
    rep = ctx.read_report(out)
    validate_report(ctx, rep, rc, err, out, {"mode": MODE_AUTO})
    validate_logs(rep, rec, rc)
    need_eq(len(rep["pages"]), 1, f"{name} expected single page")
    return pdf, out, rep, rec


@case("v03_evenodd_clip")
def test_v03_evenodd_clip(ctx: Context):
    pdf, out, rep, rec = feature_auto_convert(ctx, "v03_evenodd_clip")
    page = rep["pages"][0]
    if page["mode"] == "vector":
        need_eq(page["fallback_reasons"], [], "v03 evenodd vector page must not carry reasons")
        pkg = OfdPackage(out)
        content = pkg.page_content(0)
        path_objects, _, clip_paths = content_path_and_objects(content)
        # 必须把“洞”保留在矢量表达中：裁剪路径或填充路径至少有 2 个子路径且按 NonZero 归一化。
        hole_paths = []
        for el in list(path_objects) + list(clip_paths):
            abbrev = ""
            ad = el.find(qn("AbbreviatedData"))
            if ad is not None and ad.text:
                abbrev = ad.text
            if count_subpaths(abbrev) >= 2:
                hole_paths.append((el.tag, el.attrib.get("Rule")))
        need(len(hole_paths) >= 1,
             "v03 evenodd vector output silently lost the even-odd hole (no multi-subpath path)")
        need(any(rule == "NonZero" for _, rule in hole_paths),
             f"v03 evenodd hole must be normalized to Rule=NonZero (D-31), got {hole_paths}")
        need(page["objects"]["paths"] >= 1, "v03 evenodd vector page has no painted path")
    elif page["mode"] == "raster_fallback":
        need(len(page["fallback_reasons"]) > 0, "v03 fallback must carry explicit reason code")
    else:
        raise ContractError(f"v03 evenodd unexpected page mode: {page['mode']}")
    check_vector_only_consistency(ctx, "v03_evenodd_clip", pdf, rep, {"mode": MODE_AUTO})


@case("v03_degenerate_clip")
def test_v03_degenerate_clip(ctx: Context):
    pdf, out, rep, rec = feature_auto_convert(ctx, "v03_degenerate_clip")
    page = rep["pages"][0]
    if page["mode"] == "raster_fallback":
        need("COMPLEX_CLIP" in page["fallback_reasons"],
             f"degenerate clip fallback must record COMPLEX_CLIP: {page['fallback_reasons']}")
    elif page["mode"] == "vector":
        need_eq(page["fallback_reasons"], [], "v03 degenerate vector page must not carry reasons")
        # 精确表达只能是“空白无绘制”或保留空裁剪区；若绘制了路径却丢掉裁剪区即会整页铺红。
        need(page["objects"]["paths"] == 0 or page["objects"]["clips"] >= 1,
             "degenerate zero-area clip silently dropped while painting paths")
    else:
        raise ContractError(f"v03 degenerate unexpected page mode: {page['mode']}")
    check_vector_only_consistency(ctx, "v03_degenerate_clip", pdf, rep, {"mode": MODE_AUTO})


@case("v04_skew_text")
def test_v04_skew_text(ctx: Context):
    pdf, out, rep, rec = feature_auto_convert(ctx, "v04_skew_text")
    page = rep["pages"][0]
    if page["mode"] == "vector":
        need_eq(page["fallback_reasons"], [], "v04 skew vector page must not carry reasons")
        pkg = OfdPackage(out)
        content = pkg.page_content(0)
        path_objects, text_objects, _ = content_path_and_objects(content)
        if page["objects"]["text"] > 0 and text_objects:
            # 斜切文字必须以非正交 CTM 保留剪变；正交 CTM 等价于把剪变当成旋转而静默丢失。
            sheared = False
            for to in text_objects:
                ctm = parse_ctm(to.attrib.get("CTM"))
                a, b, c, d = ctm[0], ctm[1], ctm[2], ctm[3]
                n1 = math.hypot(a, b)
                n2 = math.hypot(c, d)
                if n1 > 1e-9 and n2 > 1e-9 and abs(a * c + b * d) > 1e-3 * n1 * n2:
                    sheared = True
                    break
            need(sheared, "v04 skew text emitted orthogonal CTM (shear silently lost)")
        elif page["objects"]["text"] == 0 and page["objects"]["paths"] > 0:
            # 轮廓化为路径属于合法精确表达，但必须显式记录文本语义降级（不静默丢失文本层）。
            warned = (any(w["code"] == "FONT_OUTLINED" for w in page["warnings"])
                      or any(f["strategy"] == "outlined" for f in page["fonts"]))
            need(warned, "v04 skew text outlined to paths without FONT_OUTLINED/strategy=outlined")
        else:
            raise ContractError("v04 skew text vector output silently lost content")
    elif page["mode"] == "raster_fallback":
        need(len(page["fallback_reasons"]) > 0, "v04 skew fallback must carry explicit reason code")
    else:
        raise ContractError(f"v04 skew unexpected page mode: {page['mode']}")
    check_vector_only_consistency(ctx, "v04_skew_text", pdf, rep, {"mode": MODE_AUTO})


@case("v04_nonuniform_stroke")
def test_v04_nonuniform_stroke(ctx: Context):
    pdf, out, rep, rec = feature_auto_convert(ctx, "v04_nonuniform_stroke")
    page = rep["pages"][0]
    if page["mode"] == "vector":
        need_eq(page["fallback_reasons"], [], "v04 stroke vector page must not carry reasons")
        pkg = OfdPackage(out)
        content = pkg.page_content(0)
        path_objects, _, _ = content_path_and_objects(content)
        need(len(path_objects) >= 1, "v04 nonuniform stroke vector output has no paths")
        stroked = [p for p in path_objects if p.attrib.get("Stroke") == "true"]
        filled = [p for p in path_objects if p.attrib.get("Fill") == "true"]
        if stroked:
            widths = set()
            for p in stroked:
                lw = p.attrib.get("LineWidth")
                need(lw is not None, "stroked PathObject missing LineWidth")
                widths.add(round(float(lw), 4))
            need(len(widths) >= 2,
                 f"v04 nonuniform stroke emitted as a single uniform stroked path (LineWidth={sorted(widths)}); "
                 "must convert to filled outline, split by orientation, or fall back")
        else:
            need(len(filled) >= 1, "v04 nonuniform stroke vector output neither stroked nor filled paths")
    elif page["mode"] == "raster_fallback":
        need(len(page["fallback_reasons"]) > 0, "v04 stroke fallback must carry explicit reason code")
    else:
        raise ContractError(f"v04 stroke unexpected page mode: {page['mode']}")
    check_vector_only_consistency(ctx, "v04_nonuniform_stroke", pdf, rep, {"mode": MODE_AUTO})


@case("v04_uniform_control")
def test_v04_uniform_control(ctx: Context):
    pdf, out, rep, rec = feature_auto_convert(ctx, "v04_uniform_control")
    page = rep["pages"][0]
    need_eq(page["mode"], "vector", "v04 uniform control must remain vector (no blanket fallback)")
    need_eq(page["fallback_reasons"], [], "v04 uniform control fallback reasons")
    need(page["objects"]["text"] >= 1, "v04 control text must be vector text")
    need(page["objects"]["paths"] >= 1, "v04 control stroke must be vector path")
    OfdPackage(out)
    check_vector_only_consistency(ctx, "v04_uniform_control", pdf, rep, {"mode": MODE_AUTO})


@case("v05_gradient_softmask")
def test_v05_gradient_softmask(ctx: Context):
    pdf, out, rep, rec = feature_auto_convert(ctx, "v05_gradient_softmask")
    page = rep["pages"][0]
    if page["mode"] == "raster_fallback":
        need("SOFT_MASK" in page["fallback_reasons"],
             f"v05 softmask fallback must record SOFT_MASK: {page['fallback_reasons']}")
        need_eq(page["grade"], "C", "v05 softmask fallback grade")
    elif page["mode"] == "vector":
        need_eq(page["fallback_reasons"], [], "v05 softmask vector page must not carry reasons")
        pkg = OfdPackage(out)
        content = pkg.page_content(0)
        path_objects, _, _ = content_path_and_objects(content)
        evidence = page["objects"]["images"] >= 1 or page["objects"]["shadings"] >= 1
        if not evidence:
            # 若无图片/渐变，至少须有非线性 Alpha 或多种填充颜色，否则等于把蒙版静默丢弃。
            alpha_varied = any(el.attrib.get("Alpha") not in (None, "255") for el in content.iter())
            fill_colors = set()
            for p in path_objects:
                fc = p.find(qn("FillColor"))
                if fc is not None:
                    fill_colors.add(json.dumps(fc.attrib, sort_keys=True))
            evidence = alpha_varied or len(fill_colors) >= 2
        need(evidence, "v05 gradient soft mask silently dropped in vector output "
                       "(no image/shading/alpha variation/multi-color representation)")
    else:
        raise ContractError(f"v05 softmask unexpected page mode: {page['mode']}")
    check_vector_only_consistency(ctx, "v05_gradient_softmask", pdf, rep, {"mode": MODE_AUTO})


@case("v05_plain_shading_control")
def test_v05_plain_shading_control(ctx: Context):
    pdf, out, rep, rec = feature_auto_convert(ctx, "v05_plain_shading")
    page = rep["pages"][0]
    need_eq(page["mode"], "vector", "v05 plain shading control must remain vector")
    need_eq(page["fallback_reasons"], [], "v05 plain shading control fallback reasons")
    need_eq(page["objects"]["shadings"], 1, "v05 plain shading control shading count")
    OfdPackage(out)
    check_vector_only_consistency(ctx, "v05_plain_shading", pdf, rep, {"mode": MODE_AUTO})


# ---------------------------------------------------------------------------
# 入口
# ---------------------------------------------------------------------------

def parse_args(argv):
    p = argparse.ArgumentParser(description="OFDium P1 黑盒契约回归（真实 DLL + CLI）")
    p.add_argument("--dll", required=True, help="OFDium.dll 路径")
    p.add_argument("--cli", default=None, help="ofdium-cli.exe 路径（可选，用于 CLI 产物与 D-48 stderr 检查）")
    p.add_argument("--data-dir", default=str(REPO_ROOT / "tests" / "data"), help="固定样本目录")
    p.add_argument("--work-dir", default=str(REPO_ROOT / "build" / "p1-contract"),
                   help="唯一临时工作目录（默认 build/p1-contract）")
    p.add_argument("--generate-only", action="store_true", help="只生成 V-03/V-04/V-05 样本与复核产物后退出")
    p.add_argument("--filter", default=None, help="只运行名称包含该子串的用例")
    p.add_argument("--verbose", action="store_true", help="失败时输出完整堆栈")
    return p.parse_args(argv)


def main(argv) -> int:
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    args = parse_args(argv)
    try:
        ctx = Context(args)
    except Exception as exc:
        print(f"SETUP ERROR: {exc}", file=sys.stderr)
        return 2

    # 先无条件生成自有样本与复核产物（即使后续断言失败也可人工像素复核）。
    try:
        generate_samples(ctx)
    except Exception as exc:
        print(f"SAMPLE GENERATION ERROR: {exc}", file=sys.stderr)
        return 2
    print(f"generated samples for pixel review: {ctx.samples_dir}")
    print(f"sample manifest: {ctx.samples_dir / 'manifest.json'}")
    if args.generate_only:
        return 0

    selected = [(name, fn) for name, fn in CASES if not args.filter or args.filter in name]
    if not selected:
        print(f"no test matched filter: {args.filter}", file=sys.stderr)
        return 2

    passed = 0
    failures = []
    for name, fn in selected:
        try:
            fn(ctx)
            passed += 1
            print(f"PASS {name}")
        except Exception as exc:
            failures.append((name, exc))
            print(f"FAIL {name}: {exc}")
            if args.verbose:
                import traceback
                traceback.print_exc()

    print(f"\nP1 contract summary: {passed}/{len(selected)} passed, {len(failures)} failed")
    if failures:
        print("FAILED CASES:")
        for name, exc in failures:
            print(f"  - {name}: {exc}")
        print(f"artifacts kept under: {ctx.work_dir}")
        return 1
    print(f"artifacts kept under: {ctx.work_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
