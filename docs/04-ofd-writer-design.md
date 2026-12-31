# 04 OFD 写出与映射设计

## 1. 规范依据与目标

- 依据：GB/T 33190-2016《电子文件存储与交换格式 版式文档》及其附录 A 的 XML Schema。
- 命名空间：`http://www.ofdspec.org/2016`，统一使用 `ofd:` 前缀并在各 XML 根节点声明。
- 输出声明：`<ofd:OFD DocType="OFD" Version="1.0" ...>`，不写签名、加密、附件、自定义标引、扩展。
- 输入：`model` 模块的 `PageIR`（页面毫米绝对坐标）与资源表；本模块不接触 MuPDF。
- 目标：输出结构合规、阅读器兼容、视觉保真、可复现、可归因的 OFD。

> 原则：**XML 元素名、属性名、元素顺序与取值约束一律以国标附录 A 的 XSD 为准**。本文出现的是设计层映射，不替代 XSD；P0/P1 必须以 XSD 校验每个生成文件。

## 2. 包结构与生成文件

```
<output>.ofd (ZIP)
├─ OFD.xml                          包入口：DocInfo + DocRoot
└─ Doc_0/
   ├─ Document.xml                  文档根：CommonData（MaxUnitID/PageArea/DocumentRes）+ Pages
   ├─ DocumentRes.xml               文档资源索引：Fonts、MultiMedias 等
   ├─ Pages/
   │  ├─ Page_0/Content.xml         第 1 页内容
   │  └─ ...
   └─ Res/
      ├─ font_0.ttf                 嵌入字体（文件名由库分配）
      ├─ image_0.png                图片资源（文件名由库分配）
      └─ ...
```

| 文件 | 内容要点 |
|---|---|
| `OFD.xml` | `OFD` 根（`DocType="OFD"`、`Version="1.0"`）→ `DocBody` → `DocInfo`（`DocID` 等元数据）与 `DocRoot`（`Doc_0/Document.xml`） |
| `Document.xml` | `CommonData`：`MaxUnitID`、`PageArea/PhysicalBox`（文档默认页面尺寸）、`DocumentRes`（`DocumentRes.xml`）；`Pages`：按输出顺序的 `Page`（`ID`、`BaseLoc="Pages/Page_N/Content.xml"`） |
| `DocumentRes.xml` | 文档级资源：`Fonts/Font`（含 `FontFile`）、`MultiMedias/MultiMedia`（图片），必要时含 `ColorSpaces`、`DrawParams` |
| `Pages/Page_N/Content.xml` | `Page` → `Area/PhysicalBox`（本页尺寸，支持不同页面尺寸）→ `Content` → `Layer`（`Type="Body"`）→ 各图元对象，顺序即 z 序 |
| `Res/*` | 字体与图片二进制资源 |

约定：

- 资源全部放在**文档级** `DocumentRes.xml`，不使用 `PublicRes.xml` 与页级 `PageRes.xml`（减少文件与跨页资源重复；若未来超多页场景出现文档级资源索引膨胀，再引入页级资源，不影响图元结构）。
- 不生成 TemplatePage：所有可见内容直接写入页面 Body 图层。
- 包内文件名固定、由库生成，只使用字母、数字、下划线、点、正斜杠，禁止路径穿越；资源扩展名与实际编码一致。
- 不写 ZIP 额外字段与目录项；条目顺序固定（见第 9 节）。

## 3. ID、资源池与文档级清单

### 3.1 ID 分配

- 文档内所有对象与资源共用一个**单调递增 ID 分配器**（`uint64` 内部计数，输出为规范要求的无符号整数字符串），最终 `MaxUnitID` 等于已分配的最大 ID。
- 分配规则确定性：按“文档级固定对象 → 逐页图元（按 z 序）→ 逐页登记资源（按首次使用顺序）”进行；不用随机 UUID。
- 页内对象、图层、资源均不得出现 0 或重复 ID；P1 单测覆盖 ID 唯一性与 `MaxUnitID` 一致性。
- OFD 的 `ID` 与业务对象 ID（IR 中的引用）无关，映射只在 writer 内部维护。

