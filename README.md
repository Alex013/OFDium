# OFDium（Pdf2Ofd）

产品版本 **0.2.1**，Windows x64、纯 C ABI v1。治理 P2 的资源约束、写出及交付规则见 [D-53～55](docs/decisions.md)。下文产品里程碑与安全治理优先级分别编号。

将 PDF 转换为 OFD（GB/T 33190-2016《电子文件存储与交换格式 版式文档》）的 Windows C++ 动态库项目。

> 产品里程碑历史记录（下列 5/5 为当时测试集，治理验收见质量基线末节）：**P0～P5 全部完成（2027-01-01，P5 交付 D-44）；性能阶段 A/B 完成（D-45～D-47，保留 `p5-baseline` 对比）**（字体嵌入/子集化/CGTransform、透明组展平与镜像文字、径向渐变椭圆参数、图像长尾转 PNG、预算策略；P5 元数据/书签/链接注释、DLL 版本资源与交付打包、集成/限制文档、健壮性测试与最终验收；阶段 A 文档级字体缓存；阶段 B 页面级流式管线 + 流式 ZIP：5M 943 页 12.5 s/31 MB，30M 2143 页 31 s/47.8 MB；固定样本 31 份/30 非加密全量度量 30/30 通过，D 级清零，Release/Debug ctest 5/5）。ABI 经 D-36 修订：移除 `report_path`（选项 56 字节）、`password` 为 CP_ACP 窄字符、报告自动写到 `<ofd_path>.report.json`。基线见 [docs/quality-baseline.md](docs/quality-baseline.md)；对比报告见 [docs/10-performance-comparison-report.md](docs/10-performance-comparison-report.md)；集成/限制见 [docs/08-integration-guide.md](docs/08-integration-guide.md) 与 [docs/09-limitations-and-known-issues.md](docs/09-limitations-and-known-issues.md)。

## 目标

- 以 **MuPDF 商业授权** 为 PDF 解析与渲染引擎，通过自定义 `fz_device` 捕获绘制事件，再写出合规 OFD。
- **视觉一致优先**：能原生矢量表达的内容按原属性矢量输出；无法表达或风险过高的内容显式回退为光栅图片，并记录原因。
- **扫描件视觉无损**：只保证显示效果与像素保真，不做 OCR、不生成可搜索文字层。
- 交付一个纯 C ABI 的 DLL（`OFDium.dll`），附带逐页降级报告（JSON），供上层系统集成和度量回归使用。
- 验收标准不预设硬阈值，通过语料基线度量逐步校准。

## 关键决策

完整决策记录见 [docs/decisions.md](docs/decisions.md)，核心几条：

| 编号 | 决策 |
|---|---|
| D-01 | 引擎使用 MuPDF（商业授权），以 out-of-tree 自定义 `fz_device` 方式集成，不 fork MuPDF |
| D-02 | 优先级：视觉一致 > 文本语义保留 > 纯矢量与体积 |
| D-03 | 矢量优先；v1 回退粒度为整页光栅化，不做区域级回退承诺 |
| D-04 | 扫描件只要求视觉无损，不做 OCR / 双层文本 |
| D-17 | 默认字体策略：源 PDF 有嵌入字体则嵌入，没有则写逻辑字体引用系统字体（不嵌入，依赖阅读环境） |
| D-07 | 验收阈值后置，基线驱动；转换器必须输出可机读降级报告 |
| D-08 | DLL 使用纯 C ABI、`struct_size` 可扩展结构体；错误/日志/报告 UTF-8，路径为普通窄字符 |
| D-20 | 规范依据为 GB/T 33190-2016 原文与附录 A XSD；两者冲突时以 XSD 为准，歧义字段显式写出取值 |
| D-22 | 规范符合性以国标与 XSD 为准；OFDRW 是参考渲染器而非规范裁决者，不要求与 OFDRW 完全一致 |
| D-13 | 主参考渲染器选用 OFDRW，用于 CI 自动逐页像素比对 |
| D-15 | 本期目标平台仅 Windows x64 |
| D-16 | MuPDF 版本固定为 1.28.7 |

