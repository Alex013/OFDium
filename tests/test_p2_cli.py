#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""OFDium P2 CLI 严格参数解析黑盒回归。

覆盖目标（D-55，CLI 仅链接公开 C ABI v1）：
- --help / -h / --version：输出对齐公开头文件版本宏（1.0.0）与 ABI v1，退出码 0；
- 保留既有合法语法与静默默认：位置参数可选项任意交错、选项别名（vector_only、
  prefer_text、prefer_visual、jpg）、未指定选项时使用库默认值；
- 严格报错（退出码 2，stdout 为空，stderr 明确指出选项与原因）：未知选项、
  缺参、数值溢出/负值/尾随垃圾/非法范围、非法枚举、重复选项、多余位置参数、
  首页大于末页；
- 转换失败返回 1，stderr 保留 "conversion failed [错误码]: ..." 格式；
- 口令永不回显（包括重复选项、未知格式与库错误）；
- 路径与原样 CP_ACP 口令字节直传：中文/空格路径、以 '-' 开头的路径（-- 分隔）、
  输入=输出/报告的实际文件冲突（相对路径、大小写、点段、硬链接、报告路径冲突）；
- 所有临时产物只写入 --work-dir 下的独立子目录，不改动仓库其他位置。

用法：
  python tests/test_p2_cli.py --cli build/release/bin/Release/ofdium-cli.exe \
      --data-dir tests/data --work-dir build/p2_cli_tmp
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
HEADER_PATH = REPO_ROOT / "include" / "ofdium" / "ofdium.h"

# D-55/D-59：产品版本对齐发布标签 v1.0.0，ABI 仍为 v1。
EXPECTED_VERSION = "1.0.0"
EXPECTED_ABI = "1"
EXPECTED_VERSION_LINE = f"ofdium-cli {EXPECTED_VERSION} (ABI v{EXPECTED_ABI})\n"

CLI: Path | None = None
DATA_DIR: Path | None = None
CASES_DIR: Path | None = None


class CliTestError(AssertionError):
    pass


def need(cond: bool, message: str) -> None:
    if not cond:
        raise CliTestError(message)


def decode_acp(data: bytes) -> str:
    # CLI 的 stdout 输出原始窄字符路径，库错误信息为 ASCII/UTF-8 英文文本；
    # 本项目仅面向 Windows，用系统 ANSI 代码页解码可同时匹配两者。
    # Windows 文本模式会把 '\n' 转为 '\r\n'；测试侧统一为 LF，但不放宽单行/整行断言。
    return data.decode("mbcs", errors="replace").replace("\r\n", "\n")


@dataclass
class CliResult:
    rc: int
    stdout: str
    stderr: str
    stdout_raw: bytes
    stderr_raw: bytes


def run_cli(args: list[object], cwd: Path | None = None, timeout: int = 120) -> CliResult:
    assert CLI is not None
    proc = subprocess.run(
        [str(CLI), *[str(a) for a in args]],
        cwd=str(cwd) if cwd is not None else None,
        capture_output=True,
        timeout=timeout,
    )
    return CliResult(
        rc=proc.returncode,
        stdout=decode_acp(proc.stdout),
        stderr=decode_acp(proc.stderr),
        stdout_raw=proc.stdout,
        stderr_raw=proc.stderr,
    )


def case_dir(name: str) -> Path:
    assert CASES_DIR is not None
    d = CASES_DIR / name
    if d.exists():
        shutil.rmtree(d)
    d.mkdir(parents=True)
    return d


def data_file(name: str) -> Path:
    assert DATA_DIR is not None
    p = DATA_DIR / name
    need(p.is_file(), f"missing fixture: {p}")
    return p


def parse_header_version() -> tuple[str, str]:
    text = HEADER_PATH.read_text(encoding="utf-8")
    m_ver = re.search(r'#define\s+OFDIUM_VERSION_STRING\s+"([^"]+)"', text)
    m_abi = re.search(r"#define\s+OFDIUM_ABI_VERSION\s+(\d+)u?", text)
    m_major = re.search(r"#define\s+OFDIUM_VERSION_MAJOR\s+(\d+)u?", text)
    m_minor = re.search(r"#define\s+OFDIUM_VERSION_MINOR\s+(\d+)u?", text)
    m_patch = re.search(r"#define\s+OFDIUM_VERSION_PATCH\s+(\d+)u?", text)
    need(all([m_ver, m_abi, m_major, m_minor, m_patch]), "public header version macros not found")
    version = m_ver.group(1)
    abi = m_abi.group(1)
    numeric = f"{m_major.group(1)}.{m_minor.group(1)}.{m_patch.group(1)}"
    need(version == numeric, f"OFDIUM_VERSION_STRING {version!r} mismatches numeric macros {numeric!r}")
    return version, abi


