# 10 性能优化对比报告（P5 baseline → 阶段 A → 阶段 B）

> 日期：2027-01-01  
> 对比对象：`p5-baseline`（Git 标签）、阶段 A（文档级字体缓存，提交 `2936553`）、阶段 B（页面级流式管线 + 流式 ZIP，D-46/D-47）  
> 测量环境：本机 Windows x64 Release 构建；同一 CLI 参数；wall-clock 时间，峰值内存按进程树 RSS 每 30ms 采样。

## 1. 优化摘要

| 阶段 | 核心改动 |
|---|---|
| P5 baseline | 所有页面 `PageIR` 常驻内存，收尾统一 `build_ofd` 构造整包 ZIP；每页重复读取/复制嵌入字体，每页重新提取替换字体 |
| 阶段 A（D-45） | 文档级字体程序缓存（按 PDF 对象号只读一次，`shared_ptr` 跨页共享）；替换字体 Noto Serif / Source Han Serif SC 每文档只提取一次并复用 `fz_font`；容器预分配 |
| 阶段 B（D-46） | 页面级流式管线：`StreamWriter` + `BuildSink` + `AtomicFileWriter`，单页处理完立即写临时 spool 并释放 IR；图片首次出现即写出资源（只保留哈希元数据）；字体收尾统一子集化；最终按旧版 ZIP 顺序拷贝 spool 到原子输出并提交。同时修复 D-47 字体别名歧义与缺失 cmap 的 CGTransform |

## 2. 计时与内存对比

说明：单次 wall-clock 时间受机器负载与杀毒扫描影响存在波动；内存/输出字节为确定性指标。下表数据为同一脚本 `out/bench_compare.py` 一次完整测量（结果 JSON：`out/phaseB/comparison_results.json`）。

| 用例 | 版本 | 耗时 (s) | 峰值 RSS (MB) | 输出字节 | SHA-256 前 12 位 |
|---|---|---:|---:|---:|---|
| `bench_sys_200.pdf`（200 页系统字体文字） | baseline_p5 | 0.78 | 32.0 | 199,909 | `9787c75b62b9` |
| | phaseA | 0.72 | 26.5 | 199,909 | `9787c75b62b9` |
| | phaseB | **0.40** | **9.4** | 199,909 | `9787c75b62b9` |
| `bench_embedded_100.pdf`（100 页嵌入 NotoSans OTF） | baseline_p5 | 0.45 | 43.8 | 186,095 | `efcc97bfea80` |
| | phaseA | 0.28 | 20.0 | 186,095 | `efcc97bfea80` |
| | phaseB | **0.25** | **9.5** | 186,095 | `efcc97bfea80` |
| `bench_emoji_100.pdf`（100 页嵌入 TrueType） | baseline_p5 | 0.66 | 48.6 | 70,067 | `46b62a15a991` |
| | phaseA | 0.39 | 8.7 | 70,067 | `46b62a15a991` |
| | phaseB | **0.35** | **8.4** | 70,067 | `46b62a15a991` |
| `bench_cjk_sub_20.pdf`（20 页 `PREFER_TEXT` Source Han） | baseline_p5 | 8.69 | 498.5 | 6,681,345 | `5076d0b50854` |
| | phaseA | 5.19 | 96.3 | 6,681,345 | `5076d0b50854` |
| | phaseB | **3.78** | **71.7** | 6,681,345 | `5076d0b50854` |
| `structure.pdf`（2 页，元数据/书签/链接） | baseline_p5 | 0.09 | 1.9 | 3,622 | `8be6b57a1f94` |
| | phaseA | 0.10 | 7.5 | 3,622 | `8be6b57a1f94` |
| | phaseB | 0.10 | 7.5 | 3,622 | `8be6b57a1f94` |
| `corpus/5M.pdf`（943 页嵌入字体文字） | baseline_p5 | 156.85 | 618.8 | 7,413,589 | `a57c42d4ae29` |
| | phaseA | 147.42 | 245.4 | 7,413,589 | `a57c42d4ae29` |
| | phaseB | **12.48** | **31.0** | 7,565,479 | `dc79e3920238` |

补充大文档验证（仅阶段 B 完成，基线/阶段 A 此前在该 2143 页样本上超出批处理时限）：

- `corpus/30M.pdf`（2143 页）：阶段 B **31.04 s / 47.8 MB**，输出 16,850,381 B，全部 2143 页矢量、无回退、A=2143；zc310 strict **valid（errors=0, warnings=0, files=2150）**。

## 3. 关键结论

