# 02 总体架构

## 1. 架构目标与原则

1. **隔离引擎**：只有 `engine` 模块包含 MuPDF 头文件、调用 MuPDF API；MuPDF 类型不进入 IR、planner、writer。
2. **IR 居中**：MuPDF 设备事件先归一化为与库无关的页面 IR（页面毫米绝对坐标），planner 与 OFD writer 只依赖 IR。
3. **回退显式**：所有回退由 planner 按明确规则决定，或由 writer 的可恢复错误触发；每次回退都有原因码与报告记录。
4. **单向数据流**：打开 → 捕获 → 规划 →（必要时渲染）→ 写出 → 汇总报告；页面之间不交叉依赖，便于流式写出与后续并行化。
5. **可复现**：默认不引入当前时间、随机数或无序容器顺序影响输出（D-10）。
6. **不静默失败**：没有“尽量继续”的隐式兜底；只有明确策略规定的降级路径，其余情况返回错误。

## 2. 逻辑分层与模块

```
                 调用方（业务系统）
                       │  C ABI（ofdium.h）
                       ▼
              ┌──────────────────┐
              │      abi         │  参数校验、错误映射、回调转发、内存分配
              └────────┬─────────┘
                       ▼
              ┌──────────────────┐
              │    pipeline      │  一次转换的编排、临时文件、原子替换、取消
              └─┬───────┬──────┬─┘
                │       │      │
     ┌──────────▼──┐ ┌──▼───┐ ┌▼──────────┐
     │   engine    │ │planner│ │   ofd     │
     │ (MuPDF 适配)│ │      │ │ 写出/打包 │
     └──────┬──────┘ └──┬───┘ └─────┬─────┘
            │           │           │
            ▼           ▼           ▼
      MuPDF C API   ┌──────────────────┐   ┌──────────┐
                    │      model/IR    │   │  report  │
                    └──────────────────┘   └──────────┘
```

| 模块 | 职责 | 不负责 | 可依赖 |
|---|---|---|---|
| `abi` | 导出 C ABI；校验 `struct_size`/选项/回调；把内部错误映射为状态码；转发进度/日志回调；分配并释放交给调用方的内存 | 任何转换逻辑、XML 生成 | pipeline、report |
| `pipeline` | 单次转换的状态机：打开文档、逐页循环、调用捕获/规划/写出、处理取消、临时文件与原子替换、报告落盘 | PDF 解析、OFD 格式细节 | abi、engine、model、planner、ofd、report |
| `engine` | 唯一接触 MuPDF 的模块：文档打开与解密、页面几何与旋转、元数据/书签/链接、`CaptureDevice`、页面回退渲染与图像编码、字体与图像数据提取；向 IR 暴露纯数据 | OFD 结构、ID 分配、回退策略 | MuPDF、model |
| `model` | 纯数据结构：`PageIR`、图元操作、资源表、特性标记、原因码、选项与诊断结构；不依赖 MuPDF，不依赖 OFD 元素 | 任何 I/O、策略、序列化细节 | 无 |
| `planner` | 根据模式、特性标记、预算给出 `PagePlan`（`EmitVector` / `EmitRasterFallback`）；集中维护判定规则与原因码 | 执行渲染或写出 | model |
| `ofd` | OFD 写出器：坐标/单位最终换算、对象 XML、资源池与去重、ID 分配、字体嵌入策略执行、ZIP 打包、文件与页面命名 | MuPDF 调用、页面策略决定 | model、ZIP/XML 库 |
| `report` | 收集逐页结果与告警，按版本化 schema 输出 JSON 报告 | 输出 OFD 数据 | model |

> 约束：`abi` 不依赖 MuPDF；`ofd`/`planner`/`report` 不依赖 MuPDF；只有 `engine` 包含 `mupdf/*.h`。单元测试可仅链接 `model + planner + ofd` 验证“IR → OFD”。

## 3. 转换流程

一次 `ofdium_convert_*` 调用按以下阶段顺序执行（对应进度回调的 `stage`）：

1. **参数与初始化**：校验选项与路径；创建本次调用专属的 `fz_context`（不共享）。文件输出在目标同目录准备临时文件（详见 05 文档 3.9 节）。
2. **打开（OPENING）**：打开 PDF（文件或内存流），提供口令；失败映射为对应状态码（需要口令/口令错误/无法打开）。
3. **分析（ANALYZING）**：读取页数、页面边界与旋转、加密状态、元数据；计算选中页范围与输出页映射（`Page_0 … Page_N`）；读取书签/链接（P5 起使用）。
4. **逐页处理（CONVERTING）**：对每个选中页：
   1. `engine` 以 `CaptureDevice` 运行页面，生成该页 `PageIR` 与资源引用；同时统计图元数量与特性；
   2. `planner` 生成 `PagePlan`；
   3. 若 AUTO 判定回退（包括矢量预检失败），先释放不再需要的页面载荷，再由 `engine` 用 MuPDF 渲染该页并编码为 PNG/JPEG，生成整页 `ImageObject` 计划；
   4. `ofd` 在资源池中登记本页需要的字体/图片/颜色等资源，生成 `Content.xml`，写入 ZIP 流；
   5. 记录本页结果到 `report`，上报进度，检查取消标记。
