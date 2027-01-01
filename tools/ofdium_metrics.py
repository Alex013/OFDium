#!/usr/bin/env python3
"""OFDium 视觉度量与门禁工具：转换 + XSD/严格校验 + 独立渲染 + 像素比对 + 非回归门禁。

默认对 tests/data 下 30 份非加密固定样本（与 phaseB 基线一致的集合）运行：
    1. 调用转换器 CLI 转换 PDF，读取侧车报告（默认仅选当前 build/release 产物；
       P0 基线对照必须显式传 --cli 指定参照 CLI，并在 summary.tools 记录实际路径）；
    2. 直接执行 18 个 XSD 校验与 zc310 strict 校验（zc310 可用时交叉验证）；
    3. 用独立 MuPDF 渲染器渲染 PDF、用独立 Java/OFDRW 渲染 OFD、zc310 渲染 OFD（同 DPI）；
    4. 用独立 Java 比较器输出逐页 diff_ratio/mae 等指标；
    5. 强制检查页数、渲染输出完整性、页面渲染尺寸（仅允许 ±1 px 取整差）与空集/缺依赖；
    6. 按 --baseline 做逐样本、逐页、逐阅读器的 diff_ratio 与 mae 非回归检查，或按
       显式 --max-diff-pct / --max-mae 做绝对阈值检查。

重要原则：
- 不预设未经批准的统一绝对阈值；未给 --baseline 且未给显式阈值时必须用 --report-only
  或报错退出，避免把“没有判据”当成通过。
- 缺工具、空输入、页数不一致、渲染失败、渲染尺寸偏差超过 ±1 px、缺页/缺数据/配置不一致
  均判失败（非 0 退出），不得静默跳过。
- --report-only 不执行视觉门禁：summary.gate 标记 executed=false / status=not_executed /
  passed=null，不输出 gate: PASS；结构失败仍返回非 0 退出。

外部工具路径可通过参数或环境变量覆盖：
    OFDIUM_CLI / OFDIUM_PDF_RENDERER / OFDIUM_JAVA / OFDIUM_JAVAC / OFDIUM_OFDRW_LIB
    OFDIUM_OFD_VALIDATOR / OFDIUM_OFD_CONVERTER / OFDIUM_XSD_DIR / OFDIUM_TOOLS_ROOT

输出：<out>/summary.json、<out>/summary.csv 与每个用例的中间产物（默认为 build/p1-visual/metrics）。
"""
from __future__ import annotations

import argparse
import csv
import json
import math
import os
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path
from xml.etree import ElementTree as ET

REPO_ROOT = Path(__file__).resolve().parent.parent
TOOLS_DIR = REPO_ROOT / "tools"
VISUAL_JAVA_DIR = TOOLS_DIR / "visual" / "java"
sys.path.insert(0, str(TOOLS_DIR))
from ofd_xsd_validate import validate_ofd  # noqa: E402

READERS = ("ofdrw", "zc310")
BASELINE_CONFIG_KEYS = ("mode", "dpi", "threshold", "no_render")
MAX_PAGE_SIZE_DELTA_PX = 1  # docs/06 5.1：渲染尺寸只允许 ±1 px 取整差


class ToolError(RuntimeError):
    pass


def tool_root_candidates() -> list[Path]:
    """外部工具候选根目录（E:/Tools 为本机实际位置，同时保留历史工作区布局）。"""
    roots: list[Path] = []
    env_root = os.environ.get("OFDIUM_TOOLS_ROOT")
    if env_root:
        roots.append(Path(env_root))
    roots.extend([REPO_ROOT.parent.parent / "Tools", Path("E:/Tools"), Path("D:/Workspace/Tools")])
    return roots


def first_existing_file(candidates: list[Path | str | None]) -> Path | None:
    for item in candidates:
        if not item:
            continue
        path = Path(item)
        if path.is_file():
            return path.resolve()
    return None


def first_existing_dir(candidates: list[Path | str | None]) -> Path | None:
    for item in candidates:
        if not item:
            continue
        path = Path(item)
        if path.is_dir():
            return path.resolve()
    return None


