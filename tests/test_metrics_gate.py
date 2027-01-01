#!/usr/bin/env python3
"""视觉度量门禁正反自测：纯逻辑不可假绿 + 真实比较器/端到端正反例。

所有测试产物只写入 build/p1-visual/test_metrics，不触碰 out/、install/ 或仓库其它目录。
"""
from __future__ import annotations

import argparse
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile
import zlib
from pathlib import Path
from unittest import mock

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "tools"))
import ofdium_metrics as om  # noqa: E402

_BASE_OUT = REPO_ROOT / "build" / "p1-visual" / "test_metrics"
_BASE_OUT.mkdir(parents=True, exist_ok=True)
# 并行 CTest 或多配置同时运行时每次进程使用唯一子目录，避免测试间互相删除/覆盖产物。
OUT_ROOT = Path(tempfile.mkdtemp(prefix=f"run_{os.getpid()}_", dir=str(_BASE_OUT)))
PHASE_B_BASELINE = REPO_ROOT / "out" / "metrics_phaseB" / "summary.json"


def make_metric(
    diff: float = 0.01,
    mae: float = 1.0,
    threshold: int = 16,
    aw: int = 100,
    ah: int = 100,
    bw: int | None = None,
    bh: int | None = None,
) -> dict:
    if bw is None:
        bw = aw
    if bh is None:
        bh = ah
    return {
        "ok": True,
        "aw": aw,
        "ah": ah,
        "bw": bw,
        "bh": bh,
        "compare_w": min(aw, bw),
        "compare_h": min(ah, bh),
        "size_mismatch": abs(aw - bw) > 1 or abs(ah - bh) > 1,
        "threshold": threshold,
        "diff_pixels": int(round(diff * aw * ah)),
        "diff_ratio": diff,
        "diff_ratio_gt32": diff,
        "diff_ratio_gt64": diff,
        "mae": mae,
        "luma_mae": mae,
        "max_diff": 255 if diff > 0 else 0,
    }


def make_page(page_num: int, ofdrw: dict | None = None, zc310: dict | None = None) -> dict:
    return {
        "page": page_num,
        "ofdrw": ofdrw if ofdrw is not None else make_metric(),
        "zc310": zc310 if zc310 is not None else make_metric(),
    }


def make_case(name: str, pages: list[dict], status: str = "ok") -> dict:
    return {
        "name": name,
        "status": status,
        "errors": [] if status == "ok" else ["injected error"],
        "convert": {"pages_total": len(pages)},
        "pages": pages,
    }


def make_summary(cases: list[dict], **option_overrides: object) -> dict:
    options = {"mode": "auto", "dpi": 150, "threshold": 16, "no_render": False}
    options.update(option_overrides)
    return {
        "schema": "ofdium.metrics/1",
        "options": options,
        "totals": {"cases": len(cases), "ok": len(cases), "errors": 0},
        "cases": cases,
    }


def write_png(path: Path, width: int, height: int, pixel_fn) -> None:
    """写入 8-bit RGB、无过滤 PNG，供比较器正反例使用。"""
    rows = bytearray()
    for y in range(height):
        rows.append(0)
        for x in range(width):
            r, g, b = pixel_fn(x, y)
            rows.extend((r, g, b))

    def chunk(tag: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(bytes(rows))) + chunk(b"IEND", b"")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(png)


def find_java_pair() -> tuple[Path | None, Path | None]:
    java = shutil.which("java")
    javac = shutil.which("javac")
    java_home = os.environ.get("JAVA_HOME")
    candidates: list[Path] = []
    if java:
        candidates.append(Path(java).parent)
    if java_home:
        candidates.append(Path(java_home) / "bin")
    for root in om.tool_root_candidates():
        candidates.append(root / "jdk-21" / "bin")
    for directory in candidates:
        j = directory / ("java.exe" if os.name == "nt" else "java")
        jc = directory / ("javac.exe" if os.name == "nt" else "javac")
        if j.is_file() and jc.is_file():
            return j, jc
    return None, None


def current_build_cli(cwd: Path | None = None) -> Path | None:
    """CTest 当前构建对应的 CLI：工作目录通常是 build/<配置>/tests，向上查找 bin/<配置>。"""
    base = (Path.cwd() if cwd is None else Path(cwd)).resolve()
    for ancestor in [base, *base.parents][:5]:
        for config in ("Release", "Debug"):
            candidate = ancestor / "bin" / config / "ofdium-cli.exe"
            if candidate.is_file():
                return candidate.resolve()
    return None