### 3.2 资源池与去重

| 资源 | 去重键 | 资源 ID 登记位置 | 说明 |
|---|---|---|---|
| 字体 | 嵌入字体：最终字体字节哈希 + 字体名；逻辑字体：规范化后的字体名/族名/标志组合 | `DocumentRes.xml` 的 `Fonts/Font` | 同一嵌入字体或同一逻辑字体定义在多页只登记一次；替换字体按“源字体 → 目标字体”映射复用 |
| 图片 | 最终输出字节哈希 + 编码格式 | `DocumentRes.xml` 的 `MultiMedias/MultiMedia` | JPEG 直通与 PNG 重编码结果字节不同，不混用 |
| DrawParam（如使用） | 规范化后的属性组合 | `DrawParams` | 可选优化，P2 视体积决定 |
| 颜色空间 | 色彩空间类型 + 参数 | `ColorSpaces` | CMYK/ICC 等按需登记 |

- 资源登记必须发生在引用它的 `Content.xml` 写出之前（或至少保证收尾的 `DocumentRes.xml` 包含全部被引用资源）。
- 资源池支持**检查点回滚**：AUTO 模式下某页矢量写出失败转回退时，恢复到该页开始前的资源池大小与 ID 计数状态（或允许保留无害的未引用资源并统一重编号，二选一在实现时固定，优先回滚以保持确定性）。
- 强制不变量：`DocumentRes.xml` 中不出现未被任何页面引用的资源；被引用的资源必须存在且可读。

### 3.3 元数据（DocInfo）

- 字段映射：PDF 元数据（标题、作者、主题、关键词、创建器、创建/修改时间等）在 P5 映射到 `DocInfo` 对应字段；缺失时不写空元素。
- `DocID`：由输入内容与选项确定性派生（如内容哈希的规范化十六进制），同一输入重复转换得到相同值（D-10）；若调用方未来需要随机 ID，再加选项。
- 默认不写“当前时间”；需要时间字段时仅使用源文档元数据中的时间，或未来显式选项开启。

## 4. 坐标与页面

- IR 的页面毫米绝对坐标 → OFD 页面坐标：原点左上、Y 向下、单位毫米，与规范一致；writer **不再做 pt→mm 或 Y 翻转**（这些已在捕获阶段完成）。
- 每页 `Area/PhysicalBox` 写 `0 0 W H`（W/H 为毫米，保留足够小数位，如 3–4 位；不写科学计数法）。文档级 `CommonData/PageArea/PhysicalBox` 取第一页尺寸（当选中页面尺寸不一时，每页以自己的 `Area/PhysicalBox` 为准，P0 需验证阅读器对逐页尺寸覆盖的支持）。
- 数值格式化统一：小数点为 `.`、无千分位、固定精度、去除 `-0`；所有几何值做有限性检查（NaN/Inf 视为内部错误）。
- **几何策略**：
  - 路径、图片、渐变、裁剪区域：在 IR 中已是页面绝对毫米坐标，writer 以“烘焙后的页面坐标”写入（不依赖 CTM，降低 OFD CTM 语义叠加出错的风险）；`Boundary` = 几何外接矩形（`x y w h`，mm）。
  - 文字：字形原点为页面绝对坐标；writer 以文本对象的局部坐标（相对 `Boundary` 左上角）写 `TextCode X/Y` 与逐字 `DeltaX/DeltaY`；当基线相对页面有旋转/倾斜时，用 `TextObject` 的 `CTM` 表达旋转，未旋转时省略 CTM。
  - 图片：`Boundary` 为放置区域（页面坐标、轴对齐时）；若原始放置带旋转/翻转，则用 `Boundary`（图像固有宽高，单位换算为 mm）+ `CTM` 表达，或统一写成轴对齐外接框 + `CTM`。具体形式在 P0 用“旋转图片/镜像图片”样本对照参考渲染器验证后固定。

## 5. 对象映射规则

### 5.1 路径（PathObject）