def resolve_tools(args: argparse.Namespace, roots: list[Path] | None = None) -> dict[str, Path]:
    tool_roots = tool_root_candidates() if roots is None else list(roots)

    cli = first_existing_file(
        [
            getattr(args, "cli", None),
            os.environ.get("OFDIUM_CLI"),
            # 默认只使用当前 build/release 产物；P0 参照 CLI 只能通过显式 --cli 指定。
            REPO_ROOT / "build/release/bin/Release/ofdium-cli.exe",
        ]
    )
    pdf_renderer = first_existing_file(
        [
            getattr(args, "pdf_renderer", None),
            os.environ.get("OFDIUM_PDF_RENDERER"),
            REPO_ROOT / "build/p1-visual/tools/bin/Release/ofdium-pdf-render.exe",
            REPO_ROOT / "build/p1-visual/tools/bin/ofdium-pdf-render.exe",
        ]
    )
    java_candidates: list[Path | str | None] = [
        getattr(args, "java", None),
        os.environ.get("OFDIUM_JAVA"),
        shutil.which("java"),
    ]
    javac_candidates: list[Path | str | None] = [
        getattr(args, "javac", None),
        os.environ.get("OFDIUM_JAVAC"),
        shutil.which("javac"),
    ]
    java_home = os.environ.get("JAVA_HOME")
    if java_home:
        java_candidates.append(Path(java_home) / "bin/java.exe")
        javac_candidates.append(Path(java_home) / "bin/javac.exe")
    for root in tool_roots:
        java_candidates.append(root / "jdk-21/bin/java.exe")
        javac_candidates.append(root / "jdk-21/bin/javac.exe")
    java = first_existing_file(java_candidates)
    javac = first_existing_file(javac_candidates)
    if java is not None and javac is None:
        sibling = java.with_name("javac.exe" if os.name == "nt" else "javac")
        if sibling.is_file():
            javac = sibling

    ofdrw_candidates: list[Path | str | None] = [
        getattr(args, "ofdrw_lib", None),
        os.environ.get("OFDIUM_OFDRW_LIB"),
    ]
    for root in tool_roots:
        ofdrw_candidates.append(root / "ofdrw-2.5.5/lib")
    ofdrw_lib = first_existing_dir(ofdrw_candidates)
    if ofdrw_lib is not None and not any(ofdrw_lib.glob("*.jar")):
        ofdrw_lib = None

    def zc310_candidates(option_value: object | None, env_name: str, specific: Path, legacy: Path) -> list[Path | str | None]:
        items: list[Path | str | None] = [option_value, os.environ.get(env_name)]
        for root in tool_roots:
            items.append(root / specific)
        items.append(legacy)
        return items

    validator = first_existing_file(
        zc310_candidates(
            getattr(args, "ofd_validator", None),
            "OFDIUM_OFD_VALIDATOR",
            Path("ofd-zc310-0.3.2/ofd-validator-windows-amd64/ofd-validator/ofd-validator.exe"),
            Path("D:/Workspace/Tools/ofd-zc310-0.3.2/ofd-validator-windows-amd64/ofd-validator/ofd-validator.exe"),
        )
    )
    converter = first_existing_file(
        zc310_candidates(
            getattr(args, "ofd_converter", None),
            "OFDIUM_OFD_CONVERTER",
            Path("ofd-zc310-0.3.2/ofd-converter-windows-amd64/ofd-converter/ofd-converter.exe"),
            Path("D:/Workspace/Tools/ofd-zc310-0.3.2/ofd-converter-windows-amd64/ofd-converter/ofd-converter.exe"),
        )
    )
    xsd_dir = first_existing_dir(
        [getattr(args, "xsd_dir", None), os.environ.get("OFDIUM_XSD_DIR"), REPO_ROOT / "references/xsd"]
    )
    if xsd_dir is not None and not any(xsd_dir.glob("*.xsd")):
        xsd_dir = None

    resolved: dict[str, Path] = {}
    missing: list[str] = []
    required: list[tuple[str, Path | None]] = [("cli", cli), ("xsd_dir", xsd_dir)]
    if not getattr(args, "no_zc310", False):
        required.append(("ofd_validator", validator))
    if not getattr(args, "no_render", False):
        required.extend(
            [
                ("pdf_renderer", pdf_renderer),
                ("java", java),
                ("javac", javac),
                ("ofdrw_lib", ofdrw_lib),
            ]
        )
        if not getattr(args, "no_zc310", False):
            required.append(("ofd_converter", converter))
    optional: dict[str, Path | None] = {
        "java": java,
        "javac": javac,
        "ofdrw_lib": ofdrw_lib,
        "ofd_validator": validator,
        "ofd_converter": converter,
        "pdf_renderer": pdf_renderer,
    }
    for key, value in required:
        if value is None:
            missing.append(key)
        else:
            resolved[key] = value
    if missing:
        raise ToolError("missing required tools: " + ", ".join(missing) + " (use CLI options or env vars)")
    for key, value in optional.items():
        if key not in resolved and value is not None:
            resolved[key] = value
    return resolved


def run_cmd(cmd: list[Path | str], timeout: int = 600) -> subprocess.CompletedProcess[str]:
    args = [str(x) for x in cmd]
    first = Path(args[0])
    suffix = first.suffix.lower()
    # 便于自测使用 Python/批处理假工具；真实工具均为 exe。
    if suffix == ".py":
        args = [sys.executable, *args]
    elif suffix in (".cmd", ".bat"):
        args = ["cmd.exe", "/c", *args]
    return subprocess.run(
        args,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )


def ensure_java_classes(javac_exe: Path, ofdrw_lib: Path, classes_dir: Path) -> Path:
    sources = [VISUAL_JAVA_DIR / "OfdRender.java", VISUAL_JAVA_DIR / "ImageCompare.java"]
    for source in sources:
        if not source.is_file():
            raise ToolError(f"missing Java tool source: {source}")
    targets = [classes_dir / "OfdRender.class", classes_dir / "ImageCompare.class"]
    if all(t.is_file() for t in targets) and all(
        t.stat().st_mtime >= max(s.stat().st_mtime for s in sources) for t in targets
    ):
        return classes_dir
    classes_dir.mkdir(parents=True, exist_ok=True)
    classpath = str(ofdrw_lib / "*")
    proc = run_cmd(
        [javac_exe, "-encoding", "UTF-8", "-cp", classpath, "-d", classes_dir, *sources],
        timeout=120,
    )
    if proc.returncode != 0 or not all(t.is_file() for t in targets):
        raise ToolError(f"javac failed: {(proc.stderr or proc.stdout).strip()[:500]}")
    return classes_dir


def _reject_json_constant(token: str) -> None:
    raise ValueError(f"non-finite JSON number is not allowed: {token}")


def _strict_json_loads(text: str) -> object:
    # Python 的 json 默认接受 NaN/Infinity；基线与实测数据必须拒绝非有限数。
    return json.loads(text, parse_constant=_reject_json_constant)


def load_json(path: Path) -> dict | None:
    if not path.is_file():
        return None
    try:
        data = _strict_json_loads(path.read_text(encoding="utf-8"))
    except Exception:
        return None
    return data if isinstance(data, dict) else None


def load_report(path: Path) -> dict | None:
    return load_json(path)


def _local_name(tag: str) -> str:
    return tag.rsplit("}", 1)[-1] if "}" in tag else tag


def read_ofd_pages(ofd_path: Path) -> tuple[int, list[str]]:
    """读取 OFD 包页数并核对页面文件存在；失败返回 (-1, errors)。"""
    errors: list[str] = []
    try:
        with zipfile.ZipFile(ofd_path) as archive:
            names = set(archive.namelist())
            if "OFD.xml" not in names:
                return -1, ["OFD package missing OFD.xml"]
            ofd_root = ET.fromstring(archive.read("OFD.xml"))
            doc_root = ""
            for element in ofd_root.iter():
                if _local_name(element.tag) == "DocRoot" and element.text:
                    doc_root = element.text.strip()
                    break
            if not doc_root:
                return -1, ["OFD.xml missing DocRoot"]
            if doc_root not in names:
                return -1, [f"OFD package missing document root: {doc_root}"]
            doc = ET.fromstring(archive.read(doc_root))
            pages: list[ET.Element] = []
            for element in doc.iter():
                if _local_name(element.tag) == "Page":
                    pages.append(element)
            if not pages:
                return 0, []
            doc_dir = doc_root.rsplit("/", 1)[0] if "/" in doc_root else ""
            for index, page_el in enumerate(pages, 1):
                base_loc = page_el.get("BaseLoc")
                if base_loc:
                    page_path = f"{doc_dir}/{base_loc}" if doc_dir else base_loc
                    while "/./" in page_path:
                        page_path = page_path.replace("/./", "/")
                    if page_path not in names:
                        errors.append(f"OFD page {index} content missing: {page_path}")
            return len(pages), errors
    except Exception as exc:  # noqa: BLE001 - 归档损坏统一报告为结构失败
        return -1, [f"OFD page parse failed: {exc}"]