5. **收尾（FINALIZING）**：写出 `PublicRes.xml`、`DocumentRes.xml`、`Document.xml`、`OFD.xml`；关闭 ZIP；将临时输出原子替换为目标文件。
6. **报告（WRITING_REPORT）**：自动写出侧车报告 JSON（固定为 `<ofd_path>.report.json`；即使转换失败或被取消，只要路径校验已通过也尽力写出，便于诊断）。

**页面级失败处理**：

- `AUTO` 模式下，矢量捕获/规划/写出阶段的“可恢复问题”（见 04 文档回退规则）先转成特性标记；若写出阶段出现未预期的格式错误，且该页尚未提交，可以回滚到页前的资源池检查点并改为整页回退重试一次；仍失败则整次转换失败。
- `VECTOR_ONLY` 模式下，任何会触发回退的特性都直接返回 `OFDIUM_ERR_UNSUPPORTED_FEATURE`，错误信息包含页号与原因码。
- `RASTER` 模式下，跳过捕获，逐页直接渲染为整页图片。

## 4. IR 设计

### 4.1 坐标与单位约定

- **IR 坐标统一为“页面毫米绝对坐标”**：原点在最终显示页面的左上角，X 向右、Y 向下，单位毫米；已包含 CropBox 归一化与 `/Rotate` 旋转。
- 捕获阶段负责把 MuPDF 设备回调中的局部几何与 CTM 一次性变换到该坐标系：路径命令、图片四角、裁剪区域、渐变坐标都直接以毫米绝对坐标记录；文本记录每个字形的绝对原点（毫米）与基线方向。
- 保留对象组织信息（例如文字对象分组、图片原始尺寸、字体像素大小换算前的 `font_size_mm`），但**不再保留 MuPDF 的 CTM 语义**；OFD 对象本地坐标与 `CTM` 由 `ofd` 写出阶段按需重建（尤其是旋转/倾斜文字）。
- 单位换算：`mm = pt × 25.4 / 72`；Y 轴翻转与页面旋转的完整合成公式在 P0 用旋转/裁剪/缩放样本对照参考渲染器验证并固化为单元测试。

### 4.2 主要数据结构（设计草案）

```text
PageIR
  page_index          源 PDF 页序号（0 起始）
  output_index        输出页序号（0 起始）
  width_mm, height_mm 最终页面显示尺寸
  ops[]               绘制操作的有序列表（即绘制 z 序）
  feature_flags       本页出现的特性位集合
  stats               各类图元计数、路径段数、估算复杂度
  diagnostics[]       捕获阶段产生的告警（原因码 + 参数）

DrawOp（变体）
  PathOp     { path(S/M/L/B/C + 点), fill, stroke, fill_rule,
               paint(填充/描边颜色+alpha), stroke_style(线宽/线帽/连接/虚线/斜接),
               clip_set }
  TextOp     { glyphs[{ unicode, glyph_id, origin_mm, advance_mm, bbox_mm }],
               font_ref, font_size_mm, wmode, render_mode(填充/描边),
               paint, clip_set, group_id(连续文本分组) }
  ImageOp    { image_ref, placement(四角或变换), alpha, is_mask, clip_set }
  ShadingOp  { shade_ref, geometry, alpha, clip_set }
  Unsupported{ kind, detail, page_rect }     // 仅用于标记，planner 据此决定回退

ResourceTable
  fonts[]    { id, 字体程序字节或来源引用, PostScript 名/族名, 嵌入状态,
               unicode 映射来源, substitution/flags }
  images[]   { id, 原始压缩数据或解码 pixmap, 宽高, 色彩空间, smask/透明信息, 哈希 }
  shadings[] { id, 类型(轴向/径向/网格...), 参数与函数 }
```

