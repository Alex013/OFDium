# 03 MuPDF 集成设计

## 1. 定位与集成方式

- 引擎：MuPDF 商业授权，版本固定为 **1.28.7**（D-16）。
- 集成方式：**out-of-tree**。只有 `src/engine/` 包含 MuPDF 头文件并链接 MuPDF 库；不修改 MuPDF 源码（D-09）。
- 核心机制：实现自定义 `fz_device`（基于 MuPDF 的派生设备机制，如 `fz_new_derived_device`），通过 `fz_run_page` 接收已解析的页面绘制事件。
- 许可证边界：商业授权确认允许“修改源码 + 静态链接进闭源 DLL 分发”；MuPDF 自带的第三方组件（FreeType、HarfBuzz、zlib 等）许可证声明随交付物提供。
- 升级策略：固定版本；升级前跑全量语料回归与 P0 检查单，确认设备回调行为无变化。

## 2. 为什么不是 PDFium / 其他库

| 维度 | MuPDF | PDFium |
|---|---|---|
| 结构化抽取 | 自定义 `fz_device` 直接给出路径/文字/图片/渐变/裁剪/组/蒙版的已解析事件 | 公开 API 以渲染为主，无法挂自定义设备，需依赖编辑 API 或改内部源码 |
| 裁剪、透明度、渐变 | 回调包含 CTM、裁剪栈、alpha、颜色空间、混合/蒙版事件 | 公开接口拿不到完整图形状态 |
| 回退渲染 | 同一引擎直接渲染，坐标/旋转处理一致 | 可渲染 |
| 许可 | 商业授权（已确认可接受） | BSD-3-Clause |

结论：在已接受商业授权的前提下，MuPDF 的矢量覆盖率与开发效率明显优于 PDFium，且回退渲染与捕获共用同一套页面几何解释，减少坐标不一致风险。

## 3. 捕获设备（CaptureDevice）

### 3.1 设计要点

- 继承/派生自 `fz_device`，实现需要的回调；未实现的回调保持默认行为（忽略），但必须在表中明确列出并归入“不关心”或“标记回退”。
- **内存初始化陷阱（P0 实测）**：`fz_new_derived_device` 底层用 `calloc` 分配内存，不执行 C++ 构造函数或默认成员初始化，且 `fz_drop_device` 也不会调析构函数。P0 曾因此把 `current_clip_set` 的默认值 `-1` 变成 `0`，使首批对象错误关联到之后出现的裁剪快照。正式实现不要把 `std::vector` 等非平凡成员或依赖非零初值的字段直接放在派生设备里；应让设备只保存 `fz_device` 与一个指向独立构造的 C++ 状态对象的指针（在创建时显式 `new`、在设备 drop/close 前 `delete`），并显式初始化所有字段。
- 设备内部维护显式状态：裁剪栈、组栈、蒙版栈、平铺（tile）栈、层栈、预算计数器、诊断列表、IR 操作列表、当前页的资源引用。
- D-53 内部保护：裁剪栈最多 256 层；单页最多 32,768 次受控裁剪尝试和 32,768 个共享节点，累计路径命令最多 262,144 条，逐图元引用的有效裁剪链累计最多 1,000,000 条命令。偶奇归一化按命令、展开及相交检查等计费，每页 50,000,000 工作单位；几何失败也消耗预算。限额用于限制快照、路径处理及写出成本，不是进程内存硬上限。
- 图片蒙版单边最多 4096 像素，解码前检查尺寸和累计容量；活跃 alpha 缓冲合计最多 64 MiB，正常出栈归还。内部保护不复用仅针对整页光栅的 `max_raster_pixels`，真实内存分配失败仍为 `OUT_OF_MEMORY`。
- 回调按 MuPDF 的调用顺序即页面绘制顺序（z 序）把操作写入 `PageIR.ops`；同一页内不重排。
- 回调内检测到无法表达的事件时，写入 `Unsupported` 标记并设置 `feature_flags`，不立刻抛错（由 planner 决定 AUTO 回退还是 VECTOR_ONLY 报错）。
- 预算超限（如操作数超过 `max_ops_per_page`）时置预算标志，结束本页捕获（在 `fz_run_page` 外层通过 `fz_try/fz_catch` 收回控制流，或回调内 `fz_throw` 由外层捕获并转为页面诊断）。
- 所有 MuPDF 对象（`fz_context`、`fz_document`、`fz_page`、`fz_display_list`、字体/图像/着色引用）的释放集中在 `engine` 的 RAII 封装中；IR 不保存裸 MuPDF 指针。