def check_page_counts(
    report_pages: int | None,
    report_written: int | None,
    pdf_pages: int | None,
    ofd_pages: int | None,
) -> list[str]:
    errors: list[str] = []
    if not isinstance(report_pages, int) or report_pages <= 0:
        errors.append(f"report pages_total invalid: {report_pages!r}")
        report_pages = None
    if pdf_pages is not None and pdf_pages <= 0:
        errors.append(f"PDF renderer produced no pages: {pdf_pages}")
    if ofd_pages is not None and ofd_pages <= 0:
        errors.append(f"OFD package has no pages: {ofd_pages}")
    if report_pages is not None:
        if report_written is not None and report_written != report_pages:
            errors.append(f"page count mismatch: report pages_total={report_pages}, pages_written={report_written}")
        if pdf_pages is not None and pdf_pages != report_pages:
            errors.append(f"page count mismatch: report={report_pages}, PDF renderer={pdf_pages}")
        if ofd_pages is not None and ofd_pages != report_pages:
            errors.append(f"page count mismatch: report={report_pages}, OFD package={ofd_pages}")
    return errors


def check_pdf_manifest(manifest: dict | None, expected_pages: int, pdf_dir: Path) -> tuple[list[str], dict[int, dict]]:
    errors: list[str] = []
    metas: dict[int, dict] = {}
    if not isinstance(manifest, dict):
        return ["missing or invalid PDF render manifest"], metas
    if manifest.get("schema") != "ofdium.pdf-render/1":
        errors.append(f"unexpected PDF render manifest schema: {manifest.get('schema')!r}")
    if manifest.get("page_count") != expected_pages:
        errors.append(
            f"page count mismatch: report={expected_pages}, PDF render manifest={manifest.get('page_count')!r}"
        )
    pages = manifest.get("pages")
    if not isinstance(pages, list) or len(pages) != expected_pages:
        errors.append(
            f"PDF render manifest page list incomplete: got {len(pages) if isinstance(pages, list) else 'invalid'} of {expected_pages}"
        )
        pages = pages if isinstance(pages, list) else []
    for index, page in enumerate(pages, 1):
        if not isinstance(page, dict):
            errors.append(f"PDF render manifest page {index} invalid")
            continue
        if page.get("page") != index:
            errors.append(f"PDF render manifest page order mismatch at {index}: {page.get('page')!r}")
            continue
        width_px = page.get("width_px")
        height_px = page.get("height_px")
        if not isinstance(width_px, int) or width_px <= 0 or not isinstance(height_px, int) or height_px <= 0:
            errors.append(f"PDF render manifest page {index} has invalid pixel size: {width_px}x{height_px}")
            continue
        file_name = page.get("file") or f"page_{index}.png"
        png_path = pdf_dir / str(file_name)
        if not png_path.is_file() or png_path.stat().st_size == 0:
            errors.append(f"PDF render page {index} missing output: {png_path.name}")
        metas[index] = page
    return errors, metas


def check_metric_shape(metric: dict | None, pdf_meta: dict | None, threshold: int) -> list[str]:
    """核对单页比较结果：字段完整、阈值一致、尺寸仅允许 ±1 px、比较区域为整图重叠区，
    且 diff_pixels 与 diff_ratio 对应并处于合理范围。"""
    errors: list[str] = []
    if not isinstance(metric, dict):
        return ["metric missing or not an object"]
    if "ok" in metric and metric.get("ok") is not True:
        return [f"metric missing/not ok: {metric.get('error')!r}"]
    required = (
        "aw",
        "ah",
        "bw",
        "bh",
        "compare_w",
        "compare_h",
        "diff_pixels",
        "diff_ratio",
        "mae",
        "threshold",
    )
    for key in required:
        if key not in metric:
            errors.append(f"metric missing field: {key}")
    if errors:
        return errors
    aw, ah, bw, bh = metric["aw"], metric["ah"], metric["bw"], metric["bh"]
    compare_w, compare_h = metric["compare_w"], metric["compare_h"]
    for name, value in (
        ("aw", aw),
        ("ah", ah),
        ("bw", bw),
        ("bh", bh),
        ("compare_w", compare_w),
        ("compare_h", compare_h),
    ):
        if not isinstance(value, int) or isinstance(value, bool) or value <= 0:
            errors.append(f"metric invalid dimension {name}={value!r}")
    if errors:
        return errors
    if (
        not isinstance(metric["threshold"], int)
        or isinstance(metric["threshold"], bool)
        or metric["threshold"] != threshold
    ):
        errors.append(f"metric threshold mismatch: got {metric['threshold']!r}, expected {threshold}")
    if metric.get("size_mismatch"):
        errors.append(f"render size mismatch: PDF={aw}x{ah}, OFD={bw}x{bh}")
    if abs(aw - bw) > MAX_PAGE_SIZE_DELTA_PX or abs(ah - bh) > MAX_PAGE_SIZE_DELTA_PX:
        errors.append(
            f"render size mismatch exceeds ±{MAX_PAGE_SIZE_DELTA_PX}px: PDF={aw}x{ah}, OFD={bw}x{bh}"
        )
    # 比较区域必须覆盖整图（按 ±1 px 规则对齐后的完整重叠区，不允许只比较局部）。
    expected_cw = min(aw, bw)
    expected_ch = min(ah, bh)
    if compare_w != expected_cw or compare_h != expected_ch:
        errors.append(
            f"compare region must equal full overlap: compare={compare_w}x{compare_h}, expected={expected_cw}x{expected_ch}"
        )
    if isinstance(pdf_meta, dict):
        if pdf_meta.get("width_px") != aw or pdf_meta.get("height_px") != ah:
            errors.append(
                f"PDF render image size differs from manifest: manifest={pdf_meta.get('width_px')}x{pdf_meta.get('height_px')}, image={aw}x{ah}"
            )
    total_pixels = compare_w * compare_h
    diff_pixels = metric.get("diff_pixels")
    if not isinstance(diff_pixels, int) or isinstance(diff_pixels, bool):
        errors.append(f"metric diff_pixels invalid: {diff_pixels!r}")
    elif diff_pixels < 0 or diff_pixels > total_pixels:
        errors.append(f"metric diff_pixels out of range: {diff_pixels} not in [0, {total_pixels}]")
    ratio_value = metric.get("diff_ratio")
    if not _is_number(ratio_value) or not (0.0 <= float(ratio_value) <= 1.0):
        errors.append(f"metric diff_ratio out of range or non-finite: {ratio_value!r}")
    elif isinstance(diff_pixels, int) and not isinstance(diff_pixels, bool) and total_pixels > 0:
        expected_ratio = diff_pixels / total_pixels
        if abs(float(ratio_value) - expected_ratio) > 1e-6:
            errors.append(
                f"metric diff_pixels/diff_ratio inconsistent: diff_pixels={diff_pixels}, "
                f"compare={compare_w}x{compare_h}, diff_ratio={ratio_value!r}, expected={expected_ratio:.6f}"
            )
    mae_value = metric.get("mae")
    if not _is_number(mae_value) or not (0.0 <= float(mae_value) <= 255.0):
        errors.append(f"metric mae out of range or non-finite: {mae_value!r}")
    if "max_diff" in metric:
        max_diff = metric.get("max_diff")
        if not isinstance(max_diff, int) or isinstance(max_diff, bool) or not (0 <= max_diff <= 255):
            errors.append(f"metric max_diff out of range: {max_diff!r}")
    for key in ("diff_ratio_gt32", "diff_ratio_gt64"):
        if key in metric:
            value = metric[key]
            if not _is_number(value) or not (0.0 <= float(value) <= 1.0):
                errors.append(f"metric {key} out of range or non-finite: {value!r}")
    return errors