def expect_usage_error(
    args: list[object],
    contains: list[str],
    forbidden: list[str] | None = None,
    cwd: Path | None = None,
) -> CliResult:
    res = run_cli(args, cwd=cwd)
    need(res.rc == 2, f"expected usage exit 2 for {args!r}, got rc={res.rc}, stderr={res.stderr!r}")
    need(res.stdout == "", f"usage error must keep stdout empty for {args!r}, got {res.stdout!r}")
    need("error" in res.stderr.lower(), f"usage error must explain problem for {args!r}, got {res.stderr!r}")
    for token in contains:
        need(token in res.stderr, f"stderr for {args!r} missing {token!r}: {res.stderr!r}")
    for token in forbidden or []:
        need(token not in res.stderr, f"stderr for {args!r} leaked {token!r}: {res.stderr!r}")
        need(token not in res.stdout, f"stdout for {args!r} leaked {token!r}: {res.stdout!r}")
    return res


def expect_success(res: CliResult, out: Path, label: str) -> None:
    need(res.rc == 0, f"{label}: expected rc=0, got {res.rc}, stderr={res.stderr!r}")
    need(res.stderr == "", f"{label}: successful run must keep stderr empty, got {res.stderr!r}")
    need(out.is_file(), f"{label}: output not created: {out}")
    need("wrote " in res.stdout, f"{label}: stdout missing wrote line: {res.stdout!r}")


# ---------------------------------------------------------------------------
# 01 帮助与版本：对齐公开头文件宏 1.0.0 / ABI v1
# ---------------------------------------------------------------------------


def test_help_and_version() -> None:
    version, abi = parse_header_version()
    need(version == EXPECTED_VERSION, f"D-55 requires header version {EXPECTED_VERSION}, got {version}")
    need(abi == EXPECTED_ABI, f"D-55 requires header ABI v{EXPECTED_ABI}, got v{abi}")

    d = case_dir("help_version")
    for flag in ("--help", "-h"):
        res = run_cli([flag])
        need(res.rc == 0, f"{flag}: expected rc=0, got {res.rc}")
        need(res.stderr == "", f"{flag}: help must not write stderr: {res.stderr!r}")
        for token in (
            "usage:",
            "<input.pdf>",
            "<output.ofd>",
            "--mode",
            "--font-policy",
            "--dpi",
            "--format",
            "--quality",
            "--first",
            "--last",
            "--password",
            "--version",
            "--help",
            "exit code",
        ):
            need(token in res.stdout, f"{flag}: help missing {token!r}: {res.stdout!r}")

    res = run_cli(["--version"])
    need(res.rc == 0, f"--version: expected rc=0, got {res.rc}, stderr={res.stderr!r}")
    need(res.stderr == "", f"--version must not write stderr: {res.stderr!r}")
    need(
        res.stdout == EXPECTED_VERSION_LINE,
        f"--version output mismatch: expected {EXPECTED_VERSION_LINE!r}, got {res.stdout!r}",
    )
    need(EXPECTED_VERSION in res.stdout and f"ABI v{EXPECTED_ABI}" in res.stdout, "version/ABI token missing")

    # --help/--version 作为选项出现时立即成功退出，不执行转换、不产生输出文件。
    pdf = data_file("simple.pdf")
    out = d / "help_should_not_convert.ofd"
    for args in (
        [pdf, out, "--help"],
        ["--help", pdf, out],
        [pdf, out, "--version"],
        ["--version", pdf, out],
    ):
        res = run_cli(args)
        need(res.rc == 0, f"{args!r}: expected rc=0, got {res.rc}, stderr={res.stderr!r}")
        need(not out.exists(), f"{args!r}: help/version must not convert")
        need(not Path(str(out) + ".report.json").exists(), f"{args!r}: help/version must not write report")


# ---------------------------------------------------------------------------
# 02 位置参数：缺少/多余，明确提示
# ---------------------------------------------------------------------------