- 路径命令：IR 的 `M/L/B/C` 直接映射为 `AbbreviatedData` 的 `M/L/B/C`；若出现二次曲线 `Q` 按规范写 `Q`；圆弧由捕获阶段转成三次贝塞尔或使用 `A`（P0 决定，优先转 `B` 降低阅读器兼容风险）。命令数值使用页面毫米坐标。
- 样式属性：填充/描边开关、填充颜色与 Alpha、描边颜色与 Alpha、线宽（按 CTM 缩放后的页面毫米值）、线帽、连接、斜接限制、虚线数组与相位；可通过图元属性或 `DrawParam` 表达，P1 先直接写在图元属性上，属性名以 XSD 为准。
- 填充规则（非零/奇偶）：映射为 OFD 对应属性；若 OFD 无法表达则对路径做几何处理或回退整页。
- `Boundary` 必填，取路径几何外接框；对纯描边对象是否把线宽计入 Boundary，以规范与参考渲染器实测为准（列入 P0）。

### 5.2 裁剪（Clips）

- 捕获阶段已把裁剪栈快照为每个图元的 `clips[]`。若只有一个普通路径裁剪：映射为一个 Clip（Area 为路径或区域），坐标按页面毫米。
- 多个裁剪取交集：按规范 `Clips` 语义把每个裁剪表达为 `Clip`，并利用规范允许的“Clip 内多个 Area 取并集”处理“裁剪是裁剪区并集”的情况。
- 以下情况 v1 直接回退整页：描边裁剪（需把描边转为填充区域）、文字裁剪、图片裁剪、裁剪路径本身含曲线退化或过于复杂。原因码：`STROKE_CLIP`、`TEXT_CLIP`、`IMAGE_CLIP`、`COMPLEX_CLIP`。
- 裁剪是否随图元 CTM 变换的语义陷阱（`TransFlag` 等）必须在 P0 验证并写成固定规则 + 单测。

### 5.3 文字（TextObject / TextCode）

- 一个 `TextOp` 对应一个 `TextObject`（同一基线、同一字体、同一样式的连续字形）；`Boundary` 为该组字形外接框（mm）。
- 属性：`Font` 指向字体资源 ID；`Size` 为字号（mm，`pt × 25.4 / 72`）；填充/描边颜色与 Alpha；`Weight`/斜体等由字体元数据决定是否写；`Alpha` 显式写出（见 5.6）。
- `TextCode`：
  - `X`、`Y`：首字形原点相对 `Boundary` 左上角的位置（mm）；
  - `DeltaX`：相邻字形原点在 X 方向的前进量序列；`DeltaY` 用于竖排或基线变化；
  - 支持规范的 `g N v` 重复压缩（可选优化，先正确后压缩；压缩器需单测）；
  - 多个 `TextCode` 用于同一对象内换行/不连续位置（按需）。
- 文本转义：按规范对空格及特殊字符进行转义，禁止输出非法 XML 控制字符；文本内容统一 UTF-8（IR 内部为 Unicode 码点）。
- 方向：水平文字默认；竖排使用 `wmode` 与 `ReadDirection/CharDirection`、`DeltaY`；旋转文字用 `CTM`（旋转角来自捕获到的基线方向）。复杂竖排/双向文字样本列入 P0 验证；无法保证正确时走字体/轮廓回退并记录。
- 字形与字符非一一对应（连字、组合字符）：使用 `CGTransform`/`Glyphs` 表达“多个字符对应同一字形”等关系（GB/T 33190-2016 第 11.4 节）；P0 用 `fi` 连字样本验证“显示、复制、检索”三者一致。

### 5.4 字体资源（Font）

