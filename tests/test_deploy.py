#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""OFDium 版本与部署打包契约测试（D-44、D-55）。

覆盖：
- 公开头数值宏、VERSION_STRING 与包名/安装头文件版本一致；
- 打包脚本实跑：经 cmake --install 生成布局，zip 内容与独立安装一致；
- 存在同名 stage/zip 时明确拒绝覆盖，保留哨兵与已有文件，不做递归删除；
- 错误版本、Debug /MDd 配置被拒绝；
- 输出真实运行依赖（含 VC++ 运行库与 MuPDF 静态链接说明）。

所有产物只写入 --work-dir 下的独立新子目录，不触碰 out/、install/、poc/ 或仓库其他位置。
"""
from __future__ import annotations

import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent


class DeployTestError(AssertionError):
    pass


def need(cond: bool, message: str) -> None:
    if not cond:
        raise DeployTestError(message)


def need_eq(actual, expected, message: str) -> None:
    if actual != expected:
        raise DeployTestError(f"{message}: expected {expected!r}, got {actual!r}")


def public_header_version(root: Path) -> tuple[str, int, int, int]:
    header = (root / "include" / "ofdium" / "ofdium.h").read_text(encoding="utf-8")
    parts: list[int] = []
    for part in ("MAJOR", "MINOR", "PATCH"):
        m = re.search(rf"#define\s+OFDIUM_VERSION_{part}\s+(\d+)u?", header)
        need(m is not None, f"OFDIUM_VERSION_{part} macro not found")
        parts.append(int(m.group(1)))
    ver_m = re.search(r'#define\s+OFDIUM_VERSION_STRING\s+"([^"]+)"', header)
    need(ver_m is not None, "OFDIUM_VERSION_STRING macro not found")
    derived = ".".join(str(p) for p in parts)
    need_eq(ver_m.group(1), derived, "OFDIUM_VERSION_STRING must match numeric macros")
    return derived, parts[0], parts[1], parts[2]


def find_cmake(build_dir: Path) -> str:
    cache = build_dir / "CMakeCache.txt"
    if cache.is_file():
        text = cache.read_text(encoding="utf-8", errors="replace")
        m = re.search(r"^CMAKE_COMMAND:INTERNAL=(.+)$", text, re.MULTILINE)
        if m:
            candidate = Path(m.group(1).strip())
            if candidate.is_file():
                return str(candidate)
    found = shutil.which("cmake")
    need(found is not None, "cmake executable not found for deploy verification")
    return found


def find_powershell() -> str:
    found = shutil.which("powershell.exe") or shutil.which("powershell")
    if found:
        return found
    system_root = os.environ.get("SystemRoot")
    if system_root:
        candidate = Path(system_root) / "System32" / "WindowsPowerShell" / "v1.0" / "powershell.exe"
        if candidate.is_file():
            return str(candidate)
    raise DeployTestError("Windows PowerShell 5.1 executable not found")


def run_package(ps: str, script: Path, args: list[str], timeout: int = 300) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run(
        [ps, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(script), *args],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )
    return proc


def combined(proc: subprocess.CompletedProcess[str]) -> str:
    return (proc.stdout or "") + "\n" + (proc.stderr or "")


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def tree_digest(root: Path) -> dict[str, tuple[int, str]]:
    result: dict[str, tuple[int, str]] = {}
    for p in sorted(root.rglob("*")):
        if p.is_file():
            rel = p.relative_to(root).as_posix()
            result[rel] = (p.stat().st_size, sha256_file(p))
    return result


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="OFDium 部署打包一致性测试")
    parser.add_argument("--root", required=True)
    parser.add_argument("--build-dir", required=True)
    parser.add_argument("--config", required=True)
    parser.add_argument("--work-dir", required=True)
    args = parser.parse_args(argv)

    root = Path(args.root).resolve()
    build_dir = Path(args.build_dir).resolve()
    work_dir = Path(args.work_dir)
    work_dir.mkdir(parents=True, exist_ok=True)
    run_dir = Path(tempfile.mkdtemp(prefix="run_", dir=str(work_dir)))

    config = args.config
    need(config.lower() in {"release", "relwithdebinfo", "minsizerel"},
         f"deploy test only applies to /MD release-family configs, got {config}")

    version, major, minor, patch = public_header_version(root)
    need_eq((major, minor, patch), (1, 0, 0), "D-55/D-59 version macros must align with Git tag v1.0.0")
    need_eq(version, "1.0.0", "D-55/D-59 version string")

    script = root / "tools" / "package_deliverable.ps1"
    need(script.is_file(), f"packaging script missing: {script}")
    ps = find_powershell()
    cmake = find_cmake(build_dir)
    stage_name = f"OFDium-{version}-win-x64"

    # 1) 已有同名 stage 必须拒绝覆盖，且保留哨兵；zip 也不得生成。
    protect_stage_root = run_dir / "protect_stage"
    existing_stage = protect_stage_root / stage_name
    existing_stage.mkdir(parents=True)
    (existing_stage / "unrelated.txt").write_text("sentinel-stage", encoding="utf-8")
    sibling = protect_stage_root / "keep" / "sentinel.txt"
    sibling.parent.mkdir()
    sibling.write_text("sentinel-sibling", encoding="utf-8")
    proc = run_package(ps, script, ["-Configuration", config, "-BuildDir", str(build_dir),
                                    "-OutRoot", str(protect_stage_root)])
    need(proc.returncode != 0, f"existing stage must be refused: {combined(proc)}")
    need("Refusing to overwrite existing deliverable directory" in combined(proc),
         f"missing explicit refusal message: {combined(proc)}")
    need_eq((existing_stage / "unrelated.txt").read_text(encoding="utf-8"), "sentinel-stage",
            "existing stage sentinel must be preserved")
    need_eq(sibling.read_text(encoding="utf-8"), "sentinel-sibling", "sibling sentinel must be preserved")
    need(not (protect_stage_root / f"{stage_name}.zip").exists(), "refusal must not create archive")

    # 2) 已有同名 zip 必须拒绝覆盖，且保留原 zip 字节。
    protect_zip_root = run_dir / "protect_zip"
    protect_zip_root.mkdir()
    existing_zip = protect_zip_root / f"{stage_name}.zip"
    existing_zip.write_bytes(b"sentinel-zip-bytes")
    zip_sibling = protect_zip_root / "keep" / "sentinel.txt"
    zip_sibling.parent.mkdir()
    zip_sibling.write_text("sentinel-sibling", encoding="utf-8")
    proc = run_package(ps, script, ["-Configuration", config, "-BuildDir", str(build_dir),
                                    "-OutRoot", str(protect_zip_root)])
    need(proc.returncode != 0, f"existing archive must be refused: {combined(proc)}")
    need("Refusing to overwrite existing archive" in combined(proc),
         f"missing archive refusal message: {combined(proc)}")
    need_eq(existing_zip.read_bytes(), b"sentinel-zip-bytes", "existing archive bytes must be preserved")
    need_eq(zip_sibling.read_text(encoding="utf-8"), "sentinel-sibling", "sibling sentinel must be preserved")
    need(not (protect_zip_root / stage_name).exists(), "refusal must not create stage directory")

    # 3) 错误版本与 Debug /MDd 配置必须失败，且不产生交付物。
    bad_version_root = run_dir / "bad_version"
    proc = run_package(ps, script, ["-Configuration", config, "-Version", "9.9.9",
                                    "-BuildDir", str(build_dir), "-OutRoot", str(bad_version_root)])
    need(proc.returncode != 0, f"mismatched -Version must fail: {combined(proc)}")
    need("does not match public header version" in combined(proc),
         f"missing version mismatch message: {combined(proc)}")
    need(not bad_version_root.exists(), "version mismatch must not create OutRoot")

    debug_root = run_dir / "debug_refused"
    proc = run_package(ps, script, ["-Configuration", "Debug", "-BuildDir", str(build_dir),
                                    "-OutRoot", str(debug_root)])
    need(proc.returncode != 0, f"Debug /MDd packaging must be refused: {combined(proc)}")
    need("Refusing to package Debug configuration" in combined(proc),
         f"missing Debug refusal message: {combined(proc)}")
    need(not debug_root.exists(), "Debug refusal must not create OutRoot")

    # 4) 正常打包到全新 OutRoot，保留无关哨兵，并检查布局、版本、真实依赖输出与 zip。
    out_ok = run_dir / "out_ok"
    out_sibling = out_ok / "keep" / "sentinel.txt"
    out_sibling.parent.mkdir(parents=True)
    out_sibling.write_text("sentinel-sibling", encoding="utf-8")
    proc = run_package(ps, script, ["-Configuration", config, "-BuildDir", str(build_dir),
                                    "-OutRoot", str(out_ok)])
    need_eq(proc.returncode, 0, f"packaging failed: {combined(proc)}")
    out_text = combined(proc)
    need("runtime dependencies:" in out_text, f"dependency summary missing: {out_text}")
    need("MuPDF 1.28.7" in out_text and "statically linked" in out_text,
         f"MuPDF static-link statement missing: {out_text}")
    need("required VC++ x64 runtime" in out_text, f"VC++ runtime summary missing: {out_text}")
    lower_out = out_text.lower()
    need("msvcp140.dll" in lower_out and "vcruntime140.dll" in lower_out,
         f"actual VC++ runtime dependencies not reported: {out_text}")
    need("No MuPDF DLL dependency" in out_text, f"MuPDF runtime note missing: {out_text}")
    need_eq(out_sibling.read_text(encoding="utf-8"), "sentinel-sibling", "unrelated sentinel must be preserved")

    stage = out_ok / stage_name
    zip_path = out_ok / f"{stage_name}.zip"
    need(stage.is_dir(), f"stage directory missing: {stage}")
    need(zip_path.is_file(), f"archive missing: {zip_path}")
    need_eq(sorted(p.name for p in (stage / "bin").iterdir()),
            ["OFDium.dll", "ofdium-cli.exe"],
            "bin must contain only OFDium.dll and ofdium-cli.exe (no CRT/MuPDF redistribution)")
    for rel in ("bin/OFDium.dll", "bin/ofdium-cli.exe", "lib/OFDium.lib",
                "include/ofdium/ofdium.h", "share/doc/ofdium/README.md",
                "share/doc/ofdium/third-party-notices.md", "share/doc/ofdium/zlib-LICENSE.txt"):
        need((stage / rel).is_file(), f"stage layout missing {rel}")
    staged_version, _, _, _ = public_header_version(stage)
    need_eq(staged_version, version, "installed header version must match public header")
    for p in stage.rglob("*"):
        if p.is_file():
            need(p.name.lower() not in {"msvcp140.dll", "vcruntime140.dll", "vcruntime140_1.dll", "ucrtbase.dll"},
                 f"runtime DLL must not be redistributed: {p}")
            need("mupdf" not in p.name.lower() or p.suffix.lower() != ".dll",
                 f"MuPDF DLL must not be redistributed: {p}")

    # 5) zip 根目录与内容必须与 stage 完全一致，且无绝对/越界路径与重复条目。
    stage_files = {f"{stage_name}/{p.relative_to(stage).as_posix()}": p
                   for p in stage.rglob("*") if p.is_file()}
    with zipfile.ZipFile(zip_path) as zf:
        infos = [i for i in zf.infolist() if not i.is_dir()]
        names = [i.filename for i in infos]
        need_eq(len(names), len(set(names)), "zip must not contain duplicate entries")
        need_eq(set(names), set(stage_files), "zip entries must match stage layout")
        for info in infos:
            need(info.filename.startswith(stage_name + "/"), f"zip root mismatch: {info.filename}")
            need(".." not in Path(info.filename).parts and not Path(info.filename).is_absolute(),
                 f"unsafe zip entry path: {info.filename}")
            rel = info.filename[len(stage_name) + 1:]
            data = zf.read(info)
            need_eq(len(data), (stage / rel).stat().st_size, f"zip size mismatch: {rel}")
            need_eq(hashlib.sha256(data).hexdigest(), sha256_file(stage / rel), f"zip content mismatch: {rel}")

    # 6) 独立 cmake --install 布局必须与打包 stage 文件集合及逐文件哈希一致。
    install_dir = run_dir / "install_cmp"
    proc_install = subprocess.run(
        [cmake, "--install", str(build_dir), "--config", config, "--prefix", str(install_dir)],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=300,
    )
    need_eq(proc_install.returncode, 0,
            f"independent cmake --install failed: {proc_install.stdout}\n{proc_install.stderr}")
    need_eq(tree_digest(stage), tree_digest(install_dir),
            "package stage must match cmake --install layout and bytes")

    # 7) 成功后再次运行同一 OutRoot 仍必须拒绝覆盖，已有 stage/zip 保持不变。
    zip_hash_before = sha256_file(zip_path)
    stage_hash_before = tree_digest(stage)
    proc = run_package(ps, script, ["-Configuration", config, "-BuildDir", str(build_dir),
                                    "-OutRoot", str(out_ok)])
    need(proc.returncode != 0, f"re-run on same OutRoot must refuse overwrite: {combined(proc)}")
    need("Refusing to overwrite existing deliverable directory" in combined(proc),
         f"missing overwrite refusal: {combined(proc)}")
    need_eq(tree_digest(stage), stage_hash_before, "existing stage must remain unchanged")
    need_eq(sha256_file(zip_path), zip_hash_before, "existing archive must remain unchanged")
    need_eq(out_sibling.read_text(encoding="utf-8"), "sentinel-sibling", "sentinel must remain unchanged")

    print(f"deploy test passed: version={version} stage={stage.name} files={len(stage_files)}")
    print(f"artifacts kept under: {run_dir}")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main(sys.argv[1:]))
    except DeployTestError as exc:
        print(f"FAIL: {exc}", file=sys.stderr)
        raise SystemExit(1)