## 文档索引

建议按顺序阅读：

| 文档 | 内容 |
|---|---|
| [docs/decisions.md](docs/decisions.md) | 决策记录（D-01 ～ D-55） |
| [docs/01-requirements-and-scope.md](docs/01-requirements-and-scope.md) | 背景、目标、范围、非目标、关键需求与验收原则 |
| [docs/02-architecture.md](docs/02-architecture.md) | 总体架构、模块划分、IR、转换流程、错误模型、目录规划 |
| [docs/03-mupdf-integration.md](docs/03-mupdf-integration.md) | MuPDF 设备捕获、字体/图像/渐变获取、回退渲染、P0 验证清单 |
| [docs/04-ofd-writer-design.md](docs/04-ofd-writer-design.md) | OFD 包结构、对象映射规则、扫描件策略、回退规则与降级码 |
| [docs/05-dll-api-design.md](docs/05-dll-api-design.md) | OFDium C ABI v1.0（已冻结）：选项/回调/错误码/所有权、报告 JSON 契约 |
| [docs/06-test-and-metrics.md](docs/06-test-and-metrics.md) | 语料分层、度量指标、参考渲染器、基线校准流程、质量分级 |
| [docs/07-roadmap-and-risks.md](docs/07-roadmap-and-risks.md) | 阶段计划（P0 ～ P6）、工作量估计、风险登记、待确认问题 |
| [docs/poc-report.md](docs/poc-report.md) | P0 技术验证报告：V-01 ～ V-14 结论、实测指标、发现的问题与 P1 优先项 |
| [docs/quality-baseline.md](docs/quality-baseline.md) | P1 首份质量基线：测试结果、代表语料指标、已知边界 |
| [docs/backlog.md](docs/backlog.md) | 未完成任务清单（可勾选，按 P1 遗留 / P2～P6 组织） |
| [docs/10-performance-comparison-report.md](docs/10-performance-comparison-report.md) | 性能优化对比报告（P5 baseline → 阶段 A → 阶段 B） |
| [docs/08-integration-guide.md](docs/08-integration-guide.md) | 集成指南、交付物布局、P5 文档结构支持、构建/打包/验收 |
| [docs/09-limitations-and-known-issues.md](docs/09-limitations-and-known-issues.md) | 限制清单、显式回退原因码、已知问题与兼容性说明 |
| [docs/third-party-notices.md](docs/third-party-notices.md) | 第三方组件、内置替换字体与测试字体的许可登记 |

## 仓库结构

```
OFDium/
├─ docs/                    设计文档、P0 报告、首份质量基线
├─ references/              规范原文 PDF、提取文本与 XSD（随仓库保存，D-30）
├─ include/ofdium/ofdium.h  公开 C ABI 头文件（唯一对外头文件）
├─ src/                     扁平实现（不按子模块拆目录）：
│                            abi.cpp / pipeline.* / engine.* / capture.* /
│                            model.* / ofd_writer.* / report.cpp / platform.*
├─ tests/                   单元/ABI/XSD 测试与小型固定样本（tests/data/）
├─ tools/                   调试 CLI（ofdium_cli.cpp）、自动化度量（ofdium_metrics.py）、XSD 直验（ofd_xsd_validate.py）
├─ third_party/zlib/        内置 zlib 1.3.2（zlib License，D-29）
├─ CMakeLists.txt           构建入口
└─ CMakePresets.json        构建预设（release / debug / asan）
```

MuPDF 商业 SDK 不纳入版本库：可放到 `third_party/mupdf/`（`include/` + `lib/release`/`lib/debug` 或 `release/`/`debug/`），或由 `OFDIUM_MUPDF_ROOT` 缓存变量/环境变量提供。GB/T 33190-2016 标准原文及 XSD 已随仓库保存到 `references/`（D-30，说明见 `references/README.md`）。