def integration_cli(cwd: Path | None = None) -> Path | None:
    """真实集成测试优先用当前 CTest 构建产物；手动在仓库运行时回退到当前 Release。"""
    current = current_build_cli(cwd)
    if current is not None:
        return current
    fallback = REPO_ROOT / "build" / "release" / "bin" / "Release" / "ofdium-cli.exe"
    return fallback.resolve() if fallback.is_file() else None


class BaselineGateTests(unittest.TestCase):
    def setUp(self) -> None:
        self.base_case = make_case(
            "radial_like",
            [
                make_page(1, make_metric(diff=0.63, mae=21.4), make_metric(diff=0.004, mae=0.48)),
                make_page(2, make_metric(diff=0.01, mae=1.2), make_metric(diff=0.02, mae=2.4)),
            ],
        )
        self.baseline = make_summary([self.base_case])
        self.current = make_summary([json.loads(json.dumps(self.base_case))])

    def test_exact_match_passes(self) -> None:
        self.assertEqual(om.check_baseline(self.current, self.baseline), [])

    def test_per_reader_regression_diff_and_mae(self) -> None:
        # 同一页两阅读器基线误差不同：只让 zc310 回归也必须被抓到
        self.current["cases"][0]["pages"][0]["zc310"]["diff_ratio"] = 0.005
        failures = om.check_baseline(self.current, self.baseline)
        self.assertTrue(any("diff_ratio" in f and "reader zc310" in f for f in failures), failures)
        self.assertFalse(any("reader ofdrw" in f for f in failures), failures)

        self.current = make_summary([json.loads(json.dumps(self.base_case))])
        self.current["cases"][0]["pages"][1]["ofdrw"]["mae"] = 1.3
        failures = om.check_baseline(self.current, self.baseline)
        self.assertTrue(any("mae" in f and "page 2 reader ofdrw" in f for f in failures), failures)

    def test_non_finite_and_no_tolerance_bypass(self) -> None:
        # 不存在容差参数，任何非回归必须严格 <= 基线
        with self.assertRaises(TypeError):
            om.check_baseline(self.current, self.baseline, tolerance_diff_pct=0.2)  # type: ignore[call-arg]
        with self.assertRaises(SystemExit) as ctx:
            om.main(["--baseline", "x.json", "--baseline-tolerance-diff-pct", "1", "--max-diff-pct", "1"])
        self.assertEqual(ctx.exception.code, 2)

        for bad in (float("nan"), float("inf"), float("-inf")):
            with self.subTest(value=bad):
                current = json.loads(json.dumps(self.current))
                current["cases"][0]["pages"][0]["ofdrw"]["diff_ratio"] = bad
                failures = om.check_baseline(current, self.baseline)
                self.assertTrue(any("missing current metric" in f for f in failures), failures)

                base = json.loads(json.dumps(self.baseline))
                base["cases"][0]["pages"][0]["zc310"]["mae"] = bad
                failures = om.check_baseline(self.current, base)
                self.assertTrue(any("missing baseline data" in f for f in failures), failures)

        OUT_ROOT.mkdir(parents=True, exist_ok=True)
        nan_file = OUT_ROOT / "nan_baseline.json"
        nan_file.write_text('{"options": {"dpi": NaN}}', encoding="utf-8")
        self.assertIsNone(om.load_json(nan_file))
        inf_file = OUT_ROOT / "inf_baseline.json"
        inf_file.write_text('{"options": {"dpi": Infinity}}', encoding="utf-8")
        self.assertIsNone(om.load_json(inf_file))
        good_file = OUT_ROOT / "good_small.json"
        good_file.write_text('{"ok": 1}', encoding="utf-8")
        self.assertEqual(om.load_json(good_file), {"ok": 1})
        for bad_arg in ("nan", "inf", "-inf"):
            rc = om.main(
                [
                    "--input",
                    str(REPO_ROOT / "tests/data/simple.pdf"),
                    "--out",
                    str(OUT_ROOT / "bad_args"),
                    f"--max-diff-pct={bad_arg}",
                ]
            )
            self.assertEqual(rc, 2)

    def test_missing_or_extra_page_rejected(self) -> None:
        self.current["cases"][0]["pages"] = self.current["cases"][0]["pages"][:1]
        failures = om.check_baseline(self.current, self.baseline)
        self.assertTrue(any("missing current page" in f and "page 2" in f for f in failures), failures)

        self.current = make_summary([json.loads(json.dumps(self.base_case))])
        self.current["cases"][0]["pages"].append(make_page(3))
        failures = om.check_baseline(self.current, self.baseline)
        self.assertTrue(any("missing in baseline" in f and "page 3" in f for f in failures), failures)

    def test_missing_data_rejected(self) -> None:
        base_missing_metric = json.loads(json.dumps(self.baseline))
        base_missing_metric["cases"][0]["pages"][0]["zc310"] = {"ok": False}
        failures = om.check_baseline(self.current, base_missing_metric)
        self.assertTrue(any("missing baseline data" in f for f in failures), failures)

        base_missing_field = json.loads(json.dumps(self.baseline))
        del base_missing_field["cases"][0]["pages"][0]["ofdrw"]["mae"]
        failures = om.check_baseline(self.current, base_missing_field)
        self.assertTrue(any("missing baseline data" in f for f in failures), failures)

        base_no_pages = json.loads(json.dumps(self.baseline))
        base_no_pages["cases"][0]["pages"] = []
        failures = om.check_baseline(self.current, base_no_pages)
        self.assertTrue(any("missing baseline page data" in f for f in failures), failures)

        base_bad_status = json.loads(json.dumps(self.baseline))
        base_bad_status["cases"][0]["status"] = "error"
        failures = om.check_baseline(self.current, base_bad_status)
        self.assertTrue(any("status is not ok" in f for f in failures), failures)

        current_missing = json.loads(json.dumps(self.current))
        current_missing["cases"][0]["pages"][0]["ofdrw"] = {"ok": False}
        failures = om.check_baseline(current_missing, self.baseline)
        self.assertTrue(any("missing current metric" in f for f in failures), failures)

    def test_configuration_mismatch_rejected(self) -> None:
        for key, value in (("dpi", 300), ("mode", "raster"), ("threshold", 8), ("no_render", True)):
            with self.subTest(key=key):
                current = json.loads(json.dumps(self.current))
                current["options"][key] = value
                failures = om.check_baseline(current, self.baseline)
                self.assertTrue(any("configuration mismatch" in f and key in f for f in failures), failures)

    def test_sample_set_mismatch_rejected(self) -> None:
        current = make_summary([])
        failures = om.check_baseline(current, self.baseline)
        self.assertTrue(any("missing case data" in f or "missing in current results" in f for f in failures), failures)

        current = make_summary([json.loads(json.dumps(self.base_case)), make_case("extra", [make_page(1)])])
        failures = om.check_baseline(current, self.baseline)
        self.assertTrue(any("missing in baseline data" in f and "extra" in f for f in failures), failures)

    def test_baseline_consistency_rejected(self) -> None:
        base = json.loads(json.dumps(self.baseline))
        base["schema"] = "other"
        self.assertTrue(any("schema mismatch" in f for f in om.check_baseline(self.current, base)))

        base = json.loads(json.dumps(self.baseline))
        base["cases"][0]["convert"]["pages_total"] = 3
        failures = om.check_baseline(self.current, base)
        self.assertTrue(any("baseline page data incomplete" in f for f in failures), failures)

        # 坏基线缺 convert.pages_total / convert 或类型非法都不能被跳过
        base = json.loads(json.dumps(self.baseline))
        del base["cases"][0]["convert"]["pages_total"]
        failures = om.check_baseline(self.current, base)
        self.assertTrue(any("missing convert.pages_total" in f for f in failures), failures)

        base = json.loads(json.dumps(self.baseline))
        del base["cases"][0]["convert"]
        failures = om.check_baseline(self.current, base)
        self.assertTrue(any("missing convert.pages_total" in f for f in failures), failures)

        base = json.loads(json.dumps(self.baseline))
        base["cases"][0]["convert"]["pages_total"] = True
        failures = om.check_baseline(self.current, base)
        self.assertTrue(any("missing convert.pages_total" in f for f in failures), failures)

        base = json.loads(json.dumps(self.baseline))
        base["cases"][0]["pages"][0]["ofdrw"]["threshold"] = 8
        failures = om.check_baseline(self.current, base)
        self.assertTrue(any("baseline threshold inconsistent" in f for f in failures), failures)

        current = json.loads(json.dumps(self.current))
        current["cases"][0]["pages"][0]["ofdrw"]["threshold"] = 8
        failures = om.check_baseline(current, self.baseline)
        self.assertTrue(any("metric threshold mismatch" in f for f in failures), failures)