- `clip_set` 是页内不可变裁剪节点的索引，`-1` 表示空；父索引指向更早的节点。压栈只追加当前路径，出栈恢复父索引，writer 按外到内展开，无需复制整栈（D-53）。
- AUTO 确定回退后，在申请光栅缓冲前释放当前页不再使用的矢量载荷及容器容量；链接、警告、原因码、扫描件与 DPI 信息保留，文档共享资源不随页面强行清空。
- 资源引用使用本次文档内部稳定 ID（不是 OFD ID）；OFD ID 分配在 `ofd` 写出阶段完成。
- 资源表在 `ofd` 阶段按内容哈希去重；捕获阶段的资源只保存必要数据，避免重复解码。

### 4.3 不变量

1. `PageIR.ops` 的顺序就是最终绘制顺序（从底到顶）。
2. 进入 planner 的每个图元都必须属于上述有限变体之一；未知事件由捕获设备转为 `Unsupported` 并置对应特性标记，不允许丢弃后不作记录。
3. `PageIR` 不包含任何 MuPDF 指针或 OFD XML 元素。
4. 资源字节只保存一份；图元只通过引用访问资源。

## 5. 模式、规划与回退

| 模式 | 行为 | 适用 |
|---|---|---|
| `AUTO`（默认） | 矢量优先；命中回退规则或写出失败时整页光栅化，记录原因 | 生产转换 |
| `VECTOR_ONLY` | 严格矢量；命中任何回退规则返回 `UNSUPPORTED_FEATURE` | 诊断、验证矢量覆盖率 |
| `RASTER` | 跳过矢量捕获，所有页整页光栅化 | 视觉基线、特殊兜底 |

`planner` 的判定输入：模式、`feature_flags`、`stats`、预算（图元数/路径复杂度）、字体策略可解性。判定输出：`PagePlan { strategy, reason_codes[], raster_dpi }`。

- 回退原因码、触发条件与优先级见 [04-ofd-writer-design.md](04-ofd-writer-design.md)。
- **v1 回退粒度为整页**（D-03）。区域/对象级回退是演进方向，不在本期实现；IR 中保留 `Unsupported.page_rect` 与分组信息为将来留出空间。
- 回退页本身也是一种“合规输出”：整页 `ImageObject` + 明确原因码 + 报告 `mode: "raster_fallback"`。

## 6. 错误模型、取消与原子性

- **内部错误类型**：`Error { error_code（对应 C ABI 错误码）, stage, page_index（可选）, reason_code（可选）, message（英文可读） }`。`engine` 内用 `fz_try/fz_catch` 把 MuPDF 错误转换为内部错误，其余模块用返回值/异常在内部表达，**仅在 `abi` 边界统一捕获**，不跨 DLL 边界抛异常。
- **错误分级**：
  - 致命错误：无法打开输入、口令错误、输出 I/O 失败、预算无法满足、内部错误 → 终止转换，返回非成功状态；
  - 可恢复（仅 `AUTO`）：页面命中回退规则、单页矢量写出失败、单页光栅化超预算（先尝试降低 DPI 至下限并告警）→ 按策略降级并继续；
  - 取消：进度回调返回非 0 → 返回 `OFDIUM_ERR_CANCELLED`。
- **原子输出**：文件输出先写到同目录临时文件名（`<output>.tmp.<pid>.<seq>`），成功关闭后原子替换目标文件；失败/取消删除临时文件。
- **报告临时文件**：报告同样先写目标同目录临时文件再原子替换；临时文件名由库生成（含 PID/序号），正常、失败、取消路径均清理；进程异常退出残留由调用方或系统清理（文档说明）。

## 7. 并发与线程模型

- `ofdium_convert_file` 为无状态的一次性调用：每次调用创建独立的 `fz_context` 与全部内部状态，调用之间不共享可变数据。
- 不同线程可同时调用（不同输入/输出文件），无需调用方加锁；同一线程/不同线程对同一输出路径并发写入由调用方负责互斥（库通过临时文件+替换避免写坏内容，但“最后写入者获胜”）。
- 库内部 v1 逐页串行处理（页内不并行）；后续如需页级并行，以独立 `fz_context` + 独立文档句柄为最小单位，且不改变 C ABI。
- 回调可能在同一调用线程上同步触发；库不在内部线程调用回调。回调内不得调用同一转换的重入操作。
- 全局仅保留只读初始化（如版本字符串）；MuPDF 的全局初始化在首次使用时通过 `std::once_flag` 完成，不在 `DllMain` 做重活。

## 8. 预算与资源限制