def parse_comparator_output(stdout: str) -> dict | None:
    for line in reversed(stdout.splitlines()):
        text = line.strip()
        if text.startswith("{"):
            try:
                parsed = _strict_json_loads(text)
            except Exception:
                return None
            return parsed if isinstance(parsed, dict) else None
    return None


def aggregate_pages(pages: list[dict], key: str) -> dict | None:
    values = [p[key] for p in pages if isinstance(p.get(key), dict) and p[key].get("ok")]
    if not values:
        return None
    diffs = [float(v.get("diff_ratio", 0.0)) * 100.0 for v in values]
    maes = [float(v.get("mae", 0.0)) for v in values]
    return {
        "pages": len(values),
        "avg_diff_pct": round(sum(diffs) / len(diffs), 4),
        "max_diff_pct": round(max(diffs), 4),
        "avg_mae": round(sum(maes) / len(maes), 4),
    }


def _is_number(value: object) -> bool:
    """仅接受有限数值；拒绝 bool、NaN、Inf。"""
    if not isinstance(value, (int, float)) or isinstance(value, bool):
        return False
    return math.isfinite(float(value))


def check_baseline(current_summary: dict, baseline: dict) -> list[str]:
    """逐样本、逐页、逐阅读器检查 diff_ratio 与 mae 不回归；拒绝缺页/配置不一致/缺数据。"""
    failures: list[str] = []
    if not isinstance(baseline, dict):
        return ["baseline data is not a JSON object"]
    if baseline.get("schema") != "ofdium.metrics/1":
        failures.append(f"baseline schema mismatch: {baseline.get('schema')!r}")
    base_opts = baseline.get("options")
    cur_opts = current_summary.get("options")
    if not isinstance(base_opts, dict):
        failures.append("baseline missing options data")
        base_opts = {}
    if not isinstance(cur_opts, dict):
        failures.append("current summary missing options data")
        cur_opts = {}
    for key in BASELINE_CONFIG_KEYS:
        if key not in base_opts:
            failures.append(f"baseline missing configuration data: {key}")
        elif base_opts.get(key) != cur_opts.get(key):
            failures.append(
                f"baseline configuration mismatch: {key} current={cur_opts.get(key)!r} baseline={base_opts.get(key)!r}"
            )

    def index_cases(summary: dict, label: str) -> dict[str, dict]:
        cases = summary.get("cases")
        if not isinstance(cases, list) or not cases:
            failures.append(f"{label} missing case data")
            return {}
        indexed: dict[str, dict] = {}
        for case in cases:
            if not isinstance(case, dict) or not case.get("name"):
                failures.append(f"{label} contains case without name")
                continue
            name = str(case["name"])
            if name in indexed:
                failures.append(f"{label} contains duplicate case: {name}")
                continue
            indexed[name] = case
        return indexed

    base_cases = index_cases(baseline, "baseline")
    cur_cases = index_cases(current_summary, "current")
    missing_cases = sorted(set(base_cases) - set(cur_cases))
    extra_cases = sorted(set(cur_cases) - set(base_cases))
    for name in missing_cases:
        failures.append(f"baseline case missing in current results: {name}")
    for name in extra_cases:
        failures.append(f"current case missing in baseline data: {name}")

    for name in sorted(set(base_cases) & set(cur_cases)):
        base_case = base_cases[name]
        cur_case = cur_cases[name]
        if base_case.get("status") != "ok":
            failures.append(f"baseline case {name} status is not ok: {base_case.get('status')!r}")
            continue
        base_pages_raw = base_case.get("pages")
        if not isinstance(base_pages_raw, list) or not base_pages_raw:
            failures.append(f"missing baseline page data: {name}")
            continue
        base_convert = base_case.get("convert")
        pages_total = base_convert.get("pages_total") if isinstance(base_convert, dict) else None
        if not isinstance(pages_total, int) or isinstance(pages_total, bool) or pages_total <= 0:
            failures.append(f"baseline missing convert.pages_total: {name}")
        elif pages_total != len(base_pages_raw):
            failures.append(
                f"baseline page data incomplete: {name} pages_total={pages_total}, page records={len(base_pages_raw)}"
            )
        base_pages: dict[int, dict] = {}
        for page in base_pages_raw:
            if not isinstance(page, dict) or not isinstance(page.get("page"), int):
                failures.append(f"baseline page data invalid: {name}")
                continue
            if page["page"] in base_pages:
                failures.append(f"baseline duplicate page {page['page']}: {name}")
                continue
            base_pages[page["page"]] = page

        cur_pages_raw = cur_case.get("pages")
        if not isinstance(cur_pages_raw, list) or not cur_pages_raw:
            failures.append(f"missing current page data: {name}")
            cur_pages = {}
        else:
            cur_pages = {}
            for page in cur_pages_raw:
                if isinstance(page, dict) and isinstance(page.get("page"), int):
                    if page["page"] in cur_pages:
                        failures.append(f"current duplicate page {page['page']}: {name}")
                    cur_pages[page["page"]] = page

        for page_num in sorted(set(base_pages) - set(cur_pages)):
            failures.append(f"missing current page: {name} page {page_num}")
        for page_num in sorted(set(cur_pages) - set(base_pages)):
            failures.append(f"current page missing in baseline data: {name} page {page_num}")

        for page_num in sorted(set(base_pages) & set(cur_pages)):
            base_page = base_pages[page_num]
            cur_page = cur_pages[page_num]
            for reader in READERS:
                base_metric = base_page.get(reader)
                if (
                    not isinstance(base_metric, dict)
                    or base_metric.get("ok") is not True
                    or not _is_number(base_metric.get("diff_ratio"))
                    or not _is_number(base_metric.get("mae"))
                ):
                    failures.append(f"missing baseline data: {name} page {page_num} reader {reader}")
                    continue
                if "threshold" in base_metric and base_opts.get("threshold") is not None:
                    if base_metric.get("threshold") != base_opts.get("threshold"):
                        failures.append(
                            f"baseline threshold inconsistent: {name} page {page_num} reader {reader} "
                            f"metric={base_metric.get('threshold')!r} options={base_opts.get('threshold')!r}"
                        )
                cur_metric = cur_page.get(reader)
                if (
                    not isinstance(cur_metric, dict)
                    or cur_metric.get("ok") is not True
                    or not _is_number(cur_metric.get("diff_ratio"))
                    or not _is_number(cur_metric.get("mae"))
                ):
                    failures.append(f"missing current metric: {name} page {page_num} reader {reader}")
                    continue
                if "threshold" in cur_metric and cur_metric.get("threshold") != base_opts.get("threshold"):
                    failures.append(
                        f"metric threshold mismatch: {name} page {page_num} reader {reader} "
                        f"current={cur_metric.get('threshold')!r} baseline={base_opts.get('threshold')!r}"
                    )
                cur_ratio = float(cur_metric["diff_ratio"])
                base_ratio = float(base_metric["diff_ratio"])
                cur_mae = float(cur_metric["mae"])
                base_mae = float(base_metric["mae"])
                if cur_ratio > base_ratio:
                    failures.append(
                        f"visual regression diff_ratio: {name} page {page_num} reader {reader} "
                        f"current={cur_ratio:.6f} baseline={base_ratio:.6f}"
                    )
                if cur_mae > base_mae:
                    failures.append(
                        f"visual regression mae: {name} page {page_num} reader {reader} "
                        f"current={cur_mae:.4f} baseline={base_mae:.4f}"
                    )
    return failures