def test_positional_errors() -> None:
    d = case_dir("positional")
    pdf = data_file("simple.pdf")
    out = d / "out.ofd"

    expect_usage_error([], ["missing", "<input.pdf>", "<output.ofd>"])
    expect_usage_error([pdf], ["missing", "<output.ofd>"])
    expect_usage_error(["foo"], ["missing", "<output.ofd>"])
    expect_usage_error([pdf, out, "extra.ofd"], ["unexpected extra", "extra.ofd"])
    expect_usage_error(["--mode", "auto"], ["missing", "<input.pdf>", "<output.ofd>"])
    expect_usage_error([pdf, "--mode", "auto"], ["missing", "<output.ofd>"])
    expect_usage_error(["--", pdf, out, "extra2.ofd"], ["unexpected extra", "extra2.ofd"])
    need(not out.exists(), "positional usage errors must not create output")


# ---------------------------------------------------------------------------
# 03 未知选项 / 缺参 / 不支持的 '=' 语法
# ---------------------------------------------------------------------------


def test_unknown_and_missing_values() -> None:
    d = case_dir("unknown_missing")
    pdf = data_file("simple.pdf")
    out = d / "out.ofd"

    unknown_cases = [
        ["--bogus"],
        ["-x"],
        ["--modee", "auto"],
        ["--dpi=150"],
        ["--report", "auto"],
    ]
    for extra in unknown_cases:
        expect_usage_error([pdf, out, *extra], ["unknown option", extra[0]])
        need(not out.exists(), f"unknown option {extra[0]!r} must not create output")

    secret = "SuperSecret=42"
    expect_usage_error(
        [pdf, out, f"--password={secret}"],
        ["--password", "does not accept", "="],
        forbidden=[secret],
    )
    need(not out.exists(), "invalid password option syntax must not create output")

    value_options = ("--mode", "--font-policy", "--dpi", "--format", "--quality", "--first", "--last", "--password")
    for opt in value_options:
        expect_usage_error([pdf, out, opt], ["missing value", opt])
        need(not out.exists(), f"missing value for {opt} must not create output")

    # 除 --password 外，后随选项以 "--" 开头时按缺参处理，不能被吞作取值。
    expect_usage_error([pdf, out, "--dpi", "--mode", "auto"], ["missing value", "--dpi"])
    expect_usage_error([pdf, out, "--mode", "--dpi", "150"], ["missing value", "--mode"])
    expect_usage_error([pdf, out, "--format", "--mode", "auto"], ["missing value", "--format"])
    expect_usage_error([pdf, out, "--first", "--last", "2"], ["missing value", "--first"])
    expect_usage_error([pdf, out, "--quality", "--format", "jpeg"], ["missing value", "--quality"])


# ---------------------------------------------------------------------------
# 04 数值选项：溢出、负值、尾随垃圾、边界与非法范围
# ---------------------------------------------------------------------------