class ThresholdAndStructureTests(unittest.TestCase):
    def test_explicit_thresholds(self) -> None:
        results = [make_case("x", [make_page(1, make_metric(diff=0.02, mae=2.0))])]
        self.assertEqual(om.check_thresholds(results, 2.0, 2.0), [])
        self.assertTrue(any("diff_pct" in f for f in om.check_thresholds(results, 1.9, None)))
        self.assertTrue(any("mae" in f for f in om.check_thresholds(results, None, 1.9)))
        results[0]["pages"][0]["ofdrw"] = {"ok": False}
        self.assertTrue(any("missing metric" in f for f in om.check_thresholds(results, 5.0, 5.0)))
        bad_results = [make_case("y", [make_page(1, make_metric(), make_metric())])]
        bad_results[0]["pages"][0]["ofdrw"]["diff_ratio"] = float("nan")
        self.assertTrue(any("invalid metric" in f for f in om.check_thresholds(bad_results, 5.0, 5.0)))
        self.assertTrue(any("invalid metric" in f for f in om.check_thresholds(bad_results, None, 5.0)))
        good_results = [make_case("z", [make_page(1, make_metric(), make_metric())])]
        self.assertTrue(
            any("invalid threshold" in f for f in om.check_thresholds(good_results, float("nan"), 5.0))
        )

    def test_page_count_checks(self) -> None:
        self.assertEqual(om.check_page_counts(2, 2, 2, 2), [])
        self.assertTrue(any("PDF renderer" in f for f in om.check_page_counts(2, 2, 1, 2)))
        self.assertTrue(any("OFD package" in f for f in om.check_page_counts(2, 2, 2, 1)))
        self.assertTrue(any("pages_written" in f for f in om.check_page_counts(2, 1, 2, 2)))
        self.assertTrue(any("invalid" in f for f in om.check_page_counts(0, 0, None, 0)))
        self.assertTrue(any("no pages" in f for f in om.check_page_counts(2, 2, 0, 2)))

    def test_pdf_manifest_checks(self) -> None:
        work = OUT_ROOT / "manifest_case"
        if work.exists():
            shutil.rmtree(work)
        work.mkdir(parents=True)
        (work / "page_1.png").write_bytes(b"png")
        manifest = {
            "schema": "ofdium.pdf-render/1",
            "dpi": 150,
            "page_count": 1,
            "pages": [{"page": 1, "width_pt": 100.0, "height_pt": 100.0, "width_px": 100, "height_px": 100, "file": "page_1.png"}],
        }
        errors, metas = om.check_pdf_manifest(manifest, 1, work)
        self.assertEqual(errors, [])
        self.assertIn(1, metas)
        (work / "page_1.png").unlink()
        errors, _ = om.check_pdf_manifest(manifest, 1, work)
        self.assertTrue(any("missing output" in e for e in errors), errors)
        errors, _ = om.check_pdf_manifest(manifest, 2, work)
        self.assertTrue(any("page count mismatch" in e for e in errors), errors)
        bad_schema = dict(manifest, schema="bad")
        errors, _ = om.check_pdf_manifest(bad_schema, 1, work)
        self.assertTrue(any("schema" in e for e in errors), errors)
        errors, _ = om.check_pdf_manifest(None, 1, work)
        self.assertTrue(errors)

    def test_metric_shape_and_size_rule(self) -> None:
        metric = make_metric()
        self.assertEqual(om.check_metric_shape(metric, {"width_px": 100, "height_px": 100}, 16), [])
        # ±1px 允许（取整差）
        self.assertEqual(om.check_metric_shape(make_metric(bw=101), {"width_px": 100, "height_px": 100}, 16), [])
        # 超过 1px 必须失败
        self.assertTrue(om.check_metric_shape(make_metric(bw=102), {"width_px": 100, "height_px": 100}, 16))
        self.assertTrue(om.check_metric_shape(dict(metric, size_mismatch=True), None, 16))
        self.assertTrue(om.check_metric_shape(metric, {"width_px": 101, "height_px": 100}, 16))
        self.assertTrue(om.check_metric_shape(dict(metric, threshold=8), None, 16))
        self.assertTrue(om.check_metric_shape({"ok": False}, None, 16))
        self.assertTrue(om.check_metric_shape(dict(metric, diff_ratio=1.5), None, 16))
        missing = dict(metric)
        del missing["mae"]
        self.assertTrue(any("missing field" in e for e in om.check_metric_shape(missing, None, 16)))
        # 比较区域必须是整图重叠区，不能只比较局部
        self.assertTrue(
            any("compare region" in e for e in om.check_metric_shape(dict(metric, compare_w=99), None, 16))
        )
        self.assertTrue(
            any("compare region" in e for e in om.check_metric_shape(dict(metric, compare_h=99), None, 16))
        )
        # diff_pixels 与 diff_ratio 必须对应，且 diff_pixels 在合理范围
        self.assertTrue(
            any(
                "inconsistent" in e
                for e in om.check_metric_shape(dict(metric, diff_pixels=metric["diff_pixels"] + 1), None, 16)
            )
        )
        self.assertTrue(
            any("out of range" in e for e in om.check_metric_shape(dict(metric, diff_pixels=10001), None, 16))
        )
        self.assertTrue(
            any(
                "out of range" in e or "non-finite" in e
                for e in om.check_metric_shape(dict(metric, diff_ratio=float("nan")), None, 16)
            )
        )
        self.assertTrue(
            any(
                "out of range" in e or "non-finite" in e
                for e in om.check_metric_shape(dict(metric, mae=float("inf")), None, 16)
            )
        )

    def test_gate_outcome_not_executed_never_passes(self) -> None:
        gate = om.evaluate_gate(False, [], [])
        self.assertFalse(gate["executed"])
        self.assertEqual(gate["status"], "not_executed")
        self.assertIsNone(gate["passed"])
        self.assertTrue(gate["structural_passed"])
        self.assertEqual(gate["failures"], [])

        gate = om.evaluate_gate(False, ["case x: convert failed"], [])
        self.assertEqual(gate["status"], "not_executed")
        self.assertIsNone(gate["passed"])
        self.assertFalse(gate["structural_passed"])
        self.assertTrue(gate["failures"])

        gate = om.evaluate_gate(True, [], [])
        self.assertEqual(gate["status"], "passed")
        self.assertTrue(gate["passed"])

        gate = om.evaluate_gate(True, [], ["visual regression"])
        self.assertEqual(gate["status"], "failed")
        self.assertFalse(gate["passed"])
        self.assertTrue(gate["failures"])

        gate = om.evaluate_gate(True, ["case x: render failed"], [])
        self.assertEqual(gate["status"], "failed")
        self.assertFalse(gate["passed"])
        self.assertTrue(gate["failures"])

    def test_aggregate_incomplete_is_not_green(self) -> None:
        pages = [{"page": 1, "ofdrw": make_metric(), "zc310": {"ok": False}}]
        self.assertEqual(om.aggregate_pages(pages, "ofdrw")["pages"], 1)
        self.assertIsNone(om.aggregate_pages(pages, "zc310"))

    def test_ofd_page_read(self) -> None:
        work = OUT_ROOT / "ofd_parse"
        if work.exists():
            shutil.rmtree(work)
        work.mkdir(parents=True)
        ofd = work / "fake.ofd"
        with zipfile.ZipFile(ofd, "w") as archive:
            archive.writestr(
                "OFD.xml",
                '<ofd:OFD xmlns:ofd="http://www.ofdspec.org/2016"><ofd:DocBody><ofd:DocRoot>Doc_0/Document.xml</ofd:DocRoot></ofd:DocBody></ofd:OFD>',
            )
            archive.writestr(
                "Doc_0/Document.xml",
                '<ofd:Document xmlns:ofd="http://www.ofdspec.org/2016"><ofd:Pages>'
                '<ofd:Page ID="1" BaseLoc="Pages/Page_0/Content.xml"/>'
                '<ofd:Page ID="2" BaseLoc="Pages/Page_1/Content.xml"/>'
                "</ofd:Pages></ofd:Document>",
            )
            archive.writestr("Doc_0/Pages/Page_0/Content.xml", "<ofd:Page/>")
            archive.writestr("Doc_0/Pages/Page_1/Content.xml", "<ofd:Page/>")
        count, errors = om.read_ofd_pages(ofd)
        self.assertEqual(count, 2)
        self.assertEqual(errors, [])