- `Font` 资源字段（以 XSD 为准）：`ID`、`FontName`（嵌入字体时**必须等于嵌入字体文件内部的实际字体名/PostScript 名**；逻辑字体时必须与阅读器识别用的字体名一致）、`FamilyName`、`FontFile`（相对本资源的路径，如 `Res/font_0.ttf`；**可选**：省略即不嵌入字体）等。
- **两种字体形态**：OFD 标准既支持嵌入字体（带 `FontFile`，文件自包含），也支持不嵌入的“逻辑字体”（只写字体名/族名，阅读器在本机查找字体，找不到则自行替换）。逻辑字体体积最小、在装有相同字体的环境中与源 PDF 表现一致，但跨机器/跨系统/跨阅读器的外观不可控。
- 策略执行（由 `ofd` 的字体策略组件按 `font_policy` 决定，逐字体写入报告）：

| 优先级 | 条件 | 处理 | 报告记录 |
|---|---|---|---|
| 1 | 源 PDF 有可复用的嵌入字体程序（TTF/OTF），且许可/标志允许嵌入 | 嵌入字体：直接复用或按 P3 能力子集化后嵌入；`FontName` 取字体文件内部名 | `strategy: "embedded"`，可选 `subset: true` |
| 2 | 源 PDF 未嵌入字体 | **系统字体引用（D-17，`AUTO` 默认）**：写逻辑字体资源（`FontName`/`FamilyName` 等，不写 `FontFile`），由阅读器匹配本机字体、缺失时自行替换；字形位置仍按源 PDF 逐字 `DeltaX` 保持 | `strategy: "system_reference"`，告警 `FONT_SYSTEM_REFERENCE`（依赖阅读环境） |
| 3 | 嵌入字体存在但不可用/无法取得且无可靠字体名（如 Type3），或调用方显式选择 `PREFER_TEXT` 替换 | 替换字体：使用随库分发的开源字体并嵌入，需覆盖所需字符；字形位置仍按源 PDF 逐字 `DeltaX` 保持 | `strategy: "substituted"`，告警 `FONT_SUBSTITUTED` |
| 4 | 不可嵌入且替换不可行，或调用方显式选择 `PREFER_VISUAL` 轮廓化 | 将本组文字字形轮廓化为 `PathOp`（视觉保持，文本层丢失） | `strategy: "outlined"`，告警 `FONT_OUTLINED` |

- **默认策略（`AUTO`，D-17）**：源有嵌入则嵌入，没有则系统字体引用。系统引用不改变源 PDF 依赖本机字体的性质——在装有相同字体的环境中与源文档表现一致；在缺字体环境或不同阅读器中，外观由阅读器的替代策略决定。转换器不因系统字体缺失而回退或报错，但必须输出 `FONT_SYSTEM_REFERENCE` 并计入报告。
- **逻辑字体名的规范化**：由 `engine` 提供源字体名/族名/标志位；`ofd` 去掉子集前缀、按需处理常见别名（如 Base14 字体到常见系统字体的名称映射、中西文字体名差异）后写入 `FontName`/`FamilyName`。目标阅读器与 OFDRW 对逻辑字体的名称匹配行为在 P0/P3 实测后固化映射表；无法确定任何可识别名称时才进入替换/轮廓化/回退。
- **策略差异**：`PREFER_TEXT` 对无法嵌入的字体优先替换为内置开源字体并嵌入（保留文本层且自包含），无合适替换时退回系统引用；`PREFER_VISUAL` 对无法嵌入的字体优先轮廓化；`AUTO` 按上表（D-17）。任何策略都不允许输出“错误字符”或让文字缺字。
- **系统字体引用对验收的影响**：参考渲染器与多阅读器测试环境的字体清单是基线的一部分（见 06 文档）；测试机必须安装源文档依赖的常见字体，否则像素差异应归因于环境而非转换缺陷。
- 嵌入字体字节来源与许可：只嵌入源文档中已嵌入的字体或随库分发的开源字体；不从系统字体目录随意抓取商业字体（避免再分发许可问题）。
- 子集化（P3）：优先对 TrueType/OpenType 子集化并保留字形 ID 映射；实现前先以整字体嵌入跑通正确性基线，子集化作为体积优化，必须通过文本抽取与像素回归后才默认开启。
- 替换字体的选择（仅 `PREFER_TEXT` 或兜底使用）：建立“源字体名/族名/标志位 → 内置开源字体”的映射表（如宋体/黑体/楷体/仿宋类映射到思源/Noto 对应字体），记录映射依据；字体族信息不足时选择通用正文/标题字体。