### 3.2 回调与处理策略

| MuPDF device 回调 | 捕获动作 | 目标 IR / 特性 | 备注 |
|---|---|---|---|
| `fill_path` | 记录路径、even-odd 标志、CTM、颜色空间/颜色、alpha、裁剪快照 | `PathOp`（填充） | 路径本地坐标 + CTM 一次性变换到页面毫米 |
| `stroke_path` | 同上，另记 `fz_stroke_state`（线宽、线帽、连接、斜接、虚线） | `PathOp`（描边） | 线宽随 CTM 缩放的正确性需验证 |
| `clip_path` / `clip_stroke_path` | 压入裁剪栈；`pop_clip` 弹出 | 更新后续图元的 `clip_set` 父链索引（D-53） | P2：普通路径与偶奇路径（重定向为 NonZero）支持；`clip_stroke_path`（描边图案/渐变触发）显式回退 `STROKE_CLIP` |
| `fill_text` | 记录字形列表（gid、Unicode、位置、前进量）、字体引用、字号、填充色、alpha、CTM、渲染模式 | `TextOp` | 详见 3.3 |
| `stroke_text` | 同上，描边属性 | `TextOp`（描边） | OFD 文字支持描边属性 |
| `clip_text` / `clip_stroke_text` | 文字作为裁剪区 | `ClipPath` | P2：`clip_text`（`Tr=4/5` 字形裁剪）用字形轮廓合并为路径裁剪区；`clip_stroke_text`（描边图案/渐变触发）显式回退 `STROKE_CLIP` |
| `ignore_text` | 忽略（不可见文字，如扫描件 OCR 层、PDF Tr 3） | 无 | 符合 D-04，不生成隐藏文本层 |
| `fill_image` | 记录图像引用、CTM、alpha、裁剪快照 | `ImageOp` | 原始压缩流直通或解码 pixmap，见第 4 节 |
| `fill_image_mask` | 记录模板图像、填充色、CTM | `ImageOp`（RGBA PNG） | P2：按填充/描边颜色着色并合成 RGBA PNG；极小模板最近邻放大 |
| `clip_image` / `clip_image_mask` | 图像裁剪 | `SoftMask` 烘焙 | P2：`clip_image_mask`（PDF 图像 `/SMask`）烘焙到后续图片 PNG alpha；路径/文字遇软蒙版裁剪回退 `IMAGE_CLIP`，无图元软蒙版回退 `SOFT_MASK` |
| `fill_shade` | 记录着色对象与 CTM | `ShadingOp` | P2：轴向/径向映射为 `AxialShd`/`RadialShd`（17 色标）；径向非相似变换回退 `SHADING`；网格/其他回退 `MESH_SHADING` |
| `begin_tile` / `end_tile` | 记录平铺范围与内部操作 | 特性标记 `PATTERN` | v1 默认回退整页，后续按样本决定展开或映射 |
| `begin_group` / `end_group` | 记录组边界与参数（混合模式、alpha、isolated、knockout、颜色空间） | 组标记；纯普通组可压平 | 混合/透明/隔离/挖空组 → 回退（`BLEND_MODE`、`GROUP_TRANSPARENCY`） |
| `begin_mask` / `end_mask` | 记录软蒙版边界与类型（亮度/alpha） | 特性标记 `SOFT_MASK` | v1 回退整页；图像 `/SMask` 由 `clip_image_mask` 处理 |
| `begin_layer` / `end_layer` | 忽略边界，按默认可见性压平 | 无（记录 `LAYERS_FLATTENED` 信息级提示） | OCG 图层开关不保留 |
| `begin_structure` / `begin_metatext` 等 | 忽略 | 无 | 不重建语义结构 |
| 其他（如 `begin_tile` 之外的将来新增回调） | 保守处理：若可能影响视觉则标记 `UNKNOWN_DEVICE_EVENT` 回退 | 特性标记 | 升级 MuPDF 时复核 |

> 说明：回调名称与语义以 MuPDF 1.28.7 的头文件与实测为准；此表是设计基线，不是 API 文档摘抄。

### 3.3 文本与字体获取（最高风险项）

设备回调能直接给出 `fz_text`（字形、字体、位置、书写模式）及颜色/alpha/CTM，但把文字写成合规 OFD `TextObject` 还需要以下信息：

