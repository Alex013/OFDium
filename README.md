# Pdf2Ofd

将 PDF 转换为 OFD（GB/T 33190-2016《电子文件存储与交换格式 版式文档》）的 Windows C++ 动态库项目。

> 当前状态：**P1 工程骨架与首份基线完成（2026-12-31）**。OFDium C ABI v1.0 已冻结（[docs/05-dll-api-design.md](docs/05-dll-api-design.md)，D-28）；首份基线见 [docs/quality-baseline.md](docs/quality-baseline.md)；P0 验证结论见 [docs/poc-report.md](docs/poc-report.md)。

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
| [docs/decisions.md](docs/decisions.md) | 决策记录（D-01 ～ D-30） |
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

## 仓库结构（P1 实际布局）

```
Pdf2Ofd/
├─ docs/                    设计文档、P0 报告、首份质量基线
├─ references/              规范原文 PDF、提取文本与 XSD（随仓库保存，D-30）
├─ include/ofdium/ofdium.h  公开 C ABI 头文件（唯一对外头文件）
├─ src/                     扁平实现（不按子模块拆目录）：
│                            abi.cpp / pipeline.* / engine.* / capture.* /
│                            model.* / ofd_writer.* / report.cpp / platform.*
├─ tests/                   单元/ABI 测试与小型固定样本（tests/data/）
├─ tools/ofdium_cli.cpp     调试命令行（不进入 DLL 运行时）
├─ third_party/zlib/        内置 zlib 1.3.2（zlib License，D-29）
├─ CMakeLists.txt           构建入口
└─ CMakePresets.json        构建预设（release / debug）
```

MuPDF 商业 SDK 不纳入版本库，由 `OFDIUM_MUPDF_ROOT` 缓存变量或环境变量提供。GB/T 33190-2016 标准原文及 XSD 已随仓库保存到 `references/`（D-30，说明见 `references/README.md`）。

## 构建与测试

```powershell
cmake --preset release -DOFDIUM_MUPDF_ROOT=D:/Workspace/SDK/mupdf
cmake --build --preset release
ctest --preset release
```

产物位于 `build/release/bin/Release/`：`OFDium.dll`、`OFDium.lib`、`ofdium-cli.exe` 与测试可执行文件。

## P2 增量（2026-12-31，旋转页面/文字/图片）

| 用例 | 模式 | OFDRW 差异 / MAE | 严格校验 | 说明 |
|---|---|---|---:|---|
| `rotated_crop.pdf`（CropBox 偏移 + `/Rotate 90` + 旋转文字） | vector | 1.28% / 2.07 | valid，0/0 | zc310 渲染 2.66% / 2.03；模板与 PDF 页面方向/尺寸一致（334×417 @150DPI） |
| `rotated_text.pdf`（0°/90°/180°/270° 文字 + 路径） | vector | 2.48% / 3.45 | valid，0/0 | 文本 `CTM` 按基线方向输出 |
| `rotated_image.pdf`（JPEG 旋转 30° 放置） | vector | 0.0019% / 0.06 | valid，0/0 | `ImageObject Boundary+CTM` 与 zc310 输出一致 |

其他 P2 起步修复：`CaptureDevice` 中 `std::vector`/`std::map` 原先直接位于 `fz_new_derived_device` 的 `calloc` 内存中（未调用构造函数），Debug STL 在旋转页面触发隐式裁剪时崩溃；已把这些非平凡成员移入独立构造的 `CaptureState`，Release/Debug 测试均通过。

## 当前步骤

1. P1 工程骨架、C ABI v1、测试与首份基线已完成（见 [docs/quality-baseline.md](docs/quality-baseline.md)）；P2 已启动，旋转页面/旋转文字/旋转图片已完成并有测试样本。
2. 下一步继续 **P2 矢量主链路**（见 [docs/backlog.md](docs/backlog.md)）：复杂裁剪、基础渐变、图片掩码/透明度、字体嵌入基础、资源回滚、完整语料基线与自动化度量。

P0 已于 2026-12-31 完成技术验证并通过（见 [docs/poc-report.md](docs/poc-report.md)）。