### 5.5 图片（ImageObject / MultiMedia）

- 资源：`DocumentRes.xml` 的 `MultiMedias/MultiMedia` 登记 `ID` 与 `MediaFile`（如 `Res/image_0.png`）；`ImageObject` 通过 `ResourceID` 引用，`Boundary` 为放置区域，必要时附带 `CTM`。
- 编码策略：
  - JPEG 压缩流可直通且阅读器兼容：保留原始 JPEG 字节（不重编码）；
  - 其余情况解码为 pixmap 后输出 PNG（无损，支持 alpha）；照片类大图在 `fallback_format=JPEG` 且非回退页时是否重编码由选项/策略决定，默认对源图与扫描件优先无损；
  - JBIG2/CCITT 扫描图或无损需求：解码后 PNG；文件体积可能显著增大，在报告中记录 `IMAGE_REENCODED`（信息级）与体积变化。
- 掩码与透明：SMask 合并为 PNG alpha；`ImageMask` 用填充色 + alpha 合成 PNG（或等价表达）；无法处理时整页回退。
- 色彩：保留 Gray/RGB/CMYK（OFD 支持的颜色空间直接写）；ICC/Indexed/专色等转 RGB 并记录 `COLOR_CONVERTED`；CMYK JPEG 的 Adobe 反转需验证。
- `Alpha` 显式写出；不写 `Border`（除非源 PDF 的图片边框在视觉上是内容的一部分，P2 评估）。

### 5.6 颜色与透明度

- 颜色：IR 中为颜色空间类型 + 分量（0–1 或 0–255，实现时统一约定）+ Alpha。writer 输出为 OFD 对应的 Gray/RGB/CMYK 值；每个图元的效果属性（填充/描边/文字颜色）都附带颜色与透明度信息。
- Alpha：
  - 图元层与颜色层都可能有透明度；IR 中分别记录，writer 按规范写到对应位置。
  - **显式写出每个图元的 Alpha**（含 255），规避规范默认值与阅读器实际行为不一致的歧义；P0 在参考渲染器与商业阅读器上验证 alpha=255 与 alpha<255 的显示。
- 颜色空间资源（如需要）：CMYK 或 ICC 转换时按 XSD 选择合适类型；无法保证一致时优先转换到 RGB 并记录。

### 5.7 渐变与图案

- 轴向/径向渐变：由 `ShadingOp` 映射为 OFD 渐变资源（按 XSD 的实际元素名）：
  - PDF 渐变的函数（指数/拼接函数）离散化为有限个色标（Segment/stop）；色标数量与插值方式由 P0/P4 的像素对比确定上限；
  - `Extend`、映射模式、颜色空间按语义映射；径向渐变的椭圆/旋转参数如果 OFD 无法等价表达且误差超阈值，则整页回退；
  - 渐变作为图元填充时，准确的支持形态（PathObject 配合渐变？或独立着色元素）以 XSD 与参考实现为准，P0 验证。
- 网格渐变（Gouraud/LaGouraud）：P4 评估，无法精确映射则回退 `MESH_SHADING`。
- Pattern（平铺图案）：v1 标记 `PATTERN` 整页回退；P4 再评估用 OFD Pattern 资源或展开平铺。

### 5.8 组、蒙版、混合

- 普通组（blend=Normal、alpha=1、非隔离、非挖空）：压平为组内顺序图元。
- 含混合模式、非 1 的组透明度、隔离组、挖空组的 `begin_group/end_group`：`BLEND_MODE` / `GROUP_TRANSPARENCY`，AUTO 下整页回退。
- 软蒙版（`begin_mask/end_mask`）：`SOFT_MASK`，整页回退。
- 不允许“把透明组当普通组压平后不记录”，这会导致视觉错误且不可发现。

### 5.9 其他结构