def test_numeric_validation() -> None:
    d = case_dir("numeric")
    pdf = data_file("simple.pdf")

    bad_dpi = [
        ("abc", "plain decimal integer"),
        ("", "empty"),
        ("72 ", "trailing"),
        (" 72", "plain decimal integer"),
        ("72x", "trailing"),
        ("3.5", "trailing"),
        ("0x48", "trailing"),
        ("1e3", "trailing"),
        ("-1", "negative"),
        ("-300", "negative"),
        ("+300", "leading"),
        ("71", "out of range"),
        ("0", "out of range"),
        ("1201", "out of range"),
        ("4294967296", "out of range"),
        ("999999999999999999999999999999", "out of range"),
    ]
    for idx, (value, keyword) in enumerate(bad_dpi):
        out = d / f"dpi_bad_{idx}.ofd"
        res = expect_usage_error([pdf, out, "--dpi", value], ["--dpi", keyword])
        need(not out.exists(), f"invalid --dpi {value!r} must not create output")
        need(res.rc == 2, "invalid --dpi must return 2")

    for value in ("72", "1200"):
        out = d / f"dpi_ok_{value}.ofd"
        expect_success(run_cli([pdf, out, "--dpi", value]), out, f"--dpi {value}")

    bad_quality = [
        ("", "empty"),
        ("-5", "negative"),
        ("+90", "leading"),
        ("abc", "plain decimal integer"),
        ("90x", "trailing"),
        ("0", "out of range"),
        ("101", "out of range"),
        ("4294967296", "out of range"),
        ("999999999999999999999999999999", "out of range"),
    ]
    for idx, (value, keyword) in enumerate(bad_quality):
        out = d / f"quality_bad_{idx}.ofd"
        expect_usage_error([pdf, out, "--quality", value], ["--quality", keyword])
        need(not out.exists(), f"invalid --quality {value!r} must not create output")

    for value in ("1", "100"):
        out = d / f"quality_ok_{value}.ofd"
        res = run_cli([pdf, out, "--mode", "raster", "--format", "jpeg", "--last", "1", "--dpi", "72", "--quality", value])
        expect_success(res, out, f"--quality {value}")

    bad_pages = [
        ("", "empty"),
        ("-1", "negative"),
        ("+1", "leading"),
        ("abc", "plain decimal integer"),
        ("1x", "trailing"),
        ("0", "out of range"),
        ("4294967296", "out of range"),
        ("999999999999999999999999999999", "out of range"),
    ]
    for opt in ("--first", "--last"):
        for idx, (value, keyword) in enumerate(bad_pages):
            out = d / f"page_bad_{opt.strip('-')}_{idx}.ofd"
            expect_usage_error([pdf, out, opt, value], [opt, keyword])
            need(not out.exists(), f"invalid {opt} {value!r} must not create output")

    # 首页大于末页属于参数错误（退出码 2），与选项出现顺序无关。
    for args in (
        [pdf, d / "range1.ofd", "--first", "5", "--last", "3"],
        [pdf, d / "range2.ofd", "--last", "3", "--first", "5"],
        [pdf, d / "range3.ofd", "--first", "2", "--last", "1"],
    ):
        expect_usage_error(args, ["invalid page range", "--first", "--last"])
    need(not (d / "range1.ofd").exists() and not (d / "range2.ofd").exists() and not (d / "range3.ofd").exists(),
         "invalid page range must not create output")

    # 合法边界：1..4294967295 由 CLI 接受；超出实际页数由库返回 INVALID_ARGUMENT（退出码 1）。
    out = d / "range_ok.ofd"
    expect_success(run_cli([pdf, out, "--first", "1", "--last", "1"]), out, "--first 1 --last 1")
    out = d / "range_first2.ofd"
    expect_success(run_cli([pdf, out, "--first", "2"]), out, "--first 2")
    out = d / "range_last1.ofd"
    expect_success(run_cli([pdf, out, "--last", "1"]), out, "--last 1")

    out = d / "range_u32max.ofd"
    res = run_cli([pdf, out, "--first", "4294967295", "--last", "4294967295"])
    need(res.rc == 1, f"UINT32_MAX page range accepted by CLI should fail in library with rc=1, got {res.rc}: {res.stderr!r}")
    need("conversion failed" in res.stderr and "INVALID_ARGUMENT" in res.stderr,
         f"UINT32_MAX page range expected INVALID_ARGUMENT: {res.stderr!r}")
    need(not out.exists(), "failed page range must not create output")


# ---------------------------------------------------------------------------
# 05 枚举选项：非法值拒绝，既有别名保持可用
# ---------------------------------------------------------------------------


def test_enum_validation_and_aliases() -> None:
    d = case_dir("enums")
    pdf = data_file("simple.pdf")

    for value in ("AUTO", "Vector-Only", "vector", "vector-onlyy", "raster2", "auto ", " auto", ""):
        out = d / f"mode_bad_{abs(hash(value))}.ofd"
        expect_usage_error([pdf, out, "--mode", value], ["--mode", "invalid value"])
        need(not out.exists(), f"invalid --mode {value!r} must not create output")

    for value in ("AUTO", "prefertext", "PREFER-TEXT", "prefer-visual2", "auto ", ""):
        out = d / f"font_bad_{abs(hash(value))}.ofd"
        expect_usage_error([pdf, out, "--font-policy", value], ["--font-policy", "invalid value"])
        need(not out.exists(), f"invalid --font-policy {value!r} must not create output")

    for value in ("JPG", "pngg", "gif", "jpg ", " jpeg", ""):
        out = d / f"format_bad_{abs(hash(value))}.ofd"
        expect_usage_error([pdf, out, "--format", value], ["--format", "invalid value"])
        need(not out.exists(), f"invalid --format {value!r} must not create output")

    for idx, mode in enumerate(("auto", "vector-only", "vector_only", "raster")):
        out = d / f"mode_ok_{idx}.ofd"
        args = [pdf, out, "--mode", mode, "--last", "1"]
        if mode == "raster":
            args += ["--dpi", "72"]
        expect_success(run_cli(args), out, f"--mode {mode}")

    for idx, policy in enumerate(("auto", "prefer-text", "prefer_text", "prefer-visual", "prefer_visual")):
        out = d / f"font_ok_{idx}.ofd"
        # 字体策略只验证语法与别名兼容；使用 raster 单页避免重复替换字体耗时。
        args = [pdf, out, "--mode", "raster", "--last", "1", "--dpi", "72", "--font-policy", policy]
        expect_success(run_cli(args), out, f"--font-policy {policy}")

    for idx, fmt in enumerate(("png", "jpeg", "jpg")):
        out = d / f"format_ok_{idx}.ofd"
        res = run_cli([pdf, out, "--mode", "raster", "--format", fmt, "--last", "1", "--dpi", "72", "--quality", "50"])
        expect_success(res, out, f"--format {fmt}")