class DependencyAndInputTests(unittest.TestCase):
    def test_empty_input_set_rejected(self) -> None:
        empty = OUT_ROOT / "empty_input_dir"
        if empty.exists():
            shutil.rmtree(empty)
        empty.mkdir(parents=True)
        args = argparse.Namespace(input=[], input_dir=empty)
        with self.assertRaises(om.ToolError):
            om.discover_inputs(args)

    def test_missing_input_rejected(self) -> None:
        args = argparse.Namespace(input=[OUT_ROOT / "does_not_exist.pdf"], input_dir=None)
        with self.assertRaises(om.ToolError):
            om.discover_inputs(args)

    def test_missing_dependency_rejected(self) -> None:
        args = argparse.Namespace(
            cli=Path("Z:/missing/ofdium-cli.exe"),
            pdf_renderer=Path("Z:/missing/pdf-render.exe"),
            java=Path("Z:/missing/java.exe"),
            javac=Path("Z:/missing/javac.exe"),
            ofdrw_lib=Path("Z:/missing/ofdrw"),
            ofd_validator=Path("Z:/missing/validator.exe"),
            ofd_converter=Path("Z:/missing/converter.exe"),
            xsd_dir=Path("Z:/missing/xsd"),
            no_zc310=False,
            no_render=False,
        )
        with mock.patch.dict(os.environ, {"OFDIUM_JAVA": "", "OFDIUM_JAVAC": "", "JAVA_HOME": "", "OFDIUM_TOOLS_ROOT": ""}):
            with self.assertRaises(om.ToolError) as ctx:
                om.resolve_tools(args, roots=[])
        message = str(ctx.exception)
        self.assertIn("missing required tools", message)
        self.assertIn("java", message)

    def test_integration_cli_prefers_ctest_build_bin(self) -> None:
        fake_build = OUT_ROOT / "fake_ctest" / "build" / "asan"
        fake_cli = fake_build / "bin" / "Release" / "ofdium-cli.exe"
        fake_cli.parent.mkdir(parents=True, exist_ok=True)
        fake_cli.write_bytes(b"")
        tests_dir = fake_build / "tests"
        tests_dir.mkdir(parents=True, exist_ok=True)
        self.assertEqual(current_build_cli(tests_dir), fake_cli.resolve())
        self.assertEqual(integration_cli(tests_dir), fake_cli.resolve())
        release = REPO_ROOT / "build" / "release" / "bin" / "Release" / "ofdium-cli.exe"
        if release.is_file():
            self.assertEqual(integration_cli(REPO_ROOT), release.resolve())

    def test_default_cli_is_build_release_only(self) -> None:
        expected = REPO_ROOT / "build/release/bin/Release/ofdium-cli.exe"
        if not expected.is_file():
            self.skipTest("build/release CLI not built")
        args = argparse.Namespace(
            cli=None,
            pdf_renderer=None,
            java=None,
            javac=None,
            ofdrw_lib=None,
            ofd_validator=None,
            ofd_converter=None,
            xsd_dir=None,
            no_zc310=True,
            no_render=True,
        )
        with mock.patch.dict(os.environ, {"OFDIUM_CLI": ""}):
            tools = om.resolve_tools(args)
        self.assertEqual(tools["cli"].resolve(), expected.resolve())
        self.assertNotIn("p1-reference", str(tools["cli"]))
        source = (REPO_ROOT / "tools" / "ofdium_metrics.py").read_text(encoding="utf-8")
        self.assertNotIn("p1-reference", source)

    def test_no_poc_dependency_in_visual_tools(self) -> None:
        surface = [REPO_ROOT / "tools" / "ofdium_metrics.py", REPO_ROOT / "tools" / "visual"]
        forbidden = ("po" + "c/", "po" + "c\\", "p0_" + "probe")
        for item in surface:
            paths = [item] if item.is_file() else [p for p in item.rglob("*") if p.is_file() and p.suffix.lower() in {".py", ".cpp", ".h", ".java", ".txt", ".cmake"}]
            for path in paths:
                text = path.read_text(encoding="utf-8", errors="replace")
                for token in forbidden:
                    self.assertNotIn(token, text, f"{path} still references {token}")


class RealComparatorTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        java, javac = find_java_pair()
        if java is None or javac is None:
            raise unittest.SkipTest("JDK not available for ImageCompare self-test")
        cls.java = java
        cls.classes = OUT_ROOT / "java_classes"
        cls.classes.mkdir(parents=True, exist_ok=True)
        source = REPO_ROOT / "tools" / "visual" / "java" / "ImageCompare.java"
        proc = subprocess.run(
            [str(javac), "-encoding", "UTF-8", "-d", str(cls.classes), str(source)],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        if proc.returncode != 0:
            raise AssertionError(f"javac ImageCompare failed: {proc.stderr or proc.stdout}")

    def run_compare(self, a: Path, b: Path) -> dict:
        proc = subprocess.run(
            [str(self.java), "-Djava.awt.headless=true", "-cp", str(self.classes), "ImageCompare", str(a), str(b), "16"],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        self.assertEqual(proc.returncode, 0, proc.stderr or proc.stdout)
        metric = om.parse_comparator_output(proc.stdout)
        self.assertIsNotNone(metric, proc.stdout)
        return metric

    def test_identical_diff_and_size_mismatch(self) -> None:
        img_dir = OUT_ROOT / "images"
        white = lambda x, y: (255, 255, 255)
        a = img_dir / "a.png"
        b = img_dir / "b.png"
        c = img_dir / "c.png"
        d = img_dir / "d.png"
        e = img_dir / "e.png"
        write_png(a, 16, 16, white)
        write_png(b, 16, 16, white)
        write_png(c, 16, 16, lambda x, y: (255, 0, 0) if (x == 3 and y == 4) else (255, 255, 255))
        write_png(d, 17, 16, white)  # 1px 取整差：允许
        write_png(e, 18, 16, white)  # 2px 差：必须失败

        same = self.run_compare(a, b)
        self.assertEqual(same["diff_ratio"], 0.0)
        self.assertEqual(same["mae"], 0.0)
        self.assertFalse(same["size_mismatch"])
        self.assertEqual(om.check_metric_shape(same, None, 16), [])

        diff = self.run_compare(a, c)
        self.assertGreater(diff["diff_ratio"], 0.0)
        self.assertGreater(diff["mae"], 0.0)
        self.assertEqual(om.check_metric_shape(diff, None, 16), [])
        # 显式阈值 0 必须能抓住了这 1 个差异像素
        results = [make_case("synthetic", [{"page": 1, "ofdrw": {"ok": True, **diff}, "zc310": {"ok": True, **diff}}])]
        failures = om.check_thresholds(results, 0.0, 0.0)
        self.assertTrue(any("diff_pct" in f for f in failures), failures)
        self.assertTrue(any("mae" in f for f in failures), failures)

        one_px = self.run_compare(a, d)
        self.assertFalse(one_px["size_mismatch"])
        self.assertEqual(om.check_metric_shape(one_px, None, 16), [])

        two_px = self.run_compare(a, e)
        self.assertTrue(two_px["size_mismatch"])
        self.assertTrue(om.check_metric_shape(two_px, None, 16))


class RealPipelineTests(unittest.TestCase):
    def test_report_only_marked_not_executed_and_structural_failure_nonzero(self) -> None:
        cli = integration_cli()
        validator = next(
            (
                r / "ofd-zc310-0.3.2/ofd-validator-windows-amd64/ofd-validator/ofd-validator.exe"
                for r in om.tool_root_candidates()
                if (r / "ofd-zc310-0.3.2/ofd-validator-windows-amd64/ofd-validator/ofd-validator.exe").is_file()
            ),
            None,
        )
        xsd = REPO_ROOT / "references" / "xsd"
        if not (cli and cli.is_file() and validator and xsd.is_dir()):
            self.skipTest("current build CLI / zc310 validator / XSD not available")
        OUT_ROOT.mkdir(parents=True, exist_ok=True)
        ok_out = OUT_ROOT / "report_only_ok"
        proc = subprocess.run(
            [
                sys.executable,
                str(REPO_ROOT / "tools" / "ofdium_metrics.py"),
                "--input",
                str(REPO_ROOT / "tests" / "data" / "simple.pdf"),
                "--out",
                str(ok_out),
                "--no-render",
                "--report-only",
                "--cli",
                str(cli),
            ],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=120,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("gate: NOT EXECUTED", proc.stdout)
        self.assertNotIn("gate: PASS", proc.stdout)
        summary = json.loads((ok_out / "summary.json").read_text(encoding="utf-8"))
        self.assertFalse(summary["gate"]["executed"])
        self.assertEqual(summary["gate"]["status"], "not_executed")
        self.assertIsNone(summary["gate"]["passed"])
        self.assertTrue(summary["gate"]["structural_passed"])
        self.assertEqual(summary["gate"]["failures"], [])

        bad_pdf = OUT_ROOT / "bad_report_only.pdf"
        bad_pdf.write_text("not a PDF", encoding="utf-8")
        bad_out = OUT_ROOT / "report_only_bad"
        proc_bad = subprocess.run(
            [
                sys.executable,
                str(REPO_ROOT / "tools" / "ofdium_metrics.py"),
                "--input",
                str(bad_pdf),
                "--out",
                str(bad_out),
                "--no-render",
                "--report-only",
                "--cli",
                str(cli),
            ],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=120,
        )
        self.assertNotEqual(proc_bad.returncode, 0, proc_bad.stdout + proc_bad.stderr)
        self.assertNotIn("gate: PASS", proc_bad.stdout)
        bad_summary = json.loads((bad_out / "summary.json").read_text(encoding="utf-8"))
        self.assertFalse(bad_summary["gate"]["executed"])
        self.assertEqual(bad_summary["gate"]["status"], "not_executed")
        self.assertIsNone(bad_summary["gate"]["passed"])
        self.assertFalse(bad_summary["gate"]["structural_passed"])
        self.assertTrue(bad_summary["gate"]["failures"])

    def test_positive_and_negative_visual_gate(self) -> None:
        cli = integration_cli()
        renderer = REPO_ROOT / "build" / "p1-visual" / "tools" / "bin" / "Release" / "ofdium-pdf-render.exe"
        java, javac = find_java_pair()
        ofdrw = next((p for p in [r / "ofdrw-2.5.5" / "lib" for r in om.tool_root_candidates()] if p.is_dir()), None)
        validator = next((r / "ofd-zc310-0.3.2/ofd-validator-windows-amd64/ofd-validator/ofd-validator.exe" for r in om.tool_root_candidates() if (r / "ofd-zc310-0.3.2/ofd-validator-windows-amd64/ofd-validator/ofd-validator.exe").is_file()), None)
        converter = next((r / "ofd-zc310-0.3.2/ofd-converter-windows-amd64/ofd-converter/ofd-converter.exe" for r in om.tool_root_candidates() if (r / "ofd-zc310-0.3.2/ofd-converter-windows-amd64/ofd-converter/ofd-converter.exe").is_file()), None)
        if not all([cli and cli.is_file(), renderer.is_file(), java, javac, ofdrw, validator, converter, PHASE_B_BASELINE.is_file()]):
            self.skipTest("current build CLI / built renderer / JDK / OFDRW / zc310 / phaseB baseline not all available")
        OUT_ROOT.mkdir(parents=True, exist_ok=True)
        phase_b = json.loads(PHASE_B_BASELINE.read_text(encoding="utf-8"))
        simple = next(c for c in phase_b["cases"] if c["name"] == "simple")
        baseline = dict(phase_b, cases=[simple], totals={"cases": 1, "ok": 1, "errors": 0})
        baseline_path = OUT_ROOT / "baseline_simple.json"
        baseline_path.write_text(json.dumps(baseline, ensure_ascii=False, indent=2) + "\n", encoding="utf-8", newline="\n")

        base_cmd = [
            sys.executable,
            str(REPO_ROOT / "tools" / "ofdium_metrics.py"),
            "--input",
            str(REPO_ROOT / "tests" / "data" / "simple.pdf"),
            "--cli",
            str(cli),
            "--pdf-renderer",
            str(renderer),
        ]
        positive = subprocess.run(
            base_cmd + ["--out", str(OUT_ROOT / "integration_positive"), "--baseline", str(baseline_path)],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=300,
        )
        self.assertEqual(positive.returncode, 0, positive.stdout + positive.stderr)
        summary = json.loads((OUT_ROOT / "integration_positive" / "summary.json").read_text(encoding="utf-8"))
        self.assertTrue(summary["gate"]["passed"], summary["gate"]["failures"])
        self.assertEqual(summary["tools"]["cli"], str(cli))
        self.assertEqual(summary["tools"]["pdf_renderer"], str(renderer))
        self.assertIn(f"cli: {cli}", positive.stdout)

        negative = subprocess.run(
            base_cmd + ["--out", str(OUT_ROOT / "integration_negative"), "--max-diff-pct", "0", "--max-mae", "0"],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=300,
        )
        self.assertEqual(negative.returncode, 1, negative.stdout + negative.stderr)
        neg_summary = json.loads((OUT_ROOT / "integration_negative" / "summary.json").read_text(encoding="utf-8"))
        self.assertFalse(neg_summary["gate"]["passed"])
        self.assertTrue(any("threshold exceeded" in f for f in neg_summary["gate"]["failures"]))

        empty_dir = OUT_ROOT / "integration_empty_dir"
        if empty_dir.exists():
            shutil.rmtree(empty_dir)
        empty_dir.mkdir(parents=True)
        empty = subprocess.run(
            [
                sys.executable,
                str(REPO_ROOT / "tools" / "ofdium_metrics.py"),
                "--input-dir",
                str(empty_dir),
                "--out",
                str(OUT_ROOT / "integration_empty"),
                "--baseline",
                str(baseline_path),
            ],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=120,
        )
        self.assertNotEqual(empty.returncode, 0)
        self.assertIn("empty input set", empty.stderr + empty.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