1. **多页文字内存问题已解决**：阶段 B 峰值 RSS 与页数基本解耦（`5M` 943 页 31 MB，`30M` 2143 页 47.8 MB）；阶段 A 仍保留全部页 IR（245 MB）。
2. **大文档吞吐大幅提升**：`5M.pdf` 147 s → 12.5 s；`30M.pdf` 可在 31 s 内完成全量转换并通过严格校验。
3. **输出兼容性**：
   - `bench_sys_200`、`bench_embedded_100`、`bench_emoji_100`、`bench_cjk_sub_20`、`structure` 三版本输出 SHA-256 完全一致。
   - 固定样本 31 份（30 非加密）全量度量 30/30 通过，30 份非加密固定样本输出与 P5 基线字节一致；18 XSD valid、zc310 strict valid、OFDRW/zc310 视觉指标不变。
   - `5M.pdf` 输出字节变化来自 D-47 修复：旧版同名嵌入/系统字体别名冲突会把部分文字错配到仅含少量字形的嵌入子集字体；新版按字体程序字节判定真实字体并在缺少 Unicode cmap 时写 `CGTransform` 指定 GID，严格校验有效。
4. **替换字体与嵌入字体缓存收益**：`PREFER_TEXT` CJK 20 页峰值 498.5 MB → 71.7 MB；100 页嵌入字体峰值 43.8 MB → 9.5 MB；阶段 A 起生效并延续到阶段 B。
5. **回归测试**：Release 与 Debug `ctest` 均 5/5 通过（unit / abi / robustness / c_consumer / xsd）；`ofdium.robustness` 验证流式写入失败/取消时临时文件清理与无半成品输出。

## 4. 产物与复现

- 基线二进制：`out/baseline_p5/bin/ofdium-cli.exe`（Git 标签 `p5-baseline`）
- 阶段 A 二进制：`out/phaseA/bin/ofdium-cli.exe`
- 阶段 B 安装产物：`install/`（`bin/OFDium.dll`、`bin/ofdium-cli.exe`、`lib/OFDium.lib`、`include/ofdium/ofdium.h`、`share/doc/ofdium/`）
- 基准 PDF 与结果：`out/bench/`、`out/phaseB/comparison_results.json`、`out/phaseB/comparison_report.md`
- 最终度量摘要：`out/metrics_phaseB/summary.json`、`out/metrics_phaseB/summary.csv`
- 复现脚本：`out/bench_compare.py`（重新运行同机对比；基线/阶段 A 5M 耗时较长）

## 5. 安全治理 P2 同机对照（2027-01-01）

对照 `93a7321` 留存的 P1 Release 与 P2 工作区 Release。使用 `tools/bench_p2.py --cli <CLI> --out <build/下新目录>`，预热后每项单次启动；墙钟从启动到退出，不含生成和校验。峰值为 Win32 `PeakWorkingSetSize`（MiB），不是私有字节或净泄漏量。下表取停止构建和长测后连续运行的 `build/p2-perf-p1-repeat`、`build/p2-perf-final-repeat` 的 `bench.json`，四组输入 SHA-256 相同，两版均 4/4 通过。

| 输入 | P1 → P2 墙钟（秒） | P1 → P2 峰值（MiB） | P1 → P2 输出（字节） |
|---|---:|---:|---:|
| 5M，943 页 | 6.409229 → 6.145181 | 32.031 → 32.160 | 7664528 → 7664529 |
| 30M，2143 页 | 14.876379 → 14.841541 | 48.738 → 48.793 | 17076278 → 17076278 |
| 192 层裁剪 | 0.058097 → 0.027063 | 51.035 → 7.469 | 1673 → 1674 |
| 60000 路径后 BLEND_MODE 回退 | 0.197461 → 0.211391 | 40.938 → 35.684 | 18956 → 18959 |

裁剪与回退峰值分别下降约 85.4% 和 12.8%；回退墙钟增加约 14 ms。两份长文档均全矢量、无回退，峰值略升，不据此宣称整体提速或普遍节省内存。保留单页 IR 与磁盘 spool。逐项核对解压内容，四组均仅 `OFD.xml` 的哈希不同，页面及资源内容相同。

首轮记录也保留在 `build/p2-perf-p1` 和 `build/p2-perf-final`。按表中顺序，P1 秒/MiB 为 11.494720/31.688、28.374245/48.348、0.389180/51.000、1.044341/40.922；P2 为 6.584782/31.719、14.873106/49.109、0.037143/7.477、0.202557/35.664。首轮非连续采集，墙钟波动明显，不能用跨时段差异推算优化倍数。