def check_thresholds(
    results: list[dict],
    max_diff_pct: float | None,
    max_mae: float | None,
) -> list[str]:
    """显式绝对阈值检查；未提供的维度不设硬线。"""
    failures: list[str] = []
    if max_diff_pct is None and max_mae is None:
        return failures
    for label, limit in (("max_diff_pct", max_diff_pct), ("max_mae", max_mae)):
        if limit is not None and not _is_number(limit):
            failures.append(f"invalid threshold configuration {label}={limit!r} (must be finite)")
    if failures:
        return failures
    for case in results:
        name = case.get("name", "?")
        for page in case.get("pages", []) or []:
            page_num = page.get("page", "?")
            for reader in READERS:
                metric = page.get(reader)
                if not isinstance(metric, dict) or metric.get("ok") is not True:
                    failures.append(f"missing metric for threshold check: {name} page {page_num} reader {reader}")
                    continue
                if not _is_number(metric.get("diff_ratio")) or not _is_number(metric.get("mae")):
                    failures.append(f"invalid metric for threshold check: {name} page {page_num} reader {reader}")
                    continue
                ratio = float(metric["diff_ratio"])
                mae = float(metric["mae"])
                if not (0.0 <= ratio <= 1.0) or not (0.0 <= mae <= 255.0):
                    failures.append(f"invalid metric for threshold check: {name} page {page_num} reader {reader}")
                    continue
                if max_diff_pct is not None and ratio * 100.0 > max_diff_pct:
                    failures.append(
                        f"visual threshold exceeded diff_pct: {name} page {page_num} reader {reader} "
                        f"value={ratio * 100.0:.4f} limit={max_diff_pct}"
                    )
                if max_mae is not None and mae > max_mae:
                    failures.append(
                        f"visual threshold exceeded mae: {name} page {page_num} reader {reader} "
                        f"value={mae:.4f} limit={max_mae}"
                    )
    return failures


def evaluate_gate(executed: bool, structural_failures: list[str], visual_failures: list[str]) -> dict:
    """汇总门禁结论：未执行视觉门禁时绝不报告通过；结构失败始终进入 failures。"""
    failures = list(structural_failures) + list(visual_failures)
    if failures:
        status = "failed" if executed else "not_executed"
    elif executed:
        status = "passed"
    else:
        status = "not_executed"
    return {
        "executed": executed,
        "status": status,
        "passed": (status == "passed") if executed else None,
        "structural_passed": not structural_failures,
        "structural_failures": list(structural_failures),
        "visual_failures": list(visual_failures),
        "failures": failures,
    }


def cmd_tail(proc: subprocess.CompletedProcess[str]) -> str:
    return (proc.stderr or proc.stdout or "").strip()[:300]


