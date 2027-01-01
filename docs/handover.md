# OFDium 交接文档（P0–P6 / 性能阶段 A/B）

> 更新日期：2027-01-01  
> 仓库：`E:\OFDium`（远端 `https://github.com/Alex013/OFDium.git`）  
> 当前分支：`main`（与 `origin/main` 同步；`develop` 本地/远端与 `main` 同在 `759d240`）  
> 当前标签：`v0.2.1`（指向 `759d240`，已推送）、`p5-baseline`（指向 `7cb2ce0`，阶段 A/B 对比基线）  
> 主工具链：VS2022 / MSVC x64（Release `/MD`、Debug `/MDd`，`/W4 /WX`，C++20）  
> 交付安装：`E:\OFDium\install\`（Phase B 产物，无 zip 包）  
> 说明：本文件是给后续新会话的直接接手材料；长期设计约定仍以 `docs/decisions.md`（D-01～D-48）与 `docs/04`/`docs/05` 为准。

---

## 1. 目标与当前状态

- 开发 Windows x64 C++ DLL **`OFDium.dll`**，将 PDF 转换为符合 **GB/T 33190-2016** 的 OFD（`DocType="OFD"`、`Version="1.0"`）。
- 使用 **MuPDF 1.28.7 商业 SDK**（out-of-tree 自定义 `fz_device` 捕获绘制事件，不修改 MuPDF 源码、不引入 vcpkg）。
- 视觉一致优先，其次文本语义/可检索性，最后纯矢量和体积；无法原生表达或风险过高时显式整页回退并写原因码，禁止静默降级。
- 只做文件接口的纯 C ABI v1（6 个导出函数），公开头文件 `include/ofdium/ofdium.h`；报告自动写到 `<ofd_path>.report.json`。
- **当前进度**：P0～P5 与性能优化阶段 A/B 全部完成；固定样本 31 份（30 非加密 + 1 加密）全量度量 **30/30 通过**，D 级清零；Release/Debug `ctest` 均 **5/5 通过**；`30M.pdf`（2143 页）已可完整转换并通过 zc310 strict 校验。

---

## 2. 约束与偏好

### 2.1 项目硬约束（不可悄悄改变）

- 文档与面向用户的回复用中文；代码标识符、文件名、命令、API 名称保持英文。
- 文本文件 UTF-8（无 BOM）、LF 换行、末尾保留换行；修改含中文文件使用 `edit`/`write` 工具，避免 PowerShell 管道向 Python 标准输入传中文。
- 视觉一致 > 文本语义 > 纯矢量与文件体积（D-02）。
- 所有回退必须显式：原因码 + 告警/报告；禁止静默降级（D-03、D-07）。
- `engine` 模块是唯一允许包含 MuPDF 头文件的模块；`model`/`ofd_writer`/`report` 不依赖 MuPDF；IR 不依赖 MuPDF/OFD XML 结构。
- 对外 ABI 为纯 C、UTF-8 字符串（路径/口令除外）、结构体首字段 `struct_size`；不得跨 ABI 暴露 C++ 类型或异常。
- 公开头文件只导出 6 个函数：`ofdium_abi_version`、`ofdium_callbacks_init`、`ofdium_convert_file`、`ofdium_options_init`、`ofdium_error_string`、`ofdium_version_string`。
- ABI 经 D-36 修订：`ofdium_options` 56 字节、移除 `report_path`、报告自动写 `<ofd_path>.report.json`、`password` 为 CP_ACP 窄字符。
- 默认及交付编译器保持 VS2022 / MSVC x64；clang-cl 仅为可选辅助验证。
- 用户已取消（D-37）：语料库扩充到 100–200 份与 manifest、数科/福昕/WPS 商业阅读器抽检矩阵。
- 用户偏好：先完成全部功能，后期再微调阈值、体积、兼容性；性能优化先方案后实施并保留对比版本。

### 2.2 本机环境与外部工具路径（已在新机器准备）

- 仓库根：`E:\OFDium`
- MuPDF 1.28.7 SDK：`third_party/mupdf/`（`include/`、`lib/release/`、`lib/debug/`；已在 `.gitignore` 忽略，不入库）。`CMakeLists.txt` 支持默认查找 `third_party/mupdf`，并兼容 `<root>/release/` 或 `<root>/lib/release/` 两种库布局。
- CMake：`D:\Program Files\Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe`（未加入全局 PATH 时使用完整路径）。
- VS2022：`D:\Program Files\Microsoft Visual Studio\2022\Community`；MSVC 14.44。
- Python 3.14.9：`E:\Tools\python\python.exe`（已装 `lxml 6.2.1`、`pymupdf`、`fonttools`、`pypdf`；用户 PATH 已含 `E:\Tools\python`，但某些已有会话需显式设置 `PATH`）。
- JDK 21.0.13.1：`E:\Tools\jdk-21`；OFDRW 2.5.5：`E:\Tools\ofdrw-2.5.5\lib`（40 个 jar）。
- zc310 0.3.2：`E:\Tools\ofd-zc310-0.3.2\ofd-validator-windows-amd64\ofd-validator\ofd-validator.exe` 与 `ofd-converter-windows-amd64\ofd-converter\ofd-converter.exe`。
- p0_probe：`poc/build/Release/p0_probe.exe`（用 Release MuPDF 构建；poc 工程固定 `/MD`，debug MuPDF 库不能用于 p0_probe Release 链接）。
- 本地语料：`corpus/`（159 份 PDF）；固定样本：`tests/data/`（31 份 PDF，含 `encrypted_rc4.pdf`、P4/P5 新增夹具）。
- 度量/对比输出：`out/`（已忽略）；最终交付安装：`install/`。
- 构建目录：`build/release`、`build/debug`（均忽略）。

### 2.3 常用命令

```powershell
$cmake = 'D:\Program Files\Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
$ctest = 'D:\Program Files\Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\ctest.exe'