## 构建与测试

```powershell
cmake --preset release -DOFDIUM_MUPDF_ROOT=E:/OFDium/third_party/mupdf
cmake --build --preset release
ctest --preset release
```

`build/release/bin/Release/` 包含 `OFDium.dll`、`ofdium-cli.exe` 与测试可执行文件；导入库为 `build/release/Release/OFDium.lib`。每次转换同时自动写出侧车报告 `<ofd_path>.report.json`；`options.password` 按 CP_ACP 普通窄字符解释。启用测试需要 Python 和 `lxml.etree`，可在配置时传 `-DOFDIUM_PYTHON=<解释器绝对路径>`。完整验收还需 [视觉工具及基线](docs/06-test-and-metrics.md)，测试跳过不算通过。部署前检查 [运行库依赖](docs/08-integration-guide.md)。

安装交付产物（DLL/导入库/CLI/头文件/许可与文档，安装到 `install/`）：

```powershell
cmake --install build/release --config Release --prefix install
```

自动化度量（30 份非加密固定样本，先按 06 文档构建独立渲染器并准备参考数据；仅采集时用 `--report-only`）：

```powershell
python -B tools/ofdium_metrics.py --out build/metrics --baseline out/metrics_phaseB/summary.json
python -B tools/ofd_xsd_validate.py build/metrics/cases/01_cff_opentype/output.ofd --json build/xsd.json
```

## P2 增量（2026-12-31 完成）

| 用例 | 模式 | OFDRW 差异 / MAE | 严格校验 | 说明 |
|---|---|---|---:|---|
| `rotated_crop.pdf`（CropBox 偏移 + `/Rotate 90` + 旋转文字） | vector | 1.28% / 2.07 | valid，0/0 | zc310 渲染 2.66% / 2.03；模板与 PDF 页面方向/尺寸一致（334×417 @150DPI） |
| `rotated_text.pdf`（0°/90°/180°/270° 文字 + 路径） | vector | 2.48% / 3.45 | valid，0/0 | 文本 `CTM` 按基线方向输出 |
| `rotated_image.pdf`（JPEG 旋转 30° 放置） | vector | 0.0019% / 0.06 | valid，0/0 | `ImageObject Boundary+CTM` 与 zc310 输出一致 |

其他 P2 起步修复：`CaptureDevice` 中 `std::vector`/`std::map` 原先直接位于 `fz_new_derived_device` 的 `calloc` 内存中（未调用构造函数），Debug STL 在旋转页面触发隐式裁剪时崩溃；已把这些非平凡成员移入独立构造的 `CaptureState`，Release/Debug 测试均通过。

P2 其余能力（轴向/径向渐变、文字裁剪、SMask/ImageMask、颜色转换、TrueType 字体嵌入、偶奇裁剪归一化、AUTO 预检回退、报告 A/B/C/D 分级）及全部固定样本基线见 [docs/quality-baseline.md](docs/quality-baseline.md)。

## 当前步骤

1. P0 技术验证、P1 工程骨架与首份基线、P2 矢量主链路、P3 字体管线、P4 高级图形/回退判定与 P5 结构/性能/交付打磨均已完成（见 [docs/quality-baseline.md](docs/quality-baseline.md) 与 [docs/backlog.md](docs/backlog.md)）。
2. P5 已交付：元数据/书签/链接注释（`structure.pdf`）、DLL 版本资源与打包脚本、安装布局、集成/限制文档、错误注入健壮性测试、性能基线与最终验收（31 份固定样本，30 非加密全量度量通过）。
3. 后续可选微调（P6）：文本抽取/位置误差指标、CID-keyed CFF local subrs 裁剪、区域级回退与更多 ABI 扩展函数。

P0 已于 2026-12-31 完成技术验证并通过（见 [docs/poc-report.md](docs/poc-report.md)）。