# ---------------------------------------------------------------------------
# 06 重复选项：同类选项只能出现一次，口令重复不得回显
# ---------------------------------------------------------------------------


def test_duplicate_options() -> None:
    d = case_dir("duplicates")
    pdf = data_file("simple.pdf")

    pairs = [
        ("--mode", ["auto", "raster"]),
        ("--font-policy", ["auto", "prefer-text"]),
        ("--dpi", ["150", "300"]),
        ("--dpi", ["150", "150"]),
        ("--format", ["png", "jpeg"]),
        ("--quality", ["80", "90"]),
        ("--first", ["1", "2"]),
        ("--last", ["2", "1"]),
        ("--mode", ["auto", "auto"]),
    ]
    for idx, (opt, values) in enumerate(pairs):
        out = d / f"dup_{idx}.ofd"
        res = expect_usage_error(
            [pdf, out, opt, values[0], opt, values[1]],
            ["duplicate option", opt],
        )
        need(not out.exists(), f"duplicate {opt} must not create output")
        # 重复选项错误不应执行转换。
        need("conversion failed" not in res.stderr, "duplicate must be handled before conversion")

    enc = data_file("encrypted_rc4.pdf")
    secret1 = "secret-one"
    secret2 = "secret-two"
    out = d / "dup_password.ofd"
    expect_usage_error(
        [enc, out, "--password", secret1, "--password", secret2],
        ["duplicate option", "--password"],
        forbidden=[secret1, secret2],
    )
    need(not out.exists(), "duplicate --password must not create output")
    need(not Path(str(out) + ".report.json").exists(), "duplicate --password must not write report")


# ---------------------------------------------------------------------------
# 07 口令：CP_ACP 原样传递、错误码与绝不回显
# ---------------------------------------------------------------------------


def pick_acp_text(candidates: list[str]) -> str | None:
    for text in candidates:
        try:
            text.encode("mbcs", errors="strict")
        except UnicodeEncodeError:
            continue
        return text
    return None


