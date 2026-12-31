#!/usr/bin/env python3
"""OFDium 自动化度量工具：转换 + XSD/严格校验 + OFDRW/zc310 渲染 + 像素比对。

默认会跑 tests/data 下除 encrypted_rc4.pdf 之外的固定样本；也支持用 --input 指定
任意 PDF（可重复传入）。外部工具路径可通过参数或环境变量覆盖，便于在固定基线
环境中复现：
    OFDIUM_CLI / OFDIUM_PDF_RENDERER / OFDIUM_JAVA / OFDIUM_OFDRW_LIB
    OFDIUM_OFD_VALIDATOR / OFDIUM_OFD_CONVERTER / OFDIUM_XSD_DIR

输出：<out>/summary.json、<out>/summary.csv，以及每个用例的中间产物。
"""
from __future__ import annotations

import argparse
import csv
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
TOOLS_DIR = REPO_ROOT / "tools"
sys.path.insert(0, str(TOOLS_DIR))
from ofd_xsd_validate import validate_ofd  # noqa: E402


class ToolError(RuntimeError):
    pass


def workspace_tools_dir() -> Path:
    # D:/Workspace/Projects/Pdf2Ofd -> D:/Workspace/Tools
    return REPO_ROOT.parent.parent / "Tools"


def first_existing(candidates: list[Path | str | None]) -> Path | None:
    for item in candidates:
        if not item:
            continue
        path = Path(item)
        if path.exists():
            return path
    return None


def resolve_tools(args: argparse.Namespace) -> dict[str, Path]:
    tools = workspace_tools_dir()
    cli = first_existing([args.cli, os.environ.get("OFDIUM_CLI"), REPO_ROOT / "build/release/bin/Release/ofdium-cli.exe"])
    pdf_renderer = first_existing(
        [args.pdf_renderer, os.environ.get("OFDIUM_PDF_RENDERER"), REPO_ROOT / "poc/build/Release/p0_probe.exe"]
    )
    java = first_existing(
        [
            args.java,
            os.environ.get("OFDIUM_JAVA"),
            shutil.which("java"),
            Path(os.environ.get("JAVA_HOME", "")) / "bin/java.exe" if os.environ.get("JAVA_HOME") else None,
            tools / "jdk-21/bin/java.exe",
            Path("D:/Workspace/Tools/jdk-21/bin/java.exe"),
        ]
    )
    ofdrw_lib = first_existing(
        [args.ofdrw_lib, os.environ.get("OFDIUM_OFDRW_LIB"), tools / "ofdrw-2.5.5/lib", Path("D:/Workspace/Tools/ofdrw-2.5.5/lib")]
    )
    validator = first_existing(
        [
            args.ofd_validator,
            os.environ.get("OFDIUM_OFD_VALIDATOR"),
            tools / "ofd-zc310-0.3.2/ofd-validator-windows-amd64/ofd-validator/ofd-validator.exe",
            Path("D:/Workspace/Tools/ofd-zc310-0.3.2/ofd-validator-windows-amd64/ofd-validator/ofd-validator.exe"),
        ]
    )
    converter = first_existing(
        [
            args.ofd_converter,
            os.environ.get("OFDIUM_OFD_CONVERTER"),
            tools / "ofd-zc310-0.3.2/ofd-converter-windows-amd64/ofd-converter/ofd-converter.exe",
            Path("D:/Workspace/Tools/ofd-zc310-0.3.2/ofd-converter-windows-amd64/ofd-converter/ofd-converter.exe"),
        ]
    )
    xsd_dir = first_existing([args.xsd_dir, os.environ.get("OFDIUM_XSD_DIR"), REPO_ROOT / "references/xsd"])

    resolved: dict[str, Path] = {}
    missing: list[str] = []
    for key, value in [("cli", cli), ("xsd_dir", xsd_dir), ("ofd_validator", validator)]:
        if value is None:
            missing.append(key)
        else:
            resolved[key] = value
    if not args.no_render:
        for key, value in [
            ("pdf_renderer", pdf_renderer),
            ("java", java),
            ("ofdrw_lib", ofdrw_lib),
            ("ofd_converter", converter),
        ]:
            if value is None:
                missing.append(key)
            else:
                resolved[key] = value
    if missing:
        raise ToolError("missing required tools: " + ", ".join(missing) + " (use CLI options or env vars)")
    return resolved


def run_cmd(cmd: list[Path | str], timeout: int = 600) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [str(x) for x in cmd],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )


def ensure_java_classes(java_exe: Path, ofdrw_lib: Path, classes_dir: Path) -> Path:
    javac = java_exe.with_name("javac.exe" if os.name == "nt" else "javac")
    if not javac.exists():
        raise ToolError(f"javac not found next to java: {javac}")
    sources = [REPO_ROOT / "poc/tools/OfdRender.java", REPO_ROOT / "poc/tools/ImageCompare.java"]
    target = classes_dir / "OfdRender.class"
    if target.exists() and all(s.stat().st_mtime <= target.stat().st_mtime for s in sources):
        return classes_dir
    classes_dir.mkdir(parents=True, exist_ok=True)
    classpath = str(ofdrw_lib / "*")
    proc = run_cmd([javac, "-encoding", "UTF-8", "-cp", classpath, "-d", classes_dir, *sources], timeout=120)
    if proc.returncode != 0:
        raise ToolError(f"javac failed: {proc.stderr.strip() or proc.stdout.strip()}")
    return classes_dir


def load_report(path: Path) -> dict | None:
    if not path.exists():
        return None
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except Exception:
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
    report_path = case_dir / "report.json"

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
        "--report",
        report_path,
    ]
    if args.password:
        cmd += ["--password", args.password]
    conv = run_cmd(cmd)
    report = load_report(report_path)
    result["convert"] = {
        "returncode": conv.returncode,
        "report_found": report is not None,
    }
    if conv.returncode != 0 or not ofd.exists() or report is None:
        result["errors"].append(
            f"convert failed rc={conv.returncode}: {(conv.stderr or conv.stdout).strip()[:300]}"
        )
        result["status"] = "error"
        return result
    result["convert"].update(
        {
            "error": report.get("result", {}).get("error"),
            "message": report.get("result", {}).get("message", ""),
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
    if xsd["status"] != "valid" or xsd["xsd_loaded"] != 18:
        result["errors"].append("XSD validation failed")

    validator_json = case_dir / "validate.json"
    val = run_cmd(
        [tools["ofd_validator"], "--mode", "strict", "--format", "json", "-o", validator_json, ofd]
    )
    strict = load_report(validator_json)
    if strict is None:
        result["strict"] = {"status": "error", "message": (val.stderr or val.stdout).strip()[:300]}
        result["errors"].append("zc310 strict validator failed to produce JSON")
    else:
        summary = strict.get("summary", {})
        result["strict"] = {
            "status": strict.get("status"),
            "errors": summary.get("errors"),
            "warnings": summary.get("warnings"),
            "files": summary.get("files"),
        }
        if strict.get("status") != "valid" or summary.get("errors", 0) != 0:
            result["errors"].append("zc310 strict validation failed")

    page_count = int(report.get("summary", {}).get("pages_total", 0))
    if args.no_render or page_count <= 0:
        if result["errors"]:
            result["status"] = "error"
        return result

    assert classes_dir is not None
    render_dir = case_dir / "render"
    pdf_dir = render_dir / "pdf"
    ofdrw_dir = render_dir / "ofdrw"
    zc310_dir = render_dir / "zc310"
    for d in (pdf_dir, ofdrw_dir, zc310_dir):
        d.mkdir(parents=True, exist_ok=True)

    classpath_ofdrw = os.pathsep.join([str(tools["ofdrw_lib"] / "*"), str(classes_dir)])
    proc = run_cmd(
        [tools["java"], "-Djava.awt.headless=true", "-cp", classpath_ofdrw, "OfdRender", ofd, ofdrw_dir, args.dpi]
        + [str(i) for i in range(page_count)]
    )
    if proc.returncode != 0:
        result["errors"].append(f"OFDRW render failed: {(proc.stderr or proc.stdout).strip()[:300]}")
    proc = run_cmd(
        [tools["ofd_converter"], "--format", "png", "--dpi", str(args.dpi), "-o", zc310_dir, ofd]
    )
    if proc.returncode != 0:
        result["errors"].append(f"zc310 render failed: {(proc.stderr or proc.stdout).strip()[:300]}")

    for page in range(page_count):
        pdf_png = pdf_dir / f"page_{page + 1}.png"
        probe = run_cmd([tools["pdf_renderer"], "render", input_copy, str(page + 1), pdf_png, "--dpi", str(args.dpi)])
        if probe.returncode != 0 or not pdf_png.exists():
            result["errors"].append(f"PDF render page {page + 1} failed")
            continue
        page_record = {"page": page + 1, "ofdrw": {"ok": False}, "zc310": {"ok": False}}
        for engine, ofd_png in [
            ("ofdrw", ofdrw_dir / f"{page}.png"),
            ("zc310", zc310_dir / f"page-{page + 1:04d}.png"),
        ]:
            if not ofd_png.exists():
                result["errors"].append(f"{engine} page {page + 1} missing render output")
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
            line = next((ln for ln in reversed(cmp_proc.stdout.splitlines()) if ln.strip().startswith("{")), "")
            try:
                metric = json.loads(line) if line else None
            except Exception:
                metric = None
            if cmp_proc.returncode != 0 or metric is None:
                result["errors"].append(f"ImageCompare {engine} page {page + 1} failed")
                continue
            page_record[engine] = {"ok": True, **metric}
        result["pages"].append(page_record)

    result["ofdrw"] = aggregate_pages(result["pages"], "ofdrw")
    result["zc310"] = aggregate_pages(result["pages"], "zc310")
    if result["errors"]:
        result["status"] = "error"
    return result


def fmt_metric(metric: dict | None) -> str:
    if not metric:
        return "-"
    return f"{metric['avg_diff_pct']:.2f}%/{metric['max_diff_pct']:.2f}%/{metric['avg_mae']:.2f}"


def write_summary(args: argparse.Namespace, results: list[dict]) -> None:
    ok_count = sum(1 for r in results if r["status"] == "ok")
    summary = {
        "schema": "ofdium.metrics/1",
        "options": {
            "mode": args.mode,
            "dpi": args.dpi,
            "threshold": args.threshold,
            "no_render": args.no_render,
        },
        "totals": {"cases": len(results), "ok": ok_count, "errors": len(results) - ok_count},
        "cases": results,
    }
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
            c = r.get("convert", {})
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
                    "xsd_status": r.get("xsd", {}).get("status", ""),
                    "xsd_errors": len(r.get("xsd", {}).get("errors", [])),
                    "strict_status": r.get("strict", {}).get("status", ""),
                    "strict_errors": r.get("strict", {}).get("errors", ""),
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
    parser.add_argument("--input", action="append", type=Path, default=[], help="PDF path (repeatable); default all tests/data fixtures")
    parser.add_argument("--out", type=Path, default=REPO_ROOT / "out/metrics")
    parser.add_argument("--dpi", type=int, default=150)
    parser.add_argument("--threshold", type=int, default=16)
    parser.add_argument("--mode", default="auto", choices=["auto", "vector-only", "raster"])
    parser.add_argument("--password")
    parser.add_argument("--no-render", action="store_true", help="only convert + XSD/strict validation")
    parser.add_argument("--cli", type=Path)
    parser.add_argument("--pdf-renderer", type=Path)
    parser.add_argument("--java", type=Path)
    parser.add_argument("--ofdrw-lib", type=Path)
    parser.add_argument("--ofd-validator", type=Path)
    parser.add_argument("--ofd-converter", type=Path)
    parser.add_argument("--xsd-dir", type=Path)
    args = parser.parse_args(argv)

    try:
        tools = resolve_tools(args)
        classes_dir = None
        if not args.no_render:
            classes_dir = ensure_java_classes(tools["java"], tools["ofdrw_lib"], args.out / "java_classes")
    except Exception as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    inputs = args.input if args.input else sorted(
        p for p in (REPO_ROOT / "tests/data").glob("*.pdf") if p.name != "encrypted_rc4.pdf"
    )
    if not inputs:
        print("error: no input PDFs", file=sys.stderr)
        return 2

    results: list[dict] = []
    for index, pdf in enumerate(inputs, 1):
        try:
            result = process_case(index, pdf, args, tools, classes_dir)
        except Exception as exc:
            result = {"name": pdf.stem, "input": str(pdf), "status": "error", "errors": [str(exc)]}
        results.append(result)
        c = result.get("convert", {})
        print(
            f"[{index}/{len(inputs)}] {result['name']}: {result['status']} "
            f"mode={c.get('pages_vector', '-')}/{c.get('pages_raster_fallback', '-')} "
            f"xsd={result.get('xsd', {}).get('status', '-')} "
            f"strict={result.get('strict', {}).get('status', '-')} "
            f"OFDRW={fmt_metric(result.get('ofdrw'))} zc310={fmt_metric(result.get('zc310'))}",
            flush=True,
        )
        if result["errors"]:
            print("  errors: " + " | ".join(result["errors"]), flush=True)

    write_summary(args, results)
    print(f"summary: {args.out / 'summary.json'} ; {args.out / 'summary.csv'}")
    return 0 if all(r["status"] == "ok" for r in results) else 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