# 配置/构建/测试（MuPDF 已位于 third_party/mupdf 时可不传 OFDIUM_MUPDF_ROOT）
& $cmake --preset release
& $cmake --build --preset release -- /m:4
& $cmake -E env "PATH=E:\Tools\python;$env:Path" $ctest --test-dir build\release -C Release --output-on-failure

& $cmake --preset debug
& $cmake --build --preset debug -- /m:4
& $cmake -E env "PATH=E:\Tools\python;$env:Path" $ctest --test-dir build\debug -C Debug --output-on-failure

# 全量固定样本度量（30 非加密样本）
$env:Path = "E:\Tools\python;$env:Path"
python tools\ofdium_metrics.py --out out\metrics_check

# 安装交付产物（DLL/lib/CLI/header/文档；不再生成 zip）
& $cmake --install build\release --config Release --prefix E:\OFDium\install
```

---

## 3. 接手以来完成的工作

### 3.1 P3 收尾（D-39，提交 `b231694`）

- **保留 GID 的字体子集化**（默认开启）：
  - TrueType：保留 numGlyphs/loca 槽位与 GID、cmap，清空未用 glyf；复合字形依赖递归保留；
  - OpenType/CFF：自研 CFF 子集器重建 CharStrings（未用写 `endchar`），保留 GID/Charset/FDSelect/FDArray/Private；CID-keyed CFF 暂保留 local subrs；
  - 同一字体按内容哈希跨页只子集一次；失败保留整字体并在报告写 `subset:false`；
  - 体积：`embedded_font.pdf` 295 KB→10 KB；`cff_opentype.pdf` 188 KB→94 KB；`PREFER_TEXT` CJK 18.2 MB→6.7 MB。
- **CGTransform 连字**：IR 增加 `TextCluster` 字形簇；多字符→单字形连字写 `CGTransform/CodeCount/Glyphs`；`DeltaX/DeltaY` 改按绘制字形序列计算；非内嵌字体连字轮廓化。
- 新增单测/ABI 回归：`CGTransform` XML、`DeltaX`、子集化后体积/报告 `subset:true`。

### 3.2 P4 高级图形与回退判定（D-40～D-43）

- **透明组展平（D-40）**：normal 混合、组 alpha=1、非挖空的透明组（含隔离组、仅声明混合色彩空间的组）直接展平；非 Normal 混合/alpha<1/挖空组仍显式回退 `BLEND_MODE`/`GROUP_TRANSPARENCY`。
- **镜像文字（D-40）**：用 `TextObject CTM`（负的局部 y 方向）+ 局部 `DeltaX/DeltaY` 表达；不再回退 `MIRRORED_TEXT`。
- **径向渐变完整参数（D-41）**：对任意仿射 CTM 计算奇异值/主奇异向量，写 `RadialShd Eccentricity/Angle` 及椭圆长半轴缩放；函数/网格着色保留显式回退 `MESH_SHADING`。新增夹具 `radial_shading_eccentric.pdf`：zc310 与 PDF 差异 0.48%，OFDRW 2.5.5 忽略椭圆参数属渲染器局限（D-22）。
- **图像编码长尾（D-42）**：只直通 RGB/灰度 JPEG；CMYK/ICC/Indexed/CCITT/JBIG2/JPX 经 MuPDF 解码后显式转 RGB PNG，记 `IMAGE_REENCODED`/`COLOR_CONVERTED`，失败显式 `IMAGE_DECODE_FALLBACK`。新增夹具 `cmyk_jpeg.pdf`。
- **预算策略（D-43）**：`max_ops_per_page` 改为捕获阶段提前生效（`PageIR.op_limit` → `budget_exceeded`，达到上限停止追加并跳过后续绘制回调）；AUTO 整页回退 `PAGE_BUDGET_EXCEEDED`，VECTOR_ONLY 返回 `BUDGET_EXCEEDED`；保留 `max_raster_pixels` 自动降 DPI + `RASTER_DPI_CLAMPED`。
- 回退原因码表与 `docs/04` 7.2 对齐，补齐 `SHADING`、`TYPE3_FONT`、`PDF_REPAIRED`、`MUPDF_WARNING` 等。
- 本地语料 159 份向量模式扫描：回退页比例 3.62%→**0.87%**。

### 3.3 P5 结构与交付打磨（D-44，提交 `7cb2ce0` / `5a4b3fe`）

- **元数据/书签/链接注释**：
  - PDF 元数据 Title/Author/Subject/Keywords/CreationDate/ModDate → `OFD.xml/DocInfo`（日期 `YYYY-MM-DD`）；
  - PDF 大纲 → `Document.xml/Outlines`（嵌套 `OutlineElem` + `Goto/Dest` 或 URI）；
  - 链接注释 → `Doc_0/Annotations.xml` + `Doc_0/Annotations/Page_N.xml`（`Annot Type=Link` + 透明 `PathObject` 的 `Actions`）；
  - 页范围裁剪时内部跳转按输出页重映射/过滤；新增夹具 `structure.pdf`。
- **版本资源与安装**：`src/ofdium.rc`（0.1.0.0）；CMake `install` 安装布局；`tools/package_deliverable.ps1` 为可选打包脚本（最终阶段 B 按要求不再打 zip，直接 `cmake --install ... --prefix install`）。
- **健壮性测试**：新增 CTest `ofdium.robustness`（`tests/test_robustness.cpp`）：空文件、纯文本、截断 PDF、声明超大流长度、120 组确定性字节损坏输入；不崩溃、返回错误码、不留下半成品。
- **文档**：新增 `docs/08-integration-guide.md`、`docs/09-limitations-and-known-issues.md`；更新 README 文档索引。
- **最终验收（P5）**：固定样本 31 份（30 非加密）全量度量 30/30 通过，18 XSD valid、zc310 strict valid；结构等级 A=21、B=6、C=5、D=0；Release/Debug `ctest` 5/5。

### 3.4 性能优化阶段 A（D-45，提交 `2936553`）

- `engine::Document` 持有文档级 `CaptureCache`：
  - PDF 字体程序按对象号（`pdf_to_num`）只读取/解析一次，`EmbeddedFont` 用 `shared_ptr` 跨页共享；
  - 内置替换字体（Noto Serif / Source Han Serif SC）每文档只提取一次并复用 `fz_font`；
  - 预分配 TextOp glyph/cluster 容器。
- 基准（保留 `p5-baseline` 对比）：`emoji_100` 0.64s/48.6MB→0.20s/8.4MB；`embedded_100` 0.44s/44.2MB→0.27s/17.5MB；`cjk_sub_20` 3.05s/502.9MB→1.81s/97.6MB；`5M.pdf` 943 页 93.7s/619.2MB→62.8s/245.2MB。

### 3.5 性能优化阶段 B（D-46/D-47，提交 `0e0fbf3`）

- **流式写出**：
  - 新增 `platform::AtomicFileWriter`（增量写临时文件 + 原子替换 + abort 清理）；
  - `ofd_writer` 新增 `StreamWriter`/`BuildSink`：`add_page` 即时生成页面 XML 并写入临时 spool（磁盘），图片资源首次出现即写出且只保留哈希元数据，字体在收尾统一子集化写入，`finish` 按旧版 ZIP 顺序写最终 ZIP 并原子提交；
  - `pipeline` 逐页捕获→写出→释放 `PageIR`，不再保留全部页面 IR；
  - 字体子集化通过注入回调调用 `engine::subset_font_program`，保持模块边界。
- **字体别名歧义修复（D-47）**：同名嵌入/系统字体按变体（`\x01E` / `\x01S`）分键，并用 `fz_font->buffer` 字节（含 OTF 的 CFF 子表）与嵌入程序比对判定真实字体；嵌入字体 cmap 与源 GID 不一致时强制写 1:1 `CGTransform` 指定 GID。
- **结果**：`5M.pdf` 943 页 147s/245MB→**12.5s/31MB**；`30M.pdf` 2143 页 **31.0s/47.8MB** 且 zc310 strict valid；固定样本 30/30 输出与 P5 基线字节一致；完整对比报告见 `docs/10-performance-comparison-report.md`。
- **MuPDF 警告接管（D-48，提交 `759d240`）**：`engine::Document` 注册 warning/error 回调，打开阶段的修复消息不再打印 stderr，写入报告 `PDF_REPAIRED` / `MUPDF_WARNING`（如损坏 xref 的 `30M.pdf`）。

### 3.6 目录整理与最终安装

- `out/` 已清理临时探测脚本/日志/中间 OFD 与逐用例渲染产物，保留：
  - `out/baseline_p5/bin/`、`out/phaseA/bin/`（性能对比基线/阶段 A 二进制）；
  - `out/bench/`（基准 PDF 与结果 JSON）、`out/phaseB/`（对比报告/结果、30M 验证结果）、`out/metrics_phaseB/summary.json|csv`、`out/bench_compare.py`。
- 最终 Phase B 产物通过 `cmake --install build\release --config Release --prefix E:\OFDium\install` 安装到根目录 `install/`（无 zip）。

---

## 4. 当前状态与验证结果

- **分支/标签**：
  - `main` / `origin/main`：`759d240`（含 `v0.2.1` 标签，已推送）；
  - `develop` / `origin/develop`：`759d240`；
  - `p5-baseline`：`7cb2ce0`。
- **测试**：
  - MSVC Release：`ctest --test-dir build\release -C Release` **5/5**（unit / abi / robustness / c_consumer / xsd）；
  - MSVC Debug：同样 **5/5**；
  - 固定样本度量：`out/metrics_phaseB/summary.json` **30/30** 通过（31 份固定样本中 1 份加密不参与默认脚本）。
- **已实现能力**：P0～P5 全部（路径/文字/图片/裁剪/渐变/SMask/字体嵌入与子集化/替换/轮廓化/竖排/旋转/镜像/元数据/书签/链接/报告/版本资源/健壮性测试） + 阶段 A 字体缓存 + 阶段 B 流式写出。
- **显式回退保留**（原因码 + 书面结论）：`BLEND_MODE`、alpha<1/挖空组 `GROUP_TRANSPARENCY`、`PATTERN`、`SOFT_MASK`、`STROKE_CLIP`、`COMPLEX_CLIP`、`TYPE3_FONT`、`MESH_SHADING`、`SHADING`（退化）、`IMAGE_DECODE_FALLBACK`、`PAGE_BUDGET_EXCEEDED` 等。
- **性能基线**（详见 `docs/10-performance-comparison-report.md`）：
  - `bench_sys_200` 200 页：0.40 s / 9.4 MB；
  - `bench_embedded_100` 100 页：0.25 s / 9.5 MB；
  - `bench_cjk_sub_20` 20 页 `PREFER_TEXT`：3.78 s / 71.7 MB；
  - `5M.pdf` 943 页：12.48 s / 31.0 MB；
  - `30M.pdf` 2143 页：31.04 s / 47.8 MB（zc310 strict valid，errors=0/warnings=0）。

---

## 5. 已知限制与后续可选项

1. **P3/P4 后置微调**：
   - 文本抽取/位置误差指标尚未纳入自动度量；
   - CID-keyed CFF 的 Private/local subrs 未裁剪（大 CJK 子集仍有约 6–8 MB）。
2. **显式回退项**：Pattern、非图片软蒙版、非 Normal 混合模式、组 alpha<1/挖空组、描边图案/渐变裁剪、网格/函数着色、Type3 无法轮廓；所有回退均带原因码（D-03/D-07）。
3. **性能阶段 C（按需，未实施）**：
   - 流式 DEFLATE 直接写 spool（降低单个大条目压缩内存）；
   - 直接写最终 ZIP 会改变条目顺序/字节一致，不建议无故实施；
   - 多线程页面捕获需 profiling 后评估。
4. **未实现/范围外**：OCR、附件、自定义标引、签章、加密、OCG 图层、表单字段、非链接注释外观；商业阅读器矩阵按 D-37 取消。
5. **渲染器注意**：OFDRW 2.5.5 忽略 `RadialShd Eccentricity/Angle`（D-41/D-22），椭圆渐变请以 zc310 或标准阅读器为准；系统字体引用依赖阅读环境字体。
6. **性能**：未实现并行页处理与图片跨页并行编码；2000+ 页文本已可流式转换（分钟级以内），但大文档仍适合批处理。

---

## 6. 关键文件速查

| 文件 | 说明 |
|---|---|
| `include/ofdium/ofdium.h` | 公开 C ABI v1（6 函数、`struct_size`、options 56 字节、password CP_ACP） |
| `src/abi.cpp` | ABI 校验/初始化/转换入口/报告侧车路径派生 |
| `src/engine.h/.cpp` | 唯一接触 MuPDF 的模块：Document、元数据/书签、MuPDF 消息接管、`subset_font_program`、`CaptureCache` |
| `src/capture_internal.h` | engine 内部共享类型（`CapturedFontInfo`/`Cache`/`SubstituteSlot`） |
| `src/capture.cpp` | 自定义 `fz_device` 捕获、裁剪归一化、字体映射/子集源/替换/轮廓化、图片/SMask/渐变、链接收集 |
| `src/model.h/.cpp` | IR（PageIR/TextOp/TextCluster/LinkAnnot/DocumentExtras/原因码）、字体名规范化 |
| `src/ofd_writer.h/.cpp` | OFD XML/资源池/ID、`StreamWriter`/`BuildSink`/`StreamSink`、流式 ZIP、预检 |
| `src/report.cpp` | 报告 JSON `ofdium.report/1`、A/B/C/D 结构分级 |
| `src/pipeline.h/.cpp` | 页循环、预算/回退、流式写出、字体子集回调、报告组装 |
| `src/platform.h/.cpp` | CP_ACP 转码、路径规范化、哈希、`write_file_atomic`、`AtomicFileWriter` |
| `src/ofdium.rc` | DLL Windows 版本资源 0.1.0.0 |
| `tests/test_unit.cpp` | 单测（字体名、报告、预检、CGTransform、径向/镜像/流式预算等） |
| `tests/test_abi.cpp` | ABI/端到端测试（字体策略/裁剪/渐变/结构/页范围/预算/错误码等） |
| `tests/test_robustness.cpp` | 空/截断/随机损坏/超大流声明健壮性测试（CTest `ofdium.robustness`） |
| `tests/test_xsd.py` | 18 个 XSD 正反例校验（CTest `ofdium.xsd`） |
| `tools/ofdium_cli.cpp` | 调试 CLI（`--mode/--font-policy/--dpi/--format/--quality/--first/--last/--password`） |
| `tools/ofdium_metrics.py` | 固定样本全流程度量（转换 + 18 XSD + zc310 strict + OFDRW/zc310 渲染对比） |
| `tools/ofd_xsd_validate.py` | 18 XSD 直接校验 |
| `tools/package_deliverable.ps1` | 可选 zip 打包脚本（当前最终交付直接 `cmake --install ... --prefix install`） |
| `docs/decisions.md` | 决策记录 D-01～D-48 |
| `docs/04-ofd-writer-design.md` | OFD 映射设计、原因码表 |
| `docs/05-dll-api-design.md` | C ABI v1 与报告契约 |
| `docs/06-test-and-metrics.md` | 测试/度量规划与当前状态 |
| `docs/07-roadmap-and-risks.md` | 阶段计划、风险登记 |
| `docs/08-integration-guide.md` | 集成指南、交付布局、构建/验收 |
| `docs/09-limitations-and-known-issues.md` | 限制清单与已知问题 |
| `docs/10-performance-comparison-report.md` | P5→A→B 性能对比报告 |
| `docs/quality-baseline.md` | 质量/性能基线（P1～P5 + 阶段 A/B） |
| `docs/backlog.md` | 未完成任务清单（P5、P4 已完成；P6 含性能阶段 A/B 已完成项） |
| `install/` | Phase B 最终安装产物（bin/lib/include/share/doc，无 zip） |

---

## 7. 踩坑记录（接手后新增）

- **同名 PDF 字体别名冲突**：`Times New Roman` 等同名简单字体与 Type0 嵌入子集字体共用 BaseFont/family，旧版按 family 别名先到先得会把系统文字错配到仅含少量字形的嵌入子集字体；现按嵌入/系统变体分键并用 `fz_font->buffer` 字节比对，缺 cmap 映射时写 `CGTransform`。30M/5M 样本已回归。
- **MuPDF 修复提示**：损坏 xref（如 `30M.pdf`）会走 fz_throw→repair 路径，旧版打印到 stderr；现由 engine 回调接管并写入报告 `PDF_REPAIRED`，不改变成功语义。
- **PowerShell 与 Python 中文**：仍不要用 here-string 管道向 Python 标准输入写中文；统一用 `edit`/`write` 工具改文档。
- **MuPDF debug 库**：`third_party/mupdf/lib/debug/libmupdf.lib` 为 `/MDd` debug 运行时，`poc/` 工程强制 `/MD` 只能链接 `lib/release`；主工程 debug 预设通过 `OFDIUM_MUPDF_CONFIG=lib/debug` 使用 debug 库成功构建/测试。
- **测试 Python**：CMake 的 `find_program(OFDIUM_PYTHON)` 若在旧 PATH 下可能先找到 WindowsApps 占位 `python.exe`；配置时显式 `-DOFDIUM_PYTHON=E:/Tools/python/python.exe`，运行 ctest 时显式前置 `E:\Tools\python` 到 PATH。
- **大文档度量**：默认 `tools/ofdium_metrics.py` 只跑 30 份非加密固定样本；`30M.pdf` 等大语料需单独用 CLI 验证，避免误把普通文本脚本超时当成转换失败。
- **交付物**：最终交付直接安装到 `install/`，不要再默认生成/保留 zip 包；历史对比版本 `p5-baseline`/阶段 A 二进制保留在 `out/` 仅用于性能对比，已被 `.gitignore` 忽略。