def test_password_handling() -> None:
    d = case_dir("password")
    enc = data_file("encrypted_rc4.pdf")

    # 未提供口令 -> PASSWORD_REQUIRED，退出码 1。
    out = d / "no_password.ofd"
    res = run_cli([enc, out])
    need(res.rc == 1, f"missing password expected rc=1, got {res.rc}: {res.stderr!r}")
    need("conversion failed" in res.stderr and "PASSWORD_REQUIRED" in res.stderr,
         f"expected PASSWORD_REQUIRED: {res.stderr!r}")
    need(not out.exists(), "password-required failure must not create output")

    # 错误口令 -> WRONG_PASSWORD，且任何输出都不得包含口令明文。
    secret = "SuperSecret!42"
    out = d / "wrong_password.ofd"
    res = run_cli([enc, out, "--password", secret])
    need(res.rc == 1, f"wrong password expected rc=1, got {res.rc}: {res.stderr!r}")
    need("conversion failed" in res.stderr and "WRONG_PASSWORD" in res.stderr,
         f"expected WRONG_PASSWORD: {res.stderr!r}")
    need(secret not in res.stderr and secret not in res.stdout, "password must never be echoed")
    need(secret.encode("ascii") not in res.stderr_raw and secret.encode("ascii") not in res.stdout_raw,
         "password bytes must never be echoed")
    need(not out.exists(), "wrong password must not create output")

    # 正确口令（CP_ACP 窄字符）-> 成功。
    out = d / "correct_password.ofd"
    res = run_cli([enc, out, "--password", "test123"])
    expect_success(res, out, "correct password")
    need(Path(str(out) + ".report.json").is_file(), "successful run must write sidecar report")

    # 提供空串口令视为已提供口令尝试 -> WRONG_PASSWORD，而不是 PASSWORD_REQUIRED。
    out = d / "empty_password.ofd"
    res = run_cli([enc, out, "--password", ""])
    need(res.rc == 1, f"empty password expected rc=1, got {res.rc}: {res.stderr!r}")
    need("WRONG_PASSWORD" in res.stderr, f"empty password expected WRONG_PASSWORD: {res.stderr!r}")
    need("PASSWORD_REQUIRED" not in res.stderr, "empty password is provided, not missing")
    need(not out.exists(), "empty password must not create output")

    # 口令以 "--" 开头仍按字面取值，不被误当作选项，也不回显。
    dash_secret = "--not-an-option"
    out = d / "dash_password.ofd"
    res = run_cli([enc, out, "--password", dash_secret])
    need(res.rc == 1, f"dash password expected rc=1, got {res.rc}: {res.stderr!r}")
    need("WRONG_PASSWORD" in res.stderr, f"dash password expected WRONG_PASSWORD: {res.stderr!r}")
    need(dash_secret not in res.stderr and dash_secret not in res.stdout, "dash password must not be echoed")
    need(not out.exists(), "dash password must not create output")

    # 非 ASCII 口令：仅在系统 ACP 可编码时验证原样直传（仍应得到 WRONG_PASSWORD 而非参数错误）。
    non_ascii = pick_acp_text(["口令测试", "密碼測試", "密碼", "测试口令"])
    if non_ascii is not None:
        out = d / "non_ascii_password.ofd"
        res = run_cli([enc, out, "--password", non_ascii])
        need(res.rc == 1, f"non-ASCII password expected rc=1, got {res.rc}: {res.stderr!r}")
        need("WRONG_PASSWORD" in res.stderr, f"non-ASCII password expected WRONG_PASSWORD: {res.stderr!r}")
        need(non_ascii not in res.stderr and non_ascii not in res.stdout, "non-ASCII password must not be echoed")
        need(not out.exists(), "non-ASCII password must not create output")


# ---------------------------------------------------------------------------
# 08 实际路径：CP_ACP 直传、相对路径、-- 分隔与真实文件冲突
# ---------------------------------------------------------------------------