| 所需信息 | 用途 | 候选来源 | 风险 |
|---|---|---|---|
| 字形 ID、位置、前进量、书写模式（横/竖） | `TextCode` 的 `X/Y/DeltaX/DeltaY`、方向属性 | `fill_text` 的 `fz_text` 字项；必要时对照 `fz_stext` | 中 |
| 每个字形的 Unicode | `TextCode` 文本内容、可检索性 | 文本字项自带字段（若版本支持）/ PDF ToUnicode / 嵌入字体 cmap / `fz_stext` 的字符映射 | **高**：缺 ToUnicode 或字形与码位非一一对应时可能拿不到 |
| 字号（mm）、渲染模式（填充/描边/裁剪/不可见） | `TextObject.Size`、样式 | `fz_text_span` 字号 + 矩阵换算 | 低 |
| 字体程序原始字节（TTF/OTF/CFF）、内部字体名、嵌入许可标志 | OFD `Font` 资源 `FontFile`、`FontName` 必须与嵌入字体内部名一致 | `fz_font` 对象上的公开访问接口 / PDF 字体对象内部数据 | **高**：公开 API 能否取得原始字体流需 P0 验证；Type3 无字体文件 |
| 系统引用/替换所需的字体名、族名、粗细、斜体、是否衬线、字符集 | 逻辑字体的 `FontName`/`FamilyName` 规范化（D-17）；`PREFER_TEXT` 的替换匹配 | `fz_font` 名称与标志位 | 中 |
| 字形轮廓（路径） | 字体不可用时的轮廓化回退 | MuPDF 的字形轮廓/渲染为路径能力 | 中 |

**设计规则**：

1. **绘制顺序、字形位置与字号只有一个权威来源**：设备回调（`fill_text`）。`fz_stext` 或 PDF 字体数据只用于补充 Unicode / 字体程序，不得改写位置与顺序。
2. 字体默认处理顺序（`AUTO` 策略，D-17）：源 PDF 有可复用的嵌入字体 → 嵌入（`FontFile`）；源 PDF 未嵌入字体 → 写逻辑字体资源引用系统字体（不写 `FontFile`，由阅读器匹配本机字体，缺失时由阅读器自行替换）；嵌入字体存在但不可用/无法取得且无可靠字体名（如 Type3）→ 按兜底策略轮廓化为 `PathOp`（记录 `FONT_OUTLINED`）或整页回退。
3. 字形 Unicode 无法可靠获得时：**宁可不写错误字符**。优先轮廓化（视觉保持），并在报告中记录 `UNICODE_UNMAPPED`；禁止猜测性映射。
4. 多字符对应一个字形的连字（如 `fi`）使用 OFD 的 CGTransform/Glyphs 机制；具体输出方式在 P0 用样本验证（参见 GB/T 33190-2016 第 11 章）。
5. 竖排文字：由 `fz_text_span` 的书写模式识别；OFD 侧使用 `ReadDirection/CharDirection` 与逐字 `DeltaY`，必要时生成 CMap（WMode=1）。复杂竖排样本列入 P0 验证。
6. 若公开 API 无法取得原始字体字节：优先在 `engine` 内用 PDF 层对象（输入为 PDF 时）关联字体流；仍不可得则评估一个**独立存档的最小 MuPDF 补丁**（需商业授权允许、需记录补丁并纳入升级回归），或在商业授权许可下联系 Artifex 确认可用的导出接口。注意：**系统字体引用只需要字体名/族名/标志位，不依赖字体程序字节**；只有嵌入或轮廓化时才需要字体程序/轮廓。
7. Type3 字体、裸 CFF（FontFile3/Type1C）在 P0/P3 分别验证：Type3 无字体文件且没有可引用的系统字体名，默认轮廓化（或整页回退）；裸 CFF 评估包装为 OTF 嵌入，不可行则按系统引用/替换/轮廓化兜底。
8. 显式策略：`PREFER_TEXT` 对无法嵌入的字体优先替换为随库分发的开源字体并嵌入（保留文本层且自包含），无合适替换时退回系统引用；`PREFER_VISUAL` 对无法嵌入的字体优先轮廓化。两者都必须在报告中记录实际策略与告警。
9. 逻辑字体资源除 `FontName` 外，应尽量填写标准表 44 的 `FamilyName`、`Charset`、`Serif`、`Bold`、`Italic`、`FixedWidth` 等“用于匹配替代字型”的提示属性，提高阅读器在缺字体环境下的替代匹配质量。

### 3.4 图像与颜色