| 项 | 处理 | 阶段 |
|---|---|---|
| 图层（OCG） | 压平进 Body 图层，按默认可见性；不保留图层开关 | P1 |
| 注释/表单外观 | 由 `fz_run_page` 视觉压平进页面图元；不保留交互 | P1 |
| 超链接 | `fz_load_links` → OFD 链接类注释（可选） | P5 |
| 书签/大纲 | `fz_load_outline` → OFD 大纲节点（可选） | P5 |
| 源元数据 | 映射到 `DocInfo` | P5 |
| 签名/附件/脚本/多媒体 | 不保留（签名失效需在调用方文档中说明） | 非目标 |

## 6. 扫描件转换策略

1. 判定：页面事件只有整页图片（可能带裁剪/小偏移/隐藏 OCR 文字被忽略）时按“图像页”正常处理，不做回退标记。
2. 路径选择（优先级从高到低）：
   - 原始 JPEG 流直通（字节不变，无重编码）；
   - 原始像素无损解码（MuPDF 解码）→ PNG 编码（无 alpha 时也可用灰度 PNG）；像素值不变，色彩空间按第 5.5 节；
   - 无法可靠提取/拼装（多图复杂掩码、裁剪、异常色彩空间）→ 整页回退渲染（`AUTO`），按 `fallback_dpi` 渲染；如原图固有分辨率高于 DPI，可考虑按原像素尺寸渲染（P0 验证 MuPDF 是否支持按原图分辨率/最近邻渲染，避免不必要的重采样）。
3. 不修改原始像素、不做锐化/去噪/OCR；不添加文本层。
4. 报告：`mode: "vector"`（正常图像对象输出），并记录 `scan_page: true`、源图编码、是否直通/重编码；若走整页回退则 `mode: "raster_fallback"` 并记录原因。

## 7. 回退判定与原因码

### 7.1 判定流程（planner）

```
捕获得到 PageIR + feature_flags + stats
  ├─ mode == RASTER → raster_forced
  ├─ 命中任一“必须回退”特性 → raster_fallback（原因 = 对应特性码）
  ├─ stats 超预算（ops/复杂度） → raster_fallback（PAGE_BUDGET_EXCEEDED）
  ├─ mode == VECTOR_ONLY 且命中回退 → 返回 UNSUPPORTED_FEATURE（带原因码与页号）
  └─ 否则 → vector；写出阶段若失败（AUTO）→ 回滚本页并转 raster_fallback（VECTOR_WRITE_FAILED）
```

### 7.2 原因码表（稳定字符串，供报告与日志使用）

| 类别 | 代码 | 含义 | AUTO 行为 |
|---|---|---|---|
| 图形状态 | `BLEND_MODE` | 非 Normal 混合模式 | 回退 |
| 图形状态 | `GROUP_TRANSPARENCY` | 透明组/隔离组/挖空组/组 alpha≠1 | 回退 |
| 图形状态 | `SOFT_MASK` | 亮度或 alpha 软蒙版 | 回退 |
| 图形状态 | `PATTERN` | 平铺图案 | 回退 |
| 图形状态 | `MESH_SHADING` | 网格/函数着色无法映射 | 回退 |
| 裁剪 | `STROKE_CLIP` / `TEXT_CLIP` / `IMAGE_CLIP` / `COMPLEX_CLIP` | 复杂裁剪 | 回退 |
| 预算 | `PAGE_BUDGET_EXCEEDED` | 图元数/复杂度超限 | 回退 |
| 预算 | `RASTER_DPI_CLAMPED` | 回退 DPI 因像素预算被降低 | 告警（非回退） |
| 写出 | `VECTOR_WRITE_FAILED` | AUTO 下矢量写出异常后改回退 | 回退 |
| 环境 | `RASTER_RENDER_FAILED` | 回退渲染失败 | 转换失败 |
| 字体 | `FONT_SYSTEM_REFERENCE` | 字体未嵌入，写逻辑字体引用系统字体（默认行为，D-17） | 告警（非回退，记录环境依赖） |
| 字体 | `FONT_PROGRAM_UNUSABLE` | 源嵌入字体程序无法取出/不可用，转系统引用或轮廓化 | 告警（非回退） |
| 字体 | `FONT_SUBSTITUTED` | 字体被替换为随库开源字体（`PREFER_TEXT` 或兜底） | 告警（非回退） |
| 字体 | `FONT_OUTLINED` | 字体被轮廓化 | 告警（非回退，文本层丢失） |
| 字体 | `UNICODE_UNMAPPED` | 字形无法可靠映射 Unicode | 告警（配合轮廓化） |
| 图像 | `IMAGE_REENCODED` | 图像被重编码（非直通） | 信息/告警（非回退） |
| 图像 | `IMAGE_DECODE_FALLBACK` | 图像无法直通/解码，改由整页回退或其他路径 | 告警或回退 |
| 颜色 | `COLOR_CONVERTED` | 色彩空间被转换（如 ICC→RGB） | 告警（非回退） |
| 结构 | `LAYERS_FLATTENED` | OCG 图层被压平 | 信息 |
| 结构 | `ANNOTATION_FLATTENED` | 注释外观被压平 | 信息 |
| 未知 | `UNSUPPORTED_EVENT` | 未知设备事件/无法识别的输入特征 | 回退 |