def process_case(
    index: int,
    src_pdf: Path,
    args: argparse.Namespace,
    tools: dict[str, Path],
    classes_dir: Path | None,
) -> dict:
    name = src_pdf.stem
    case_dir = args.out / "cases" / f"{index:02d}_{name}"
    if case_dir.exists():
        shutil.rmtree(case_dir)
    case_dir.mkdir(parents=True, exist_ok=True)
    input_copy = case_dir / "input.pdf"
    shutil.copyfile(src_pdf, input_copy)
    ofd = case_dir / "output.ofd"
    report_path = Path(str(ofd) + ".report.json")

    result: dict = {
        "name": name,
        "input": str(src_pdf),
        "status": "ok",
        "errors": [],
        "convert": {},
        "xsd": {},
        "strict": {},
        "pages": [],
        "ofdrw": None,
        "zc310": None,
    }

    cmd: list[Path | str] = [
        tools["cli"],
        input_copy,
        ofd,
        "--mode",
        args.mode,
        "--dpi",
        str(args.dpi),
    ]
    if args.password:
        cmd += ["--password", args.password]
    conv = run_cmd(cmd)
    report = load_report(report_path)
    result["convert"] = {
        "returncode": conv.returncode,
        "report_found": report is not None,
    }
    if conv.returncode != 0 or not ofd.is_file() or ofd.stat().st_size == 0 or report is None:
        result["errors"].append(
            f"convert failed rc={conv.returncode}: {cmd_tail(conv) or 'missing output OFD or report'}"
        )
        result["status"] = "error"
        return result
    report_result = report.get("result", {})
    if report_result.get("error") != "OK" or report_result.get("error_code", 0) != 0:
        result["errors"].append(
            f"convert report error: {report_result.get('error')} ({report_result.get('message', '')})"
        )
    result["convert"].update(
        {
            "error": report_result.get("error"),
            "message": report_result.get("message", ""),
            "byte_size": ofd.stat().st_size,
            "pages_total": report.get("summary", {}).get("pages_total"),
            "pages_vector": report.get("summary", {}).get("pages_vector"),
            "pages_raster_fallback": report.get("summary", {}).get("pages_raster_fallback"),
            "pages_raster_forced": report.get("summary", {}).get("pages_raster_forced"),
            "grade_counts": report.get("summary", {}).get("grade_counts", {}),
            "fallback_reason_counts": report.get("summary", {}).get("fallback_reason_counts", {}),
            "modes": sorted({p.get("mode", "") for p in report.get("pages", [])}),
            "warnings": sorted({w.get("code", "") for w in report.get("warnings", [])}),
        }
    )

    xsd = validate_ofd(ofd, tools["xsd_dir"])
    result["xsd"] = xsd
    if xsd.get("status") != "valid" or xsd.get("xsd_loaded") != 18:
        result["errors"].append("XSD validation failed")

    if args.no_zc310:
        result["strict"] = {"status": "skipped", "reason": "--no-zc310"}
    else:
        validator_json = case_dir / "validate.json"
        val = run_cmd(
            [tools["ofd_validator"], "--mode", "strict", "--format", "json", "-o", validator_json, ofd]
        )
        strict = load_report(validator_json)
        if strict is None:
            result["strict"] = {"status": "error", "message": cmd_tail(val)}
            result["errors"].append("zc310 strict validator failed to produce JSON")
        else:
            summary = strict.get("summary", {})
            result["strict"] = {
                "status": strict.get("status"),
                "errors": summary.get("errors"),
                "warnings": summary.get("warnings"),
                "files": summary.get("files"),
            }
            if (
                strict.get("status") != "valid"
                or summary.get("errors", 0) != 0
                or summary.get("warnings", 0) != 0
            ):
                result["errors"].append("zc310 strict validation failed")

    raw_pages_total = report.get("summary", {}).get("pages_total")
    report_pages = raw_pages_total if isinstance(raw_pages_total, int) else 0
    raw_pages_written = report.get("output", {}).get("pages_written")
    report_written = raw_pages_written if isinstance(raw_pages_written, int) else None
    ofd_pages, ofd_page_errors = read_ofd_pages(ofd)
    result["errors"].extend(ofd_page_errors)

    if args.no_render:
        result["errors"].extend(check_page_counts(report_pages, report_written, None, ofd_pages))
        result["status"] = "error" if result["errors"] else "ok"
        return result

    if report_pages <= 0:
        result["errors"].append(f"report pages_total invalid: {raw_pages_total!r}")
        result["status"] = "error"
        return result

    assert classes_dir is not None
    render_dir = case_dir / "render"
    pdf_dir = render_dir / "pdf"
    ofdrw_dir = render_dir / "ofdrw"
    zc310_dir = render_dir / "zc310"
    for directory in (pdf_dir, ofdrw_dir, zc310_dir):
        directory.mkdir(parents=True, exist_ok=True)
    manifest_path = render_dir / "pdf_manifest.json"

    pdf_cmd: list[Path | str] = [
        tools["pdf_renderer"],
        input_copy,
        pdf_dir,
        "--dpi",
        str(args.dpi),
        "--manifest",
        manifest_path,
    ]
    if args.password:
        pdf_cmd += ["--password", args.password]
    pdf_proc = run_cmd(pdf_cmd)
    if pdf_proc.returncode != 0:
        result["errors"].append(f"PDF render failed rc={pdf_proc.returncode}: {cmd_tail(pdf_proc)}")
    manifest = load_json(manifest_path) if manifest_path.is_file() else None
    pdf_pages = manifest.get("page_count") if isinstance(manifest, dict) else None
    if pdf_pages is None:
        result["errors"].append("PDF render manifest missing or invalid")
    result["errors"].extend(check_page_counts(report_pages, report_written, pdf_pages, ofd_pages))
    pdf_manifest_errors, pdf_meta = check_pdf_manifest(manifest, report_pages, pdf_dir)
    result["errors"].extend(pdf_manifest_errors)

    classpath_ofdrw = os.pathsep.join([str(tools["ofdrw_lib"] / "*"), str(classes_dir)])
    ofdrw_proc = run_cmd(
        [tools["java"], "-Djava.awt.headless=true", "-cp", classpath_ofdrw, "OfdRender", ofd, ofdrw_dir, str(args.dpi)]
        + [str(i) for i in range(report_pages)]
    )
    if ofdrw_proc.returncode != 0:
        result["errors"].append(f"OFDRW render failed rc={ofdrw_proc.returncode}: {cmd_tail(ofdrw_proc)}")

    if not args.no_zc310:
        zc310_proc = run_cmd(
            [tools["ofd_converter"], "--format", "png", "--dpi", str(args.dpi), "-o", zc310_dir, ofd]
        )
        if zc310_proc.returncode != 0:
            result["errors"].append(f"zc310 render failed rc={zc310_proc.returncode}: {cmd_tail(zc310_proc)}")

    for page in range(report_pages):
        page_num = page + 1
        page_record: dict = {"page": page_num, "ofdrw": {"ok": False}, "zc310": {"ok": False}}
        pdf_png = pdf_dir / f"page_{page_num}.png"
        engine_paths: list[tuple[str, Path]] = [("ofdrw", ofdrw_dir / f"{page}.png")]
        if not args.no_zc310:
            engine_paths.append(("zc310", zc310_dir / f"page-{page_num:04d}.png"))
        for engine, ofd_png in engine_paths:
            if not pdf_png.is_file():
                page_record[engine] = {"ok": False, "error": "missing PDF render output"}
                continue
            if not ofd_png.is_file() or ofd_png.stat().st_size == 0:
                result["errors"].append(f"{engine} page {page_num} missing render output")
                page_record[engine] = {"ok": False, "error": "missing render output"}
                continue
            cmp_proc = run_cmd(
                [
                    tools["java"],
                    "-Djava.awt.headless=true",
                    "-cp",
                    classes_dir,
                    "ImageCompare",
                    pdf_png,
                    ofd_png,
                    str(args.threshold),
                ]
            )
            metric = parse_comparator_output(cmp_proc.stdout)
            if cmp_proc.returncode != 0 or metric is None:
                result["errors"].append(f"ImageCompare {engine} page {page_num} failed")
                page_record[engine] = {
                    "ok": False,
                    "error": "compare failed",
                    "stderr": cmd_tail(cmp_proc),
                }
                continue
            shape_errors = check_metric_shape(metric, pdf_meta.get(page_num), args.threshold)
            if shape_errors:
                for item in shape_errors:
                    result["errors"].append(f"{engine} page {page_num}: {item}")
                page_record[engine] = {"ok": False, "error": "; ".join(shape_errors), "raw": metric}
            else:
                page_record[engine] = {"ok": True, **metric}
        result["pages"].append(page_record)

    result["ofdrw"] = aggregate_pages(result["pages"], "ofdrw")
    if not args.no_zc310:
        result["zc310"] = aggregate_pages(result["pages"], "zc310")
    for reader in READERS:
        if reader == "zc310" and args.no_zc310:
            continue
        aggregate = result.get(reader)
        if aggregate is None or aggregate.get("pages") != report_pages:
            pages_ok = 0 if aggregate is None else aggregate.get("pages")
            result["errors"].append(f"{reader} metrics incomplete: pages={pages_ok}/{report_pages}")
    result["status"] = "error" if result["errors"] else "ok"
    return result