- 从图像回调获得 `fz_image`：记录宽高、位深、分量数、色彩空间、是否 image mask、是否带软蒙版。
- **直通优先**：若该版本 MuPDF 公开接口可取得图像的原始压缩流（JPEG/JBIG2 等）且目标 OFD 编码策略允许，则直通写入资源，避免重编码损失；PoC 验证接口可用性。
- **解码路径**：无法直通时用 MuPDF 解码为 pixmap，再编码为 PNG（无损，带 alpha）或 JPEG（仅对不透明照片类可选）；透明通道与软蒙版在解码时合成进 alpha。
- **1-bit 黑白快路径（D-56/D-57/D-58）**：Flate/RAW 1bpc、无蒙版/Decode/色键、2 色纯黑白 Indexed（base 为 DeviceRGB/DeviceGray）或 DeviceGray 扫描图，以及 CCITTFaxDecode 的 DeviceGray 1bpc 扫描图，直接从压缩流读取打包位并编码为 1-bit 灰度 PNG；Flate `/Predictor 15` 且校验 zlib/行长度/行 filter 合法时直接把原始 Flate 字节复用为 PNG IDAT（反色调色板使用 1-bit 索引 PNG + PLTE），跳过解压与重压缩；仍记 `IMAGE_REENCODED`，不记 `COLOR_CONVERTED`。不满足条件或流尺寸不符时回退 D-56 重编码或通用路径。软蒙版采样按活跃蒙版预计算逆矩阵与 scissor 边界（`SoftMaskSampler`），主图已是 RGB/灰度且无 alpha 时复用解码 pixmap；烘焙结果按 MuPDF 反预乘公式直接写出 RGBA PNG 扫描线。
- **色彩空间**：Gray / RGB / CMYK 尽量原样保留；ICC、Lab、Indexed、Separation 等按策略转换为 RGB 并记录 `COLOR_CONVERTED`。CMYK JPEG 的 Adobe 反转约定需专项验证。
- **去重**：图像资源以“最终输出字节 + 格式”的哈希去重，避免同一 Logo/水印在多页重复嵌入。
- **扫描件**：`fill_image` 覆盖整页且无复杂叠加时为纯图像页，直接走 `ImageObject`，不标记为回退。

### 3.5 渐变、图案、组、蒙版

| 特性 | 设备事件 | v1 处理 |
|---|---|---|
| 轴向/径向渐变 | `fill_shade`（常见着色类型） | 记录到 `ShadingOp`；由 OFD writer 映射为轴向/径向渐变资源（需 P0 验证读者兼容与色标近似） |
| 网格/函数着色 | `fill_shade`（其他类型） | 默认按特性标记回退；P4 视样本决定是否映射网格渐变 |
| 平铺图案 | `begin_tile/end_tile` | 默认回退整页（`PATTERN`）；P4 评估简单图案展开 |
| 普通透明组 | `begin_group` 且 blend=Normal、alpha=1、无隔离/挖空 | 可压平内层操作，记录 alpha |
| 混合模式/隔离组/挖空组/非 1 alpha 组 | `begin_group` 参数 | 标记回退（`BLEND_MODE` / `GROUP_TRANSPARENCY`） |
| 软蒙版 | `begin_mask/end_mask` | 标记回退（`SOFT_MASK`） |

> 说明：OFD 规范本身支持图元 Alpha、Clips 裁剪、轴向/径向/网格渐变与 Pattern；回退针对的是语义无法等价表达或阅读器兼容风险高的子集，而不是 OFD 完全没有该能力。P0/P4 需用参考渲染器实测后再决定能否把某类特性从“回退”提升为“原生映射”。

### 3.6 回退渲染

- 入口：`engine::RenderPageToImage(page_index, dpi, format, quality, max_pixels)`。
- 渲染范围：按最终显示页面（CropBox + `/Rotate`）渲染，白色不透明背景；输出尺寸由页面毫米尺寸 × DPI 计算，受 `max_raster_pixels` 约束（必要时自动降低 DPI 并告警）。
- 使用 MuPDF 的 draw device 与 pixmap；优先直接编码为内存字节（PNG 默认；JPEG 仅当选项指定）。
- 回退页只产生一个覆盖整页的 `ImageObject`（`Boundary` = 页面尺寸，图像铺满页面）。
- 回退渲染失败 → 该页转换失败；AUTO 模式下无进一步兜底，返回错误。

### 3.7 文档级信息

- 页面几何：页数、每页显示边界与尺寸（含旋转后的宽高）。
- 元数据：标题、作者、主题、关键词、创建者、创建时间等（映射到 OFD `DocInfo`，P5）。
- 书签：`fz_load_outline` → OFD 大纲（P5）。
- 链接：`fz_load_links` → OFD 链接注释（P5，可选）。
- 注释与表单外观：通过 `fz_run_page` 的绘制事件自然进入视觉输出（压平），不保留交互结构。