> 代码集合在实现时集中在 `model/reason_codes`，新增必须同步更新本表与报告契约测试。告警类（非回退）与回退类严格区分。

## 8. XML 与 ZIP 写出约束

- XML 1.0、UTF-8（无 BOM）；每个文件以 `<?xml version="1.0" encoding="UTF-8"?>` 开头；根节点声明 `xmlns:ofd="http://www.ofdspec.org/2016"`；元素均带 `ofd:` 前缀；不带命名空间的属性（规范要求）不加前缀。
- 元素顺序严格遵循 XSD 的 `sequence`；可选元素缺省时不写空标签；数值、日期、布尔值按 XSD 类型格式化。
- XML 特殊字符（`& < > " '`）按上下文转义；文本内容额外执行 OFD 的 TextCode 转义规则；非法控制字符在捕获阶段清理或触发回退。
- ZIP：DEFLATE 压缩（已压缩的 JPEG 也可存储，按体积策略）；条目名 UTF-8、正斜杠、无前导斜杠、无重复；不写目录条目；先写资源与页面，最后写 `DocumentRes.xml`、`Document.xml`、`OFD.xml`（ZIP 中央目录顺序合理即可，内容顺序以固定为原则）。
- 所有出包文件在集成测试中通过 XSD 校验；同时检查：无未引用资源、无重复 ID、每页 `BaseLoc` 可解析、所有相对路径大小写与条目一致。
- 输出写入策略：页面 `Content.xml` 边生成边写入 ZIP；`DocumentRes.xml`、`Document.xml`、`OFD.xml` 在收尾阶段根据已登记的资源/页面写出。若失败或取消，临时输出整体丢弃（D-12）。

## 9. 确定性与可复现

- 不写当前时间、随机数、进程 ID、临时路径进 OFD 内容；`DocID` 由输入与选项派生。
- 资源/对象/页面命名与 ID 只由输入与选项决定；哈希去重使用确定性哈希算法（如 SHA-256 截断或完整十六进制）。
- ZIP 条目时间戳固定（如 1980-01-01 00:00:00），避免同一内容因时间不同导致文件字节不同。
- 测试提供“相同输入 + 相同选项 → OFD 字节一致”的回归用例（例外：源元数据或显式开启的时间选项）。

## 10. 演进方向（不在 v1 承诺）

- 区域/对象级局部回退（依赖组边界与包围盒隔离渲染）；
- Pattern、网格渐变、软蒙版/混合组的原生或近似表达；
- 字体子集化的默认开启与体积优化；
- 页级资源索引（`PageRes.xml`）以应对超大页数文档；
- TemplatePage 复用、图层（Layer）与 OCG 映射、链接/书签/元数据完善；
- 为将来的 OFD 签章/加密留出包级挂接点（v1 不实现）。