def test_paths_and_conflicts() -> None:
    d = case_dir("paths")
    src = data_file("simple.pdf")

    # 8.1 中文+空格路径（ACP 可编码）原样直传。
    name_dir = pick_acp_text(["中文 目录", "路徑 目錄", "中文 路径", "data 目录"])
    if name_dir is None:
        name_dir = "data dir"
    in_dir = d / name_dir
    in_dir.mkdir()
    pdf = in_dir / "输入 文件.pdf"
    shutil.copyfile(src, pdf)
    out = in_dir / "输出 文件.ofd"
    res = run_cli([pdf, out])
    expect_success(res, out, "ACP path with spaces")
    need(Path(str(out) + ".report.json").is_file(), "ACP output must write sidecar report")
    need("wrote " in res.stdout, "stdout must report output path")

    # 8.2 相对路径（cwd 位于子目录）。
    out_rel = in_dir / "相对 输出.ofd"
    res = run_cli([f"{name_dir}/输入 文件.pdf", f"{name_dir}/相对 输出.ofd"], cwd=d)
    expect_success(res, out_rel, "relative ACP path")

    # 8.3 以 '-' 开头的文件名需要 '--' 选项终止符。
    dash_dir = case_dir("paths_dash")
    dash_src = dash_dir / "-dash input.pdf"
    shutil.copyfile(src, dash_src)
    dash_out = dash_dir / "-dash output.ofd"
    res = run_cli(["--", "-dash input.pdf", "-dash output.ofd"], cwd=dash_dir)
    expect_success(res, dash_out, "'--' option terminator")

    # 8.4 输入=输出（相对路径 vs 绝对路径、大小写别名、点段、硬链接、报告冲突）。
    conflict = case_dir("conflict")
    real = conflict / "input.pdf"
    shutil.copyfile(src, real)
    original = real.read_bytes()

    res = run_cli([real, "input.pdf"], cwd=conflict)
    need(res.rc == 1, f"same file relative/absolute expected rc=1, got {res.rc}: {res.stderr!r}")
    need("conversion failed" in res.stderr and "INVALID_ARGUMENT" in res.stderr,
         f"same file expected INVALID_ARGUMENT: {res.stderr!r}")
    need(real.read_bytes() == original, "input must not be overwritten on conflict")
    need(not (conflict / "input.pdf.report.json").exists(), "conflict must not write report")

    res = run_cli([conflict / "INPUT.PDF", real])
    need(res.rc == 1, f"case alias same file expected rc=1, got {res.rc}: {res.stderr!r}")
    need("INVALID_ARGUMENT" in res.stderr, f"case alias expected INVALID_ARGUMENT: {res.stderr!r}")
    need(real.read_bytes() == original, "input must not be overwritten on case alias conflict")

    (conflict / "sub").mkdir()
    res = run_cli(["input.pdf", "sub/../input.pdf"], cwd=conflict)
    need(res.rc == 1, f"dot segment same file expected rc=1, got {res.rc}: {res.stderr!r}")
    need("INVALID_ARGUMENT" in res.stderr, f"dot segment expected INVALID_ARGUMENT: {res.stderr!r}")
    need(real.read_bytes() == original, "input must not be overwritten on dot segment conflict")

    alias = conflict / "alias_of_input.ofd"
    try:
        os.link(real, alias)
        hardlink_supported = True
    except OSError:
        hardlink_supported = False
    if hardlink_supported:
        res = run_cli([real, alias])
        need(res.rc == 1, f"hard link same file expected rc=1, got {res.rc}: {res.stderr!r}")
        need("INVALID_ARGUMENT" in res.stderr, f"hard link expected INVALID_ARGUMENT: {res.stderr!r}")
        need(real.read_bytes() == original and alias.read_bytes() == original,
             "hard link conflict must leave both paths unchanged")

    # 报告路径固定为 <ofd_path>.report.json，不得与输入文件实际指向同一文件。
    report_input = conflict / "doc.ofd.report.json"
    report_bytes = b"placeholder-input"
    report_input.write_bytes(report_bytes)
    res = run_cli([report_input, conflict / "doc.ofd"])
    need(res.rc == 1, f"report/input conflict expected rc=1, got {res.rc}: {res.stderr!r}")
    need("INVALID_ARGUMENT" in res.stderr, f"report/input conflict expected INVALID_ARGUMENT: {res.stderr!r}")
    need(report_input.read_bytes() == report_bytes, "report/input conflict must not modify input")
    need(not (conflict / "doc.ofd").exists(), "report/input conflict must not create output")

    # 8.5 路径错误：输出目录不存在 -> IO；输入不存在 -> IO；非 PDF -> OPEN_PDF。
    out = conflict / "missing_dir" / "out.ofd"
    res = run_cli([real, out])
    need(res.rc == 1, f"missing output dir expected rc=1, got {res.rc}: {res.stderr!r}")
    need("conversion failed" in res.stderr and "IO" in res.stderr,
         f"missing output dir expected IO: {res.stderr!r}")
    need(not out.exists(), "missing output dir must not create output")

    out = conflict / "no_input.ofd"
    res = run_cli([conflict / "does_not_exist.pdf", out])
    need(res.rc == 1, f"missing input expected rc=1, got {res.rc}: {res.stderr!r}")
    need("conversion failed" in res.stderr and "IO" in res.stderr,
         f"missing input expected IO: {res.stderr!r}")
    need(not out.exists(), "missing input must not create output")

    not_pdf = conflict / "not_a_pdf.pdf"
    not_pdf.write_bytes(b"this is not a pdf file\n")
    out = conflict / "not_pdf.ofd"
    res = run_cli([not_pdf, out])
    need(res.rc == 1, f"non-PDF input expected rc=1, got {res.rc}: {res.stderr!r}")
    need("conversion failed" in res.stderr and "OPEN_PDF" in res.stderr,
         f"non-PDF input expected OPEN_PDF: {res.stderr!r}")
    need(not out.exists(), "non-PDF input must not create output")


# ---------------------------------------------------------------------------
# 09 静默默认、成功输出与库失败返回码
# ---------------------------------------------------------------------------


