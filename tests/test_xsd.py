#!/usr/bin/env python3
"""CTest 入口：用仓库内 18 个 XSD 直接校验转换产物，并验证坏 XML 会被拒绝。"""
from __future__ import annotations

import re
import subprocess
import sys
import zipfile
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent.parent / "tools"
sys.path.insert(0, str(TOOLS_DIR))
from ofd_xsd_validate import validate_ofd  # noqa: E402


def fail(message: str) -> None:
    print(f"XSD test failed: {message}", file=sys.stderr)
    raise SystemExit(1)


def main(argv: list[str]) -> int:
    if len(argv) != 4:
        print("usage: test_xsd.py <ofdium-cli> <repo-root> <work-dir>", file=sys.stderr)
        return 2
    cli = Path(argv[1])
    repo_root = Path(argv[2])
    work = Path(argv[3])
    work.mkdir(parents=True, exist_ok=True)

    fixtures = [
        "simple",
        "shading",
        "clip_complex",
        "text_clip",
        "image_stencil",
        "embedded_font",
        "cff_opentype",
        "vertical_text",
        "pattern_fill",
        "group_softmask",
        "radial_shading_eccentric",
        "cmyk_jpeg",
        "structure",
    ]
    for name in fixtures:
        pdf = repo_root / "tests" / "data" / f"{name}.pdf"
        ofd = work / f"{name}.ofd"
        proc = subprocess.run(
            [str(cli), str(pdf), str(ofd), "--mode", "auto"],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        if proc.returncode != 0 or not ofd.exists():
            fail(f"convert {name} failed: rc={proc.returncode} {proc.stderr.strip()}")
        result = validate_ofd(ofd, repo_root / "references" / "xsd")
        if result["status"] != "valid" or result["xsd_loaded"] != 18:
            fail(f"{name}.ofd XSD invalid: {result}")
        if result["xml_files_checked"] < 3:
            fail(f"{name}.ofd expected >=3 XML files, got {result['xml_files_checked']}")
        print(f"xsd ok: {name}.ofd ({result['xml_files_checked']} xml, 18 schemas)")

    # 反向用例：破坏 Content.xml 中的 PhysicalBox 数值，校验器必须报告错误。
    source = work / "simple.ofd"
    bad = work / "simple_bad_xsd.ofd"
    with zipfile.ZipFile(source, "r") as zin, zipfile.ZipFile(bad, "w", zipfile.ZIP_DEFLATED) as zout:
        for item in zin.infolist():
            data = zin.read(item.filename)
            if item.filename.endswith("Content.xml"):
                text = data.decode("utf-8")
                mutated = re.sub(r'Size="[^"]*"', 'Size="not-a-number"', text, count=1)
                if mutated == text:
                    fail("failed to mutate TextObject Size for negative XSD test")
                data = mutated.encode("utf-8")
            zout.writestr(item, data)
    bad_result = validate_ofd(bad, repo_root / "references" / "xsd")
    if bad_result["status"] != "invalid" or not bad_result["errors"]:
        fail(f"negative XSD case unexpectedly passed: {bad_result}")
    print(f"xsd negative case rejected: {len(bad_result['errors'])} error(s)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