def discover_inputs(args: argparse.Namespace) -> list[Path]:
    if args.input:
        inputs = [Path(item) for item in args.input]
        for path in inputs:
            if not path.is_file():
                raise ToolError(f"input PDF not found: {path}")
    else:
        input_dir = Path(args.input_dir) if args.input_dir else REPO_ROOT / "tests/data"
        if not input_dir.is_dir():
            raise ToolError(f"input directory not found: {input_dir}")
        inputs = sorted(
            path
            for path in input_dir.glob("*.pdf")
            if path.is_file() and path.name != "encrypted_rc4.pdf"
        )
        if not inputs:
            raise ToolError(f"empty input set: no measurable PDFs in {input_dir}")
    if not inputs:
        raise ToolError("empty input set")
    names = [path.stem for path in inputs]
    duplicates = sorted({name for name in names if names.count(name) > 1})
    if duplicates:
        raise ToolError("duplicate input sample names: " + ", ".join(duplicates))
    return inputs


def fmt_metric(metric: dict | None) -> str:
    if not metric:
        return "-"
    return f"{metric['avg_diff_pct']:.2f}%/{metric['max_diff_pct']:.2f}%/{metric['avg_mae']:.2f}"


def build_summary(args: argparse.Namespace, results: list[dict], tools: dict[str, Path] | None = None) -> dict:
    ok_count = sum(1 for r in results if r["status"] == "ok")
    summary = {
        "schema": "ofdium.metrics/1",
        "options": {
            "mode": args.mode,
            "dpi": args.dpi,
            "threshold": args.threshold,
            "no_render": bool(args.no_render),
            "no_zc310": bool(args.no_zc310),
        },
        "totals": {"cases": len(results), "ok": ok_count, "errors": len(results) - ok_count},
        "cases": results,
    }
    if tools is not None:
        summary["tools"] = {key: str(value) for key, value in sorted(tools.items())}
    return summary