| 资源 | 默认值（草案） | 超限行为 |
|---|---|---|
| 单页图元操作数 `max_ops_per_page` | 2,000,000 | AUTO：回退整页；VECTOR_ONLY：`UNSUPPORTED_FEATURE` / `BUDGET_EXCEEDED` |
| 单页回退位图像素 `max_raster_pixels` | 64,000,000 | 自动降低回退 DPI（不低于 72）并告警；仍超限则 `BUDGET_EXCEEDED` |
| 单张图片解码像素 | 由 `max_raster_pixels` 约束 | 无法无损直通且解码超限 → 图片降级/整页回退判定 |
| 页面尺寸异常 | 由 MuPDF 边界检查 | 非法尺寸 → 页面错误，转换失败 |
| 内存 | 通过预算间接约束 + 流式写出；不承诺硬性内存上限 | 分配失败 → `OUT_OF_MEMORY` |

默认值是起点，P1/P2 依据语料实测与峰值内存调整，并在 API 文档同步更新。

## 9. 源码目录与构建目标（P1 实际布局）

按用户要求，实现代码不按子模块拆成多个文件夹；`src/` 保持扁平，模块边界通过文件与接口约束体现（`engine.*`/`capture.*` 是唯一包含 MuPDF 头文件的实现单元）：

```
Pdf2Ofd/
├─ include/ofdium/ofdium.h      公开 C ABI（唯一对外头文件）
├─ src/
│  ├─ abi.cpp                   DLL 导出层：参数校验、错误缓冲、C ABI 映射
│  ├─ pipeline.h/.cpp           单次转换编排、页循环、回退渲染、原子输出、报告落盘
│  ├─ engine.h/.cpp             MuPDF 上下文/文档/页面加载、密码、渲染
│  ├─ capture_internal.h        engine 内部 MuPDF 捕获接口（不对外）
│  ├─ capture.cpp               自定义 fz_device：PageIR 捕获与字体族名解析
│  ├─ model.h/.cpp              IR、原因码、报告模型、字体名规范化
│  ├─ ofd_writer.h/.cpp         OFD XML/资源池/ID/确定性 ZIP（zlib DEFLATE）
│  ├─ report.cpp                报告 JSON 序列化（ofdium.report/1）
│  └─ platform.h/.cpp           Windows 宽字符路径/CP_ACP 转码、原子写、哈希
├─ tests/                      test_unit.cpp、test_abi.cpp、c_consumer.c、data/（小型固定样本）
├─ tools/ofdium_cli.cpp        调试 CLI（调用 DLL，不进入 DLL 运行时）
├─ third_party/zlib/           内置 zlib 1.3.2（D-29）
├─ docs/
├─ CMakeLists.txt
└─ CMakePresets.json
```

**目标划分**：最终交付动态库目标 `OFDium`（`SHARED`，`PREFIX ""`，输出 `OFDium.dll`）；`ofdium_core` 静态库包含除 ABI 外的全部实现，`ofdium_zlib` 静态库为内置 zlib；`OFDium` 仅含 `src/abi.cpp` 并链接核心库；`ofdium-cli` 调用 DLL。公开头文件只依赖 C 标准头，纯 C99 与 C++20 均可编译。**任何情况下公开头文件只依赖 C 标准头。**

## 10. 构建与依赖策略（P1 已确定）

- 工具链：MSVC v143（VS 2022）、x64、C++20、CMake ≥ 3.28 + Presets；项目源码 `/W4 /WX`；Release `/MD`、Debug `/MDd`，与 MuPDF SDK 对应配置一致。
- MuPDF：商业 SDK 不提交进仓库；通过 CMake 缓存变量 `OFDIUM_MUPDF_ROOT`（或同名环境变量）提供；`libmupdf.lib`/`libthirdparty.lib` 静态链接进 DLL。
- 小型宽松许可依赖：P1 确定使用内置 zlib 1.3.2（`third_party/zlib/`，D-29）实现 ZIP DEFLATE/CRC32；JSON 报告 writer 与测试断言工具采用轻量自研实现（不引入 nlohmann/json、GoogleTest/Catch2、vcpkg）；目标是交付单一 `OFDium.dll`。
- 格式化：`.editorconfig` 已约束 UTF-8/LF/4 空格；clang-format 与预提交钩子后续按需补充。

## 11. 安全考量

- 输入 PDF 视为不可信数据：不启用 JavaScript、不访问网络、不启动外部进程、不写入除输出/报告/临时目录外的路径。
- 路径处理：输出路径由调用方提供；临时文件名由库生成且不拼接用户可控的相对路径；ZIP 包内路径全部由库按固定规则生成（无 `..`、无绝对路径）。
- 资源限制与取消机制防止压缩炸弹类 PDF 耗尽资源；MuPDF 保持受支持的最新安全版本，升级前跑全量回归。
- 不尝试绕过加密：无口令返回 `PASSWORD_REQUIRED`，口令错误返回 `WRONG_PASSWORD`。
