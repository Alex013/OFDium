#!/usr/bin/env python3
"""使用仓库 references/xsd 下的 18 个 XSD 直接校验 OFD 包内 XML。

用法:
    python tools/ofd_xsd_validate.py <input.ofd> [--xsd-dir references/xsd] [--json out.json]

依赖 lxml（用于 XML Schema 1.0 校验）。校验前会编译全部 18 个 XSD，确保 Schema
本身可用；随后按根元素选择对应 Schema 校验包内每个 XML 文件。
"""
from __future__ import annotations

import argparse
import json
import sys
import zipfile
from pathlib import Path

try:
    from lxml import etree
except Exception as exc:  # pragma: no cover - 依赖缺失时给出可读错误
    etree = None
    _LXML_IMPORT_ERROR = exc
else:
    _LXML_IMPORT_ERROR = None

# 根元素 → 主 Schema 文件。其它 18 个文件也会全部编译（含 Profile/GMT/扩展定义）。
_ROOT_SCHEMA = {
    "OFD": "OFD.xsd",
    "Document": "Document.xsd",
    "Res": "Res.xsd",
    "Page": "Page.xsd",
    "PageAnnot": "Annotation.xsd",
    "Annotations": "Annotations.xsd",
    "Attachments": "Attachments.xsd",
    "CustomTags": "CustomTags.xsd",
    "Extensions": "Extensions.xsd",
    "Signature": "Signature.xsd",
    "Signatures": "Signatures.xsd",
    "DocVersion": "Version.xsd",
    "OFDEntries": "OFDEntriesGMT0099.xsd",
    "DocEntries": "OFDEntriesGMT0099.xsd",
}


def _local_name(tag: str) -> str:
    if "}" in tag:
        return tag.rsplit("}", 1)[1]
    return tag


def load_schemas(xsd_dir: Path) -> tuple[dict[str, object], int]:
    if etree is None:
        raise RuntimeError(f"lxml 不可用，无法执行 XSD 校验: {_LXML_IMPORT_ERROR}")
    files = sorted(xsd_dir.glob("*.xsd"))
    if not files:
        raise RuntimeError(f"未找到 XSD 文件: {xsd_dir}")
    compiled: dict[str, object] = {}
    for path in files:
        compiled[path.name] = etree.XMLSchema(etree.parse(str(path)))
    return compiled, len(files)


def validate_ofd(ofd_path: Path, xsd_dir: Path | None = None) -> dict:
    """校验单个 OFD；返回可序列化结果，不抛出校验失败异常。"""
    repo_root = Path(__file__).resolve().parent.parent
    if xsd_dir is None:
        xsd_dir = repo_root / "references" / "xsd"
    result = {
        "file": str(ofd_path),
        "status": "valid",
        "xsd_loaded": 0,
        "xml_files_checked": 0,
        "errors": [],
    }
    try:
        schemas, schema_count = load_schemas(Path(xsd_dir))
        result["xsd_loaded"] = schema_count
    except Exception as exc:
        result["status"] = "invalid"
        result["errors"].append({"file": "", "line": 0, "message": f"schema load failed: {exc}"})
        return result

    try:
        with zipfile.ZipFile(ofd_path, "r") as zf:
            names = sorted(n for n in zf.namelist() if n.lower().endswith(".xml"))
            if not names:
                result["status"] = "invalid"
                result["errors"].append({"file": "", "line": 0, "message": "OFD 中未找到 XML 文件"})
                return result
            for name in names:
                result["xml_files_checked"] += 1
                try:
                    root = etree.fromstring(zf.read(name))
                except Exception as exc:
                    result["errors"].append({"file": name, "line": 0, "message": f"XML parse failed: {exc}"})
                    continue
                schema_name = _ROOT_SCHEMA.get(_local_name(root.tag))
                if schema_name is None or schema_name not in schemas:
                    result["errors"].append(
                        {"file": name, "line": 0, "message": f"no schema mapping for root <{_local_name(root.tag)}>"}
                    )
                    continue
                schema = schemas[schema_name]
                if not schema.validate(etree.ElementTree(root)):
                    for entry in schema.error_log:
                        result["errors"].append(
                            {
                                "file": name,
                                "line": int(getattr(entry, "line", 0) or 0),
                                "message": str(entry.message),
                            }
                        )
    except Exception as exc:
        result["errors"].append({"file": str(ofd_path), "line": 0, "message": f"OFD open failed: {exc}"})

    if result["errors"]:
        result["status"] = "invalid"
    return result


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ofd", type=Path)
    parser.add_argument("--xsd-dir", type=Path, default=None)
    parser.add_argument("--json", dest="json_out", type=Path, default=None)
    args = parser.parse_args(argv)

    result = validate_ofd(args.ofd, args.xsd_dir)
    text = json.dumps(result, ensure_ascii=False, indent=2)
    if args.json_out is not None:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        args.json_out.write_text(text + "\n", encoding="utf-8", newline="\n")
    print(text)
    return 0 if result["status"] == "valid" else 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