## 4. 可选扩展（本期不做）

1. **注册为 `fz_document_writer`**：把 OFD 写出包装成 MuPDF 的文档写出器，使 `mutool convert` 可以直接输出 OFD。收益是命令行集成；代价是可能依赖 MuPDF 内部注册机制。列为 P6 可选（D-11）。
2. **OFD 输入 handler**：通过 `fz_register_document_handler` 外挂 OFD 读取/渲染能力，可作为“同引擎参考渲染器”并顺带支持 OFD → PDF/PNG。工作量大（相当于用 C 重写 OFD 渲染器），不在本期范围（D-11）。

## 5. P0 技术验证清单

P0 的目标是用最小原型回答“能否稳定拿到所需数据并写出可打开的 OFD”。每项都要有可复现样本与结论记录。

| 编号 | 验证项 | 通过标准 |
|---|---|---|
| V-01 | 自定义 `fz_device` 能接收到 路径/文字/图片/裁剪/alpha/渐变/组/蒙版 事件，且顺序与 z 序一致 | 覆盖 20+ 样本的事件日志完整；无遗漏的视觉元素 |
| V-02 | 坐标换算：CropBox、`/Rotate` 90/180/270、缩放、混合页面尺寸 | 最小 OFD 在参考渲染器中与 PDF 渲染对齐，误差在抗锯齿范围内 |
| V-03 | 文本：逐字位置/前进量/字号/横竖排/连字在设备事件中可读取 | 中文、英文、竖排、连字样本可生成正确 `TextCode` |
| V-04 | 字体：取得内嵌 TTF/OTF 字体程序字节、内部字体名、ToUnicode 或 cmap 映射；无嵌入字体时取得可靠的字体名/族名并验证系统引用 | 至少 5 类字体（内嵌 TTF、CFF、未嵌入标准/中文字体、Type3、无 ToUnicode）有明确可取/不可取结论与替代方案；无 `FontFile` 的逻辑字体能被 OFDRW 与商业阅读器按预期匹配本机字体（宋体/黑体/仿宋/楷体/微软雅黑等） |
| V-05 | 字体轮廓化：将不可用字体的字形转为路径 | 视觉与原文一致（在阈值内），文本层按预期缺失 |
| V-06 | 图像：原始压缩流直通、SMask、ImageMask、CMYK JPEG、JBIG2/CCITT 扫描件 | 扫描件像素一致；异常编码有明确解码或回退路径 |
| V-07 | 渐变/Pattern/组/蒙版：识别各类事件并正确置回退标记 | 含混合/透明组的样本 100% 被识别，不会漏标导致静默错误 |
| V-08 | 最小 OFD 被 XSD 校验通过，并可被 OFDRW 与至少 2 个商业阅读器打开 | 无报错、无缺页、无乱码 |
| V-09 | 回退渲染：整页光栅化输出尺寸/旋转/背景正确 | 与 PDF 同分辨率渲染的像素差在抗锯齿范围内 |
| V-10 | 构建：MuPDF 静态库与自研 DLL 的 CRT/链接配置一致，输出单一 `OFDium.dll`（或明确必需的外部 DLL） | Release/Debug 均可构建运行，许可证声明齐备 |
| V-11 | 主参考渲染器 OFDRW（D-13）接入：最小 OFD（含嵌入字体与无 `FontFile` 的逻辑字体）的无头渲染流程、特性覆盖与输出稳定性；必要时评估辅助校验工具（zc310/ofd、ofd.js 等） | OFDRW 可稳定无头渲染并接入像素比对流程；记录逻辑字体在测试机的匹配结果与其不支持的特性，明确应对方式（固定字体环境、辅助工具或阅读器抽检） |
| V-12 | 文档级：加密 PDF 口令打开、损坏 PDF 修复打开、书签/链接读取 | 对应样本行为符合预期，错误码正确 |
| V-13 | 扫描件整页回退的“按原图固有分辨率”可行性（Q-07）：MuPDF 按原图有效 DPI 或像素尺寸渲染整页回退图，并与 `fallback_dpi` 比较质量、体积、耗时 | 给出可行性结论与建议默认值（是否自动取 `max(原图有效 DPI, fallback_dpi)`，受 `max_raster_pixels` 约束）；不通过则维持仅 DPI 控制 |

P0 结论汇总为 `docs/poc-report.md`（P0 结束后新增），并据此修订本设计与 04/06 文档。