def test_success_and_failure_contract() -> None:
    d = case_dir("contract")
    src = data_file("simple.pdf")

    # 无选项（静默默认）：stdout 仅 wrote 行，stderr 为空，产出 OFD 与侧车报告。
    out = d / "default.ofd"
    res = run_cli([src, out])
    expect_success(res, out, "default conversion")
    need(res.stdout == f"wrote {out}\n", f"default stdout mismatch: {res.stdout!r}")
    need(out.read_bytes().startswith(b"PK\x03\x04"), "output OFD must be a ZIP package")
    report = Path(str(out) + ".report.json")
    need(report.is_file(), "default conversion must write sidecar report")
    payload = json.loads(report.read_text(encoding="utf-8"))
    need(payload.get("schema") == "ofdium.report/1", f"unexpected report schema: {payload.get('schema')!r}")

    # VECTOR_ONLY 命中显式回退 -> 库返回 UNSUPPORTED_FEATURE，CLI 退出码 1。
    pattern = data_file("pattern_fill.pdf")
    out = d / "pattern_vector_only.ofd"
    res = run_cli([pattern, out, "--mode", "vector-only"])
    need(res.rc == 1, f"VECTOR_ONLY fallback expected rc=1, got {res.rc}: {res.stderr!r}")
    need("conversion failed" in res.stderr and "UNSUPPORTED_FEATURE" in res.stderr,
         f"VECTOR_ONLY fallback expected UNSUPPORTED_FEATURE: {res.stderr!r}")
    need(not out.exists(), "VECTOR_ONLY failure must not create output")

    # 选项与位置参数交错仍是合法语法。
    out = d / "interleaved.ofd"
    res = run_cli(["--mode", "auto", src, "--last", "1", out, "--dpi", "150"])
    expect_success(res, out, "interleaved options and positionals")

    # 合法输入下 --password 与其它选项组合完整解析。
    enc = data_file("encrypted_rc4.pdf")
    out = d / "all_options.ofd"
    res = run_cli([
        enc,
        out,
        "--mode", "auto",
        "--font-policy", "auto",
        "--dpi", "150",
        "--format", "png",
        "--quality", "90",
        "--first", "1",
        "--last", "1",
        "--password", "test123",
    ])
    expect_success(res, out, "all options with correct password")


TESTS = [
    test_help_and_version,
    test_positional_errors,
    test_unknown_and_missing_values,
    test_numeric_validation,
    test_enum_validation_and_aliases,
    test_duplicate_options,
    test_password_handling,
    test_paths_and_conflicts,
    test_success_and_failure_contract,
]


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="OFDium P2 CLI 严格参数解析回归测试")
    parser.add_argument("--cli", required=True, help="ofdium-cli.exe 路径")
    parser.add_argument("--data-dir", default=str(REPO_ROOT / "tests" / "data"), help="固定样本目录")
    parser.add_argument("--work-dir", default=str(REPO_ROOT / "build" / "p2_cli_tmp"), help="临时工作目录")
    return parser.parse_args(argv)


def main(argv: list[str]) -> int:
    global CLI, DATA_DIR, CASES_DIR
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    if hasattr(sys.stderr, "reconfigure"):
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")

    args = parse_args(argv)
    CLI = Path(args.cli).resolve()
    DATA_DIR = Path(args.data_dir).resolve()
    if not CLI.is_file():
        print(f"SETUP ERROR: CLI not found: {CLI}", file=sys.stderr)
        return 2
    if not DATA_DIR.is_dir():
        print(f"SETUP ERROR: data dir not found: {DATA_DIR}", file=sys.stderr)
        return 2

    work_root = Path(args.work_dir).resolve()
    CASES_DIR = work_root / "p2_cli_cases"
    if CASES_DIR.exists():
        shutil.rmtree(CASES_DIR)
    CASES_DIR.mkdir(parents=True)

    failed = 0
    for test in TESTS:
        try:
            test()
            print(f"PASS {test.__name__}")
        except Exception as exc:  # noqa: BLE001 - 汇总全部失败用例便于定位
            failed += 1
            print(f"FAIL {test.__name__}: {exc}", file=sys.stderr)
    if failed:
        print(f"P2 CLI tests: {len(TESTS) - failed}/{len(TESTS)} passed, {failed} failed", file=sys.stderr)
        return 1
    print(f"P2 CLI tests: {len(TESTS)}/{len(TESTS)} passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