def write_summary(args: argparse.Namespace, results: list[dict], summary: dict) -> None:
    args.out.mkdir(parents=True, exist_ok=True)
    (args.out / "summary.json").write_text(
        json.dumps(summary, ensure_ascii=False, indent=2) + "\n", encoding="utf-8", newline="\n"
    )
    fields = [
        "name",
        "status",
        "mode",
        "pages_total",
        "pages_vector",
        "pages_raster_fallback",
        "byte_size",
        "grade_counts",
        "fallback_reasons",
        "warnings",
        "xsd_status",
        "xsd_errors",
        "strict_status",
        "strict_errors",
        "ofdrw_avg_diff_pct",
        "ofdrw_max_diff_pct",
        "ofdrw_avg_mae",
        "zc310_avg_diff_pct",
        "zc310_max_diff_pct",
        "zc310_avg_mae",
        "errors",
    ]
    with (args.out / "summary.csv").open("w", encoding="utf-8", newline="") as fh:
        writer = csv.DictWriter(fh, fieldnames=fields)
        writer.writeheader()
        for r in results:
            c = r.get("convert", {}) or {}
            writer.writerow(
                {
                    "name": r["name"],
                    "status": r["status"],
                    "mode": ",".join(c.get("modes", [])),
                    "pages_total": c.get("pages_total", 0),
                    "pages_vector": c.get("pages_vector", 0),
                    "pages_raster_fallback": c.get("pages_raster_fallback", 0),
                    "byte_size": c.get("byte_size", 0),
                    "grade_counts": json.dumps(c.get("grade_counts", {}), ensure_ascii=False),
                    "fallback_reasons": json.dumps(c.get("fallback_reason_counts", {}), ensure_ascii=False),
                    "warnings": ";".join(c.get("warnings", [])),
                    "xsd_status": (r.get("xsd") or {}).get("status", ""),
                    "xsd_errors": len((r.get("xsd") or {}).get("errors", [])),
                    "strict_status": (r.get("strict") or {}).get("status", ""),
                    "strict_errors": (r.get("strict") or {}).get("errors", ""),
                    "ofdrw_avg_diff_pct": (r.get("ofdrw") or {}).get("avg_diff_pct", ""),
                    "ofdrw_max_diff_pct": (r.get("ofdrw") or {}).get("max_diff_pct", ""),
                    "ofdrw_avg_mae": (r.get("ofdrw") or {}).get("avg_mae", ""),
                    "zc310_avg_diff_pct": (r.get("zc310") or {}).get("avg_diff_pct", ""),
                    "zc310_max_diff_pct": (r.get("zc310") or {}).get("max_diff_pct", ""),
                    "zc310_avg_mae": (r.get("zc310") or {}).get("avg_mae", ""),
                    "errors": " | ".join(r.get("errors", [])),
                }
            )


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--input", action="append", type=Path, default=[], help="PDF path (repeatable); default all fixed fixtures")
    parser.add_argument("--input-dir", type=Path, help="directory of PDFs when --input is not given (default tests/data)")
    parser.add_argument("--out", type=Path, default=REPO_ROOT / "build/p1-visual/metrics")
    parser.add_argument("--dpi", type=int, default=150)
    parser.add_argument("--threshold", type=int, default=16, help="per-channel pixel delta threshold (default 16, approved baseline)")
    parser.add_argument("--mode", default="auto", choices=["auto", "vector-only", "raster"])
    parser.add_argument("--password")
    parser.add_argument("--no-render", action="store_true", help="only convert + XSD/validation")
    parser.add_argument("--no-zc310", action="store_true", help="explicitly disable zc310 strict/render cross-check")
    parser.add_argument("--baseline", type=Path, help="per-sample/per-page/per-reader baseline summary JSON (strict non-regression, no bypass)")
    parser.add_argument("--max-diff-pct", type=float, default=None, help="explicit absolute limit for per-page diff_ratio in percent (finite)")
    parser.add_argument("--max-mae", type=float, default=None, help="explicit absolute limit for per-page MAE (0..255, finite)")
    parser.add_argument("--report-only", action="store_true", help="allow run without visual baseline/threshold criteria (structural checks still enforced)")
    parser.add_argument("--cli", type=Path)
    parser.add_argument("--pdf-renderer", type=Path)
    parser.add_argument("--java", type=Path)
    parser.add_argument("--javac", type=Path)
    parser.add_argument("--ofdrw-lib", type=Path)
    parser.add_argument("--ofd-validator", type=Path)
    parser.add_argument("--ofd-converter", type=Path)
    parser.add_argument("--xsd-dir", type=Path)
    args = parser.parse_args(argv)

    if args.dpi <= 0:
        print("error: --dpi must be positive", file=sys.stderr)
        return 2
    if args.threshold < 0:
        print("error: --threshold must be non-negative", file=sys.stderr)
        return 2
    for label, value in (("--max-diff-pct", args.max_diff_pct), ("--max-mae", args.max_mae)):
        if value is not None and (not math.isfinite(value) or value < 0):
            print(f"error: {label} must be a finite non-negative number", file=sys.stderr)
            return 2

    has_visual_criteria = (
        args.baseline is not None or args.max_diff_pct is not None or args.max_mae is not None
    )
    if not args.report_only and not has_visual_criteria:
        print(
            "error: visual gate requires --baseline and/or --max-diff-pct/--max-mae "
            "(or pass --report-only for report without visual criteria)",
            file=sys.stderr,
        )
        return 2
    if not args.report_only and args.no_render:
        print("error: visual gate requires rendering; --no-render cannot be combined with baseline/threshold gate", file=sys.stderr)
        return 2

    baseline = None
    if args.baseline is not None:
        if not args.baseline.is_file():
            print(f"error: baseline file not found: {args.baseline}", file=sys.stderr)
            return 2
        baseline = load_json(args.baseline)
        if not isinstance(baseline, dict):
            print(f"error: baseline file is not valid JSON: {args.baseline}", file=sys.stderr)
            return 2

    try:
        inputs = discover_inputs(args)
        tools = resolve_tools(args)
        classes_dir = None
        if not args.no_render:
            classes_dir = ensure_java_classes(tools["javac"], tools["ofdrw_lib"], args.out / "java_classes")
    except Exception as exc:  # noqa: BLE001 - 缺依赖/空集/编译失败统一返回配置错误
        print(f"error: {exc}", file=sys.stderr)
        return 2

    print(f"cli: {tools['cli']}", flush=True)

    results: list[dict] = []
    for index, pdf in enumerate(inputs, 1):
        try:
            result = process_case(index, pdf, args, tools, classes_dir)
        except Exception as exc:  # noqa: BLE001 - 单样本失败不静默，记录为 error
            result = {"name": pdf.stem, "input": str(pdf), "status": "error", "errors": [str(exc)]}
        results.append(result)
        c = result.get("convert", {}) or {}
        print(
            f"[{index}/{len(inputs)}] {result['name']}: {result['status']} "
            f"mode={c.get('pages_vector', '-')}/{c.get('pages_raster_fallback', '-')} "
            f"xsd={(result.get('xsd') or {}).get('status', '-')} "
            f"strict={(result.get('strict') or {}).get('status', '-')} "
            f"OFDRW={fmt_metric(result.get('ofdrw'))} zc310={fmt_metric(result.get('zc310'))}",
            flush=True,
        )
        for err in result.get("errors", []):
            print("  error: " + err, flush=True)

    summary = build_summary(args, results, tools)
    structural_failures: list[str] = []
    for result in results:
        if result.get("status") != "ok":
            errors = result.get("errors") or ["case status is error"]
            for err in errors:
                structural_failures.append(f"case {result.get('name', '?')}: {err}")
    visual_gate_executed = (not args.report_only) and has_visual_criteria
    visual_failures: list[str] = []
    if visual_gate_executed:
        if baseline is not None:
            visual_failures.extend(check_baseline(summary, baseline))
        if args.max_diff_pct is not None or args.max_mae is not None:
            visual_failures.extend(check_thresholds(results, args.max_diff_pct, args.max_mae))
    gate = evaluate_gate(visual_gate_executed, structural_failures, visual_failures)
    gate.update(
        {
            "baseline": str(args.baseline) if args.baseline is not None else None,
            "thresholds": {"max_diff_pct": args.max_diff_pct, "max_mae": args.max_mae},
            "report_only": bool(args.report_only),
        }
    )
    summary["gate"] = gate
    write_summary(args, results, summary)
    failures = gate["failures"]
    if visual_gate_executed:
        print(
            f"gate: {'PASS' if gate['status'] == 'passed' else 'FAIL'} "
            f"(cases={len(results)}, failures={len(failures)})"
        )
    else:
        structural_label = "PASS" if gate["structural_passed"] else "FAIL"
        print(
            f"gate: NOT EXECUTED (report-only; structural {structural_label}, failures={len(failures)})"
        )
    for failure in failures[:50]:
        print("  gate failure: " + failure)
    if len(failures) > 50:
        print(f"  ... {len(failures) - 50} more failures in summary.json")
    print(f"summary: {args.out / 'summary.json'} ; {args.out / 'summary.csv'}")
    return 0 if not failures else 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
