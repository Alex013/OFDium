# 04 OFD 写出与映射设计

## 1. 规范依据与目标

- 依据：GB/T 33190-2016《电子文件存储与交换格式 版式文档》及其附录 A 的 XML Schema。规范原文（用户提供）保存在仓库 `references/GBT-33190-2016.pdf`，检索用提取文本为 `references/GBT-33190-2016.txt`。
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
   ├─ Document.xml                  文档根：CommonData（MaxUnitID/PageArea/PublicRes/DocumentRes）+ Pages
   ├─ PublicRes.xml                 公共资源：Fonts（嵌入/逻辑字体）、ColorSpaces
   ├─ DocumentRes.xml               文档资源：MultiMedias（图片）、DrawParams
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
| `Document.xml` | `CommonData`：`MaxUnitID`、`PageArea/PhysicalBox`（文档默认页面尺寸）、`PublicRes`（`PublicRes.xml`）、`DocumentRes`（`DocumentRes.xml`）；`Pages`：按输出顺序的 `Page`（`ID`、`BaseLoc="Pages/Page_N/Content.xml"`） |
| `PublicRes.xml` | 公共资源：`Fonts/Font`（嵌入字体带子元素 `<ofd:FontFile>`；逻辑字体不带）、颜色空间 `ColorSpaces`（按需） |
| `DocumentRes.xml` | 文档资源：`MultiMedias/MultiMedia`（`Type="Image"`、`Format`，子元素 `<ofd:MediaFile>`）、`DrawParams`（按需） |
| `Pages/Page_N/Content.xml` | `Page` → `Area/PhysicalBox`（本页尺寸，支持不同页面尺寸）→ `Content` → `Layer`（`Type="Body"`）→ 各图元对象，顺序即 z 序 |
| `Res/*` | 字体与图片二进制资源 |

约定：

- 按标准表 6 的建议分文件：**字体与颜色空间放公共资源 `PublicRes.xml`**（“字型和颜色空间等宜在公共资源文件中描述”），**图片（多媒体）与绘制参数放 `DocumentRes.xml`**（“绘制参数、多媒体和矢量图像等宜在文档资源文件中描述”）；不使用页级 `PageRes.xml`。资源 ID 仍由文档级统一分配器分配（同一文档内唯一）。
- 资源文件根节点带 `BaseLoc="Res"`，资源内路径相对 `BaseLoc`（例如 `<ofd:FontFile>font_0.ttf</ofd:FontFile>`、`<ofd:MediaFile>image_0.png</ofd:MediaFile>`），对应包内 `Doc_0/Res/` 下文件。
- **P0 实测修正**：`MediaFile` 与 `FontFile` 都是**子元素**而不是属性（XSD `CT_MultiMedia` 的 `xs:sequence` 与 `CT_Font` 的 `xs:sequence` 均如此）。P0 中曾把 `MediaFile` 写成属性，OFDRW 静默忽略资源导致整页空白；改为 `<ofd:MediaFile>image_0.jpg</ofd:MediaFile>` 后渲染正常。P1 实现字体嵌入时必须写 `<ofd:FontFile>` 子元素。
- 原理由“全部放 DocumentRes 减少文件”不再采用：标准推荐的分法更利于阅读器与后续资源复用；资源池仍只有一个，只按资源类别输出到对应文件。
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
| 字体 | 嵌入字体：最终字体字节哈希 + 字体名；逻辑字体：规范化后的字体名/族名/标志组合 | `PublicRes.xml` 的 `Fonts/Font` | 同一嵌入字体或同一逻辑字体定义在多页只登记一次；替换字体按“源字体 → 目标字体”映射复用 |
| 图片 | 最终输出字节哈希 + 编码格式 | `DocumentRes.xml` 的 `MultiMedias/MultiMedia` | JPEG 直通与 PNG 重编码结果字节不同，不混用 |
| DrawParam（如使用） | 规范化后的属性组合 | `DocumentRes.xml` 的 `DrawParams` | 可选优化，P2 视体积决定 |
| 颜色空间 | 色彩空间类型 + 参数 | `PublicRes.xml` 的 `ColorSpaces` | CMYK/ICC 等按需登记 |

- 资源登记必须发生在引用它的 `Content.xml` 写出之前（或至少保证收尾的 `PublicRes.xml` / `DocumentRes.xml` 包含全部被引用资源）。
- 资源池支持**检查点回滚**：AUTO 模式下某页矢量写出失败转回退时，恢复到该页开始前的资源池大小与 ID 计数状态（或允许保留无害的未引用资源并统一重编号，二选一在实现时固定，优先回滚以保持确定性）。
- 强制不变量：`PublicRes.xml` 与 `DocumentRes.xml` 中不出现未被任何页面引用的资源；被引用的资源必须存在且可读。
- **P2 实现方式**：每页捕获后、加入 `output_pages` 前先调用 `ofd::preflight_page` 做等价轻量校验（D-57：裁剪节点/引用、路径命令与所有写出数值的有限性和范围；不再完整序列化页面 XML，避免与 `add_page` 重复序列化）；失败时该页尚未登记任何资源/ID，等价于页级资源回滚，随后按 `VECTOR_WRITE_FAILED` 改走整页光栅回退（`AUTO`）或返回 `UNSUPPORTED_FEATURE`（`VECTOR_ONLY`）。最终 `build_ofd` 只处理已通过预检的页。

### 3.3 元数据（DocInfo）

- 字段映射：PDF 元数据（标题、作者、主题、关键词、创建器、创建/修改时间等）在 P5 映射到 `DocInfo` 对应字段；缺失时不写空元素。
- `DocID`：标准中为可选字段（“采用 UUID 算法生成的由 32 个字符组成的文件标识”）。若写入，使用 32 位十六进制 UUID 字符串，默认采用基于输入内容与选项的确定性 UUID 派生（保证可复现，D-10）；省略该字段同样合规；若未来需要随机或调用方指定 ID，再加选项。
- 默认不写“当前时间”；需要时间字段时仅使用源文档元数据中的时间，或未来显式选项开启。

## 4. 坐标与页面

- IR 的页面毫米绝对坐标 → OFD 页面坐标：原点左上、Y 向下、单位毫米，与规范一致；writer **不再做 pt→mm 或 Y 翻转**（这些已在捕获阶段完成）。
- 每页 `Area/PhysicalBox` 写 `0 0 W H`（W/H 为毫米，保留足够小数位，如 3–4 位；不写科学计数法）。文档级 `CommonData/PageArea/PhysicalBox` 取第一页尺寸（当选中页面尺寸不一时，每页以自己的 `Area/PhysicalBox` 为准，P0 需验证阅读器对逐页尺寸覆盖的支持）。
- 数值格式化统一：小数点为 `.`、无千分位、固定精度、去除 `-0`；所有几何值做有限性检查（NaN/Inf 视为内部错误）。
- **几何策略**：
  - 路径、图片、渐变、裁剪区域：在 IR 中已是页面绝对毫米坐标，writer 以“烘焙后的页面坐标”写入（不依赖 CTM，降低 OFD CTM 语义叠加出错的风险）；`Boundary` = 几何外接矩形（`x y w h`，mm），位于当前坐标系（页面坐标）。**注意：规范表 34 规定图元绘制超出 `Boundary` 的部分会被裁剪**，因此 `Boundary` 必须覆盖完整可见范围：描边对象要计入线宽、端点与斜接的外扩，不能只取路径几何外接框。
  - 文字：字形原点为页面绝对坐标；writer 以文本对象的局部坐标（相对 `Boundary` 左上角）写 `TextCode X/Y` 与逐字 `DeltaX/DeltaY`；当基线相对页面有旋转/倾斜时，用 `TextObject` 的 `CTM` 表达旋转，未旋转时省略 CTM。
  - 图片：`Boundary` 为放置区域（页面坐标、轴对齐时）；若原始放置带旋转/翻转，则用 `Boundary`（图像固有宽高，单位换算为 mm）+ `CTM` 表达，或统一写成轴对齐外接框 + `CTM`。具体形式在 P0 用“旋转图片/镜像图片”样本对照参考渲染器验证后固定。

## 5. 对象映射规则

### 5.1 路径（PathObject）

- 路径命令：标准表 36 定义 `S`（子路径起点）、`M`、`L`、`Q`（二次贝塞尔）、`B`（三次贝塞尔）、`A`（圆弧）、`C`（闭合）。IR 的 `M/L/B/C/Q` 直接映射；PDF 的圆弧/曲线在捕获阶段可转为三次贝塞尔 `B`（优先，兼容性风险低），或按规范写 `A`（P0 决定）。
- **路径坐标属于对象空间**（规范 8.1.4）：`AbbreviatedData` 中的坐标以该对象 `Boundary` 的左上角为原点、单位毫米，不是页面绝对坐标。写出路径时必须把 IR 的页面毫米坐标减去 `Boundary.x / Boundary.y`（`Boundary` 使用页面坐标）。**P0 实测教训**：原型最初把页面绝对坐标直接写进 `AbbreviatedData`，导致路径整体偏移到 `Boundary` 之外被裁剪——文字下划线（6 个细长填充矩形）全部不可见；修正为对象空间局部坐标后恢复正常。裁剪区 `Clips` 数据同样相对于 `Boundary`（见 5.2 节）。
- 样式属性：`Stroke`（默认 `true`）、`Fill`（默认 `false`）、`FillColor`（默认透明色）、`StrokeColor`（默认黑色）、`Rule`、线宽 `LineWidth`（默认 0.353，按 CTM 缩放后的页面毫米值）、`Cap`（`Butt`/`Round`/`Square`，默认 `Butt`）、`Join`（`Miter`/`Round`/`Bevel`，默认 `Miter`）、`MiterLimit`（默认 4.234）、`DashPattern`、`DashOffset`；可通过图元属性或 `DrawParam` 表达，P1 先直接写在图元属性上，注意显式写出与默认值不同的项（例如只填充不描边时必须写 `Stroke="false"`）。
- 填充规则：使用 `Rule` 属性，取值为 `NonZero`（非零绕数，默认）或 `Even-Odd`（奇偶）；直接由 PDF 的 even-odd 标志映射，无需几何重算。
- `Boundary` 必填且会裁剪超出部分，取值规则见第 4 节（描边对象必须计入线宽/端点/斜接的外扩）。

### 5.2 裁剪（Clips）

- 标准语义（第 8.4 节、表 33、表 34、附录 A 的 `CT_Clip`）：`Clips` 是图元的子元素；多个 `Clip` 取**交集**；每个 `Clip` 由若干 `Area` 组成，`Area` 可以是 `Path` 或 `Text`，同一 `Clip` 内各 `Area` 取**并集**；**裁剪区数据采用对象空间坐标系，相对于被修饰图元的外接矩形**；`Area` 可带 `DrawParam`（线宽、连接、端点样式会影响裁剪结果）与 `CTM`。
- 捕获阶段用 `clip_set` 引用页内共享的裁剪父链，写出时按外到内读取（D-53）。写出时把 IR 的绝对毫米裁剪区域换算到对应图元的对象空间（相对 `Boundary`），按“Clip 交集 / Area 并集”组织，并正确处理 `Clip`/`Area` 的 CTM 语义；该换算在 P0 用参考渲染器验证并写成单测。
- **P0 增量实现约定**（已在 CMP 29 页与 Sifter 4 页上通过 zc310 strict 校验及 OFDRW/zc310 渲染比对）：每个活动裁剪路径写成一个 `<ofd:Clip><ofd:Area><ofd:Path .../></ofd:Area></ofd:Clip>`，`Clips` 上写 `TransFlag="false"`（裁剪坐标已是图元局部毫米坐标，不再叠加图元 CTM；与 zc310/ofd 输出一致）；裁剪 `Path` 的 `Boundary` 相对于被修饰图元的 `Boundary`（可为负值/超出图元），其 `AbbreviatedData` 再相对于裁剪 `Path` 自己的 `Boundary` 左上角，填充规则写 `Rule="Even-Odd"/"NonZero"`、`Stroke="false"`、`Fill="true"`。该写法在 OFDRW/zc310 与 MuPDF 渲染对比中一致，数科/福昕/WPS 兼容性仍需复核。
- **P2 增量实现**：
  - 偶奇裁剪路径（`W*`）在捕获阶段按轮廓包含深度重定向（偶数层正向、奇数层反向），以 `Rule="NonZero"` 写出；对参考渲染器忽略 `Clip/Area/Path@Rule="Even-Odd"` 的情况保持兼容，退化/零面积或无法归一化时显式回退 `COMPLEX_CLIP`。
  - 文字裁剪（`clip_text` / PDF `Tr=4/5` 的字形裁剪）在捕获阶段用 `fz_outline_glyph` 取字形轮廓并合并为路径裁剪区（`Rule="NonZero"`）；发送描边图案/渐变专用裁剪（`clip_stroke_text`）时仍显式回退 `STROKE_CLIP`。
  - 图片软蒙版裁剪（`clip_image_mask`，如 PDF 图像 `/SMask`）把透明度烘焙进后续图片 PNG 的 alpha；若裁剪区内出现绘制路径/文字，则无法逐像素裁剪，整页回退 `IMAGE_CLIP`。
  - 描边路径裁剪（`clip_stroke_path`，仅在描边图案/渐变时由 MuPDF 发出）保持显式整页回退 `STROKE_CLIP`，待 P4 以描边轮廓转填充或区域布尔实现。
  - 全部裁剪仍按“多个 `Clip` 交集、同一 `Clip` 内 `Area` 并集”编码；`tests/data/clip_complex.pdf` 覆盖多裁剪交集、偶奇归一化与裁剪区外图元。

### 5.3 文字（TextObject / TextCode）

- 一个 `TextOp` 对应一个 `TextObject`（同一基线、同一字体、同一样式的连续字形）；`Boundary` 为该组字形外接框（mm）。
- **描边文字（P0 增量）**：MuPDF 对 PDF `Tr=2`（填充+描边）会分别触发一次 `fill_text` 和一次 `stroke_text`；writer 分别写出填充 `TextObject`（`Fill="true"`）与描边 `TextObject`（`Stroke="true" Fill="false"`，带 `LineWidth`/`Cap`/`Join`/`MiterLimit`/`DashPattern`/`DashOffset`）。两者位置一致、绘制顺序按回调顺序，组合后等价于 PDF 的填充+描边效果；描边线宽单位换算为页面毫米。
- 属性：`Font` 指向字体资源 ID；`Size` 为字号（mm，`pt × 25.4 / 72`）；填充/描边颜色与 Alpha；`Weight`/斜体等由字体元数据决定是否写；`Alpha` 显式写出（见 5.6）。
- `TextCode`：
  - `X`、`Y`：首字形原点相对 `Boundary` 左上角的位置（mm）；
  - `DeltaX`：相邻字形原点在 X 方向的前进量序列；`DeltaY` 用于竖排或基线变化；
  - 支持规范的 `g N v` 重复压缩（可选优化，先正确后压缩；压缩器需单测）；
  - 多个 `TextCode` 用于同一对象内换行/不连续位置（按需）。
- 文本转义（规范表 45）：不在 XML 编码字符范围内的字符采用 `\` 加四位十六进制数转义；空格采用 XML 数字字符引用 `&#x20;`，解析后仍对应一个字符，避免破坏 `DeltaX` 对齐；字面反斜杠写作 `\005C`，回车写作 `\000D`；当 `TextCode` 仅作占位符使用（配合 `CGTransform`/`Glyphs`）时一律使用 `¤`（U+00A4）占位；禁止输出非法 XML 控制字符；文本内容统一 UTF-8（IR 内部为 Unicode 码点）。
- 方向：水平文字默认；竖排使用 `wmode` 与 `ReadDirection/CharDirection`、`DeltaY`；旋转文字用 `CTM`（旋转角来自捕获到的基线方向）。**P2 实现**：捕获阶段记录基线单位向量 `(dir_x, dir_y)`（来自 `fz_text_span.trm` 与页面 CTM 的乘积的 x 轴方向）；写出时若方向非 `(1,0)`，以 `Boundary` 为轴对齐外接框，`TextCode X=0/Y=字号`、`DeltaX/DeltaY` 取相邻字形原点在基线/垂直方向的投影，并写 `CTM="ux uy vx vy tx ty"`（`v=(-uy,ux)`，`t = p0 - Boundary.origin - 字号*v`），与 zc310/ofd 对旋转文字的输出约定一致；镜像/反射文字（gm 行列式为正）仍标记 `MIRRORED_TEXT` 回退。竖排、复杂双向文字样本继续列为 P3 专项；无法保证正确时走字体/轮廓回退并记录。
- 字形与字符非一一对应（连字、组合字符）：使用 `CGTransform`（属性 `CodePosition` 必选、`CodeCount` 默认 1、`GlyphCount` 默认 1，子元素 `Glyphs` 给出字形索引序列）表达“多个字符对应同一字形”等关系（GB/T 33190-2016 第 11.4 节）；P0 用 `fi` 连字样本验证“显示、复制、检索”三者一致。

### 5.4 字体资源（Font）

- `Font` 资源字段（以 XSD 为准）：`ID`、`FontName`（嵌入字体时**必须等于嵌入字体文件内部的实际字体名/PostScript 名**；逻辑字体时必须与阅读器识别用的字体名一致）、`FamilyName`；可选子元素 `<ofd:FontFile>`（路径相对 `BaseLoc="Res"`，如 `font_0.ttf`；省略即不嵌入字体；嵌入字体应使用 OpenType 格式）。
- 表 44 还定义了 `Charset`（`unicode`/`prc`/`big5`/`symbol` 等，默认 `unicode`）、`Serif`、`Bold`、`Italic`、`FixedWidth` 等“用于匹配替代字型”的提示属性；逻辑字体（D-17）应尽量完整填写 `FamilyName` 与这些提示，以提高缺字体环境下的替代匹配质量。
- **P2 增量实现（TrueType 整字体嵌入）**：捕获阶段从 PDF 字体资源（含 Type0 后代字体）的 `FontDescriptor/FontFile2` 读取 TrueType 字体流，并解析字体 `name` 表（nameID 1 族名、nameID 6 PostScript 名）；映射键同时覆盖 `BaseFont`、去子集前缀名、后代字体名与字体内部名。只要源 PDF 含可用 `FontFile2`，`AUTO` 优先输出 `<ofd:FontFile>font_N.ttf</ofd:FontFile>`，`FontName` 取字体内部 PostScript 名、`FamilyName` 取内部族名，报告记 `strategy: "embedded"`，不再产生 `FONT_SYSTEM_REFERENCE`。
- **P3 增量实现（完整字体策略）**：
  - `FontFile3 /OpenType`（`OTTO` 或 TrueType 轮廓）直接读取并以 `.otf`/`.ttf` 整字体嵌入；`FontName` 取内部 nameID 6（缺失时回退 nameID 1）。
  - 裸 CFF（`Type1C`/`CIDFontType0C`）与 Type1 字体程序无法直接作为 OFD 嵌入字体，记录 `FONT_PROGRAM_UNUSABLE` 后按策略处理：`AUTO` 写逻辑字体引用；`PREFER_TEXT` 替换为内置开源字体；`PREFER_VISUAL` 轮廓化。
  - `PREFER_TEXT`：拉丁文本使用 MuPDF 内置 Noto Serif，CJK 文本使用内置 Source Han Serif SC（从内置 TTC 提取子字体为独立 OTF）；替换字体按 `EmbeddedFont` 嵌入 OFD，报告 `strategy: "substituted"` + `FONT_SUBSTITUTED`；替换字库缺字时改为原字形轮廓化，禁止输出错误字符/缺字。许可登记见 `docs/third-party-notices.md`。
  - `PREFER_VISUAL`：不可嵌入字体全部用 `fz_outline_glyph` 轮廓转为 `PathObject`（保留填充/描边样式与原始颜色），报告 `strategy: "outlined"` + `FONT_OUTLINED`。
  - `UNICODE_UNMAPPED`：字形没有可靠 Unicode 映射时不再整页回退，改为该文本段轮廓化为矢量路径并记录告警；无法轮廓化时才回退。
  - Type3 字体：尝试字形轮廓化；当前 MuPDF 不提供 Type3 轮廓时显式整页回退 `TYPE3_FONT`。竖排文字：写出 `ReadDirection="90"` 与 `DeltaY` 序列（`CharDirection` 默认 0），不再回退 `VERTICAL_TEXT`。
  - P3 收尾（D-39）：嵌入/替换字体默认做保留 GID 的子集化（TrueType 清空未用 glyf，OpenType/CFF 重建 CharStrings 且未用写 endchar；CID-keyed CFF 暂保留 Private/local subrs），报告 `subset:true`；失败时保留整字体。多字符→单字形连字写 `CGTransform`（仅内嵌/替换字体，`DeltaX/DeltaY` 按绘制字形序列计算）；非内嵌字体连字改为轮廓化。
- **两种字体形态**：OFD 标准既支持嵌入字体（带 `FontFile`，文件自包含），也支持不嵌入的“逻辑字体”（只写字体名/族名，阅读器在本机查找字体，找不到则自行替换）。逻辑字体体积最小、在装有相同字体的环境中与源 PDF 表现一致，但跨机器/跨系统/跨阅读器的外观不可控。
- 策略执行（由 `ofd` 的字体策略组件按 `font_policy` 决定，逐字体写入报告）：

| 优先级 | 条件 | 处理 | 报告记录 |
|---|---|---|---|
| 1 | 源 PDF 有可复用的嵌入字体程序（OpenType 格式，TTF/OTF），且许可/标志允许嵌入 | 嵌入字体：直接复用或按 P3 能力子集化后嵌入；`FontName` 取字体文件内部名 | `strategy: "embedded"`，可选 `subset: true` |
| 2 | 源 PDF 未嵌入字体 | **系统字体引用（D-17，`AUTO` 默认）**：写逻辑字体资源（`FontName`/`FamilyName` 等，不写 `FontFile`），由阅读器匹配本机字体、缺失时自行替换；字形位置仍按源 PDF 逐字 `DeltaX` 保持 | `strategy: "system_reference"`，告警 `FONT_SYSTEM_REFERENCE`（依赖阅读环境） |
| 3 | 嵌入字体存在但不可用/无法取得且无可靠字体名（如 Type3），或调用方显式选择 `PREFER_TEXT` 替换 | 替换字体：使用随库分发的开源字体并嵌入，需覆盖所需字符；字形位置仍按源 PDF 逐字 `DeltaX` 保持 | `strategy: "substituted"`，告警 `FONT_SUBSTITUTED` |
| 4 | 不可嵌入且替换不可行，或调用方显式选择 `PREFER_VISUAL` 轮廓化 | 将本组文字字形轮廓化为 `PathOp`（视觉保持，文本层丢失） | `strategy: "outlined"`，告警 `FONT_OUTLINED` |

- **默认策略（`AUTO`，D-17）**：源有嵌入则嵌入，没有则系统字体引用。系统引用不改变源 PDF 依赖本机字体的性质——在装有相同字体的环境中与源文档表现一致；在缺字体环境或不同阅读器中，外观由阅读器的替代策略决定。转换器不因系统字体缺失而回退或报错，但必须输出 `FONT_SYSTEM_REFERENCE` 并计入报告。
- **逻辑字体名的规范化**：由 `engine` 提供源字体名/族名/标志位；`ofd` 去掉子集前缀、把 PostScript 名/样式后缀规范为常见字体族名（P0 已实测：`ArialMT`→`Arial`、`Arial-BoldMT`→`Arial`+Bold、`Calibri-Bold`→`Calibri`+Bold、带 `,Bold` 后缀的中文名拆分；中文名如“微软雅黑”→`Microsoft YaHei`）后写入 `FontName`/`FamilyName`。**匿名 BaseFont 处理（P0 实测）**：部分 PDF 将 `/BaseFont` 匿名为 `CIDFont+F1…F8` 等不可识别名称；若源字体已嵌入 TrueType（`FontFile2`），从字体 `name` 表（nameID 1）解析真实族名（如 Calibri、Microsoft YaHei、SimSun、PMingLiU、Wingdings 3、Arial）用于逻辑字体匹配；CFF/`FontFile3` 无 name 表时需另行解析 CFF Name INDEX，否则只能走替换/轮廓化。名称映射表在 P0/P3 实测后固化；无法确定任何可识别名称时才进入替换/轮廓化/回退。注意：OFDRW 对逻辑字体的匹配依赖其内部字体表（实测 `FontLoader.Preload/enableSimilarFontReplace` 不改变结果，名称必须是它认识的族名），这属于渲染器行为（D-22），不要求为标准妥协，但规范化后的族名对多数阅读器都更通用。
- **策略差异**：`PREFER_TEXT` 对无法嵌入的字体优先替换为内置开源字体并嵌入（保留文本层且自包含），无合适替换时退回系统引用；`PREFER_VISUAL` 对无法嵌入的字体优先轮廓化；`AUTO` 按上表（D-17）。任何策略都不允许输出“错误字符”或让文字缺字。
- **系统字体引用对验收的影响**：参考渲染器与多阅读器测试环境的字体清单是基线的一部分（见 06 文档）；测试机必须安装源文档依赖的常见字体，否则像素差异应归因于环境而非转换缺陷。
- 嵌入字体字节来源与许可：只嵌入源文档中已嵌入的字体或随库分发的开源字体；不从系统字体目录随意抓取商业字体（避免再分发许可问题）。
- 子集化（P3 收尾，D-39）：已对 TrueType/OpenType 子集化并保留字形 ID 映射；固定样本回归通过（OFDRW/zc310 视觉指标与整字体基线持平、18 XSD 与 zc310 strict 通过），默认开启；失败的字体保留整字体并在报告写 `subset:false`。CID-keyed CFF 的 local subrs 进一步裁剪与文本抽取/位置误差指标留待后续微调。
- 替换字体的选择（仅 `PREFER_TEXT` 或兜底使用）：建立“源字体名/族名/标志位 → 内置开源字体”的映射表（如宋体/黑体/楷体/仿宋类映射到思源/Noto 对应字体），记录映射依据；字体族信息不足时选择通用正文/标题字体。

### 5.5 图片（ImageObject / MultiMedia）

- 资源：`DocumentRes.xml` 的 `MultiMedias/MultiMedia` 登记 `ID`、`Type="Image"`、`Format`（如 `PNG`/`JPEG`），并以**子元素** `<ofd:MediaFile>` 给出相对 `BaseLoc="Res"` 的路径（如 `image_0.png`）；`ImageObject` 通过 `ResourceID` 引用（表 43 正文拼写为 `ResouceID`，附录 A 的 XSD 为 `ResourceID`，**以 XSD 为准**），`Boundary` 为放置区域，必要时附带 `CTM`。
- **图像对象必须写 `CTM`**：按规范 8.1.4，先经 `Boundary` 平移到对象空间，再在对象空间内应用 `CTM`；图像在对象空间中是 `[0,1]×[0,1]` 的单位正方形，因此需写 `CTM="w 0 0 h 0 0"`（`w/h` 与 `Boundary` 的宽高一致）把图像拉伸到 `Boundary`。**P0 实测教训**：原型最初只写 `Boundary` 不写 `CTM`，OFDRW 与 zc310 渲染器能自动按 `Boundary` 拉伸（掩盖了问题），但数科 OFD 阅读器不显示图像——纯图像页（01 扫描件直通、03 整页回退）表现为“打不开/空白页”，文字页中的图标也缺失。补上 `CTM="w 0 0 h 0 0"` 后正常。
- **旋转/翻转图片（P2 实现）**：捕获阶段由设备回调 CTM 的四个角点得到单位正方形到页面毫米的仿射矩阵 `[a b c d e f]`，`Boundary` 取四角轴对齐外接框（mm），写出的 `CTM="a b c d (e-x0) (f-y0)"` 即相对 `Boundary` 左上角的局部变换；`a=w,b=c=0,d=h,e-f=x0/y0` 时退化为轴对齐 `w 0 0 h 0 0`。该约定与 zc310/ofd 对旋转图片的输出一致（`tests/data/rotated_image.pdf` 与 PDF 渲染差异 0.002%）。`ImageObject` 的 `Boundary` 在旋转后仍为外接框，图像原始像素不重采样。
- 编码策略：
  - 标准表 19 列出的图片格式为 BMP、JPEG、PNG、TIFF（不支持多页）、AVS；本设计只输出 PNG 与 JPEG（阅读器兼容性最好、工具链简单）；JBIG2/CCITT/JPX 等 PDF 内部编码由 MuPDF 解码后转 PNG；
  - JPEG 压缩流可直通且阅读器兼容：保留原始 JPEG 字节（不重编码）；
  - 其余情况解码为 pixmap 后输出 PNG（无损，支持 alpha）；照片类大图在 `fallback_format=JPEG` 且非回退页时是否重编码由选项/策略决定，默认对源图与扫描件优先无损；
  - 无损转 PNG 后文件体积可能显著增大，在报告中记录 `IMAGE_REENCODED`（信息级）与体积变化；其中 1-bit 黑白/Indexed 扫描图按 D-56/D-57/D-58 直接编码为 1-bit PNG（CCITTFax DeviceGray 同样适用；Flate Predictor 15 可直接复用原始压缩流为 IDAT，反色调色板使用 1-bit 索引 PNG + PLTE；不转 RGB、不记 `COLOR_CONVERTED`），不满足准入条件时回退通用 PNG 路径。
- 掩码与透明：PDF 软蒙版（`/SMask`，`clip_image_mask`）合并为 PNG alpha；PDF 模板图（`fill_image_mask`，二值 `/ImageMask`）按填充/描边颜色着色并合成 RGBA PNG；两者均记录 `IMAGE_REENCODED`。对极小的图像/模板（最大边 ≤16 px）做最近邻整数放大到约 256 px，避免 OFDRW 双线性放大把二值/高对比小图严重模糊，几何和比例不变。若图片解码/编码失败则整页回退（`IMAGE_DECODE_FALLBACK` 或 `SOFT_MASK`）。
- 色彩：保留 Gray/RGB/CMYK（OFD 支持的颜色空间直接写）；P2 当前 IR 统一为 RGB，PDF 的 DeviceCMYK/Indexed/ICC/专色经 MuPDF 转换到 RGB 并记录 `COLOR_CONVERTED`；`tests/data/cmyk.pdf`、`cmyk_image.pdf`、`indexed_image.pdf` 覆盖矢量和图像路径。CMYK JPEG 的 Adobe 反转在 P4 长尾专项继续验证。
- 透明/Alpha：图片自身 alpha 与软蒙版 alpha 相乘后写入 PNG（带 alpha 时按 MuPDF 预乘规则保存，PNG 写出时反预乘）；`ImageObject@Alpha` 显式写 255 或对应图元 alpha。
- `Alpha` 显式写出；不写 `Border`（除非源 PDF 的图片边框在视觉上是内容的一部分，P2 评估）。

### 5.6 颜色与透明度

- 颜色：IR 中为颜色空间类型 + 分量（0–1 或 0–255，实现时统一约定）+ Alpha。writer 输出为 OFD 对应的 Gray/RGB/CMYK 值；每个图元的效果属性（填充/描边/文字颜色）都附带颜色与透明度信息。
- Alpha：
  - 图元层与颜色层都可能有透明度；IR 中分别记录，writer 按规范写到对应位置。
  - **显式写出每个图元的 Alpha**（含 255）。核对标准原文发现：正文表 34 写“图元透明度默认值为 0（0 表示全透明）”，而附录 A XSD 写 `Alpha default="255"`，两者存在明确冲突；显式赋值可避免不同阅读器对缺省值的不同解释。颜色透明度 `CT_Color/Alpha` 在正文与 XSD 中一致（默认 255），仍显式写出。P0 在参考渲染器与商业阅读器上验证 255 与半透明的显示。
- 颜色空间资源（如需要）：CMYK 或 ICC 转换时按 XSD 选择合适类型；无法保证一致时优先转换到 RGB 并记录。

### 5.7 渐变与图案

- **P2 增量实现**：`fill_shade` 的轴向/径向渐变映射为 OFD `AxialShd`/`RadialShd` 复杂颜色，填在整页 `PathObject` 上并附带当前 `Clips`；从 MuPDF 的 256 级函数采样表离散为 17 个色标（15 段线性插值），保留 `Extend` 位图与颜色空间转换告警 `COLOR_CONVERTED`。径向渐变要求页面 CTM 为相似变换（无剪切/非均匀缩放），否则 OFD 正圆渐变无法等价表达，显式回退 `SHADING`。网格/函数着色仍回退 `MESH_SHADING`；Pattern（平铺图案）仍回退 `PATTERN`，待 P4 评估。

### 5.8 组、蒙版、混合

- 普通组（blend=Normal、alpha=1、非隔离、非挖空）：压平为组内顺序图元。
- 含混合模式、非 1 的组透明度、隔离组、挖空组的 `begin_group/end_group`：`BLEND_MODE` / `GROUP_TRANSPARENCY`，AUTO 下整页回退。
- 软蒙版（`begin_mask/end_mask`）及非图像图元上的 `/SMask`：`SOFT_MASK`，整页回退（`tests/data/group_softmask.pdf` 覆盖）；仅图片 `/SMask` 由 `clip_image_mask` 烘焙进 PNG alpha。
- 安全治理 P1：图片软蒙版经页面坐标映射到源图像网格，在不同 CTM 下按像素中心双线性采样；无效映射或无法等价表达的蒙版不静默忽略。轴向渐变若变换后轴线与等色线不再垂直，回退 `SHADING`。
- 偶奇裁剪在确定轮廓无自交、相交、触碰或退化时才按包含关系调整方向。相交或退化等几何不可靠情形用 `COMPLEX_CLIP`。按 D-53，超过 256 个轮廓、4096 个展开点，或曲线细分到深度 16 仍不满足平坦度，均按内部预算超限处理（`PAGE_BUDGET_EXCEEDED`），不输出截断路径。
- 非相似变换的填充文字优先转轮廓并标注 `FONT_OUTLINED`；标量线宽无法表达的路径或文字描边回退 `UNSUPPORTED_EVENT`。强制光栅模式单独提取链接，不为保留链接而再捕获整页矢量对象；书签因深度、数量或选页截断时记录 `MUPDF_WARNING`。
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
| 图形状态 | `GROUP_TRANSPARENCY` | 透明组/挖空组/组 alpha≠1（normal 混合且 alpha=1、非挖空的隔离组/声明色彩空间组可等价展平，见 D-40） | 回退（仅不可等价展平） |
| 图形状态 | `SOFT_MASK` | 亮度或 alpha 软蒙版 | 回退 |
| 图形状态 | `PATTERN` | 平铺图案 | 回退 |
| 图形状态 | `MESH_SHADING` | 网格/函数着色无法映射 | 回退 |
| 图形状态 | `SHADING` | 渐变着色无法可靠映射（如径向非相似变换/退化参数） | 回退 |
| 裁剪 | `STROKE_CLIP` / `TEXT_CLIP` / `IMAGE_CLIP` / `COMPLEX_CLIP` | 复杂裁剪 | 回退 |
| 预算 | `PAGE_BUDGET_EXCEEDED` | 图元数/复杂度超限 | 回退 |
| 预算 | `RASTER_DPI_CLAMPED` | 回退 DPI 因像素预算被降低 | 告警（非回退） |
| 写出 | `VECTOR_WRITE_FAILED` | AUTO 下矢量写出异常后改回退 | 回退 |
| 环境 | `RASTER_RENDER_FAILED` | 回退渲染失败 | 转换失败 |
| 字体 | `FONT_SYSTEM_REFERENCE` | 字体未嵌入，写逻辑字体引用系统字体（默认行为，D-17） | 告警（非回退，记录环境依赖） |
| 字体 | `FONT_PROGRAM_UNUSABLE` | 源嵌入字体程序无法取出/不可用，转系统引用或轮廓化 | 告警（非回退） |
| 字体 | `FONT_SUBSET_FAILED` | 字体子集化失败，仍嵌入可用的完整字体程序（不含单纯未缩小） | 全局告警，见 D-51 |
| 字体 | `FONT_SUBSTITUTED` | 字体被替换为随库开源字体（`PREFER_TEXT` 或兜底） | 告警（非回退） |
| 字体 | `FONT_OUTLINED` | 字体被轮廓化 | 告警（非回退，文本层丢失） |
| 字体 | `TYPE3_FONT` | Type3 字体无法轮廓化 | 回退 |
| 字体 | `UNICODE_UNMAPPED` | 字形无法可靠映射 Unicode | 告警（配合轮廓化） |
| 图像 | `IMAGE_REENCODED` | 图像被重编码（非直通） | 信息/告警（非回退） |
| 图像 | `IMAGE_DECODE_FALLBACK` | 图像无法直通/解码，改由整页回退或其他路径 | 告警或回退 |
| 颜色 | `COLOR_CONVERTED` | 色彩空间被转换（如 ICC→RGB） | 告警（非回退） |
| 结构 | `LAYERS_FLATTENED` | OCG 图层被压平 | 信息 |
| 结构 | `ANNOTATION_FLATTENED` | 注释外观被压平 | 信息 |
| 结构 | `PDF_REPAIRED` | 输入 PDF xref/结构损坏，MuPDF 自动修复后继续转换 | 告警（非回退，写入报告与日志） |
| 结构 | `MUPDF_WARNING` | MuPDF 打开阶段其他告警（不输出到 stderr） | 告警（非回退） |
| 未知 | `UNSUPPORTED_EVENT` | 未知设备事件/无法识别的输入特征 | 回退 |

> 代码集合在实现时集中在 `model/reason_codes`，新增必须同步更新本表与报告契约测试。告警类（非回退）与回退类严格区分。

## 8. XML 与 ZIP 写出约束

按 D-49，压缩前后长度、条目数、文件名长度、局部头偏移以及中央目录起点与长度须在窄化前检查。不得通过截断字段或写入 ZIP64 哨兵值冒充合法 ZIP32 包。超限发生在临时输出阶段时必须中止并清理，不能提交。

- XML 1.0、UTF-8（无 BOM）；每个文件以 `<?xml version="1.0" encoding="UTF-8"?>` 开头；根节点声明 `xmlns:ofd="http://www.ofdspec.org/2016"`；元素均带 `ofd:` 前缀；不带命名空间的属性（规范要求）不加前缀。
- 元素顺序严格遵循 XSD 的 `sequence`；可选元素缺省时不写空标签；数值、日期、布尔值按 XSD 类型格式化。
- XML 特殊字符（`& < > " '`）按上下文转义；文本内容额外执行 OFD 的 TextCode 转义规则；非法控制字符在捕获阶段清理或触发回退。
- ZIP：DEFLATE 压缩（已压缩的 JPEG 也可存储，按体积策略）；条目名 UTF-8、正斜杠、无前导斜杠、无重复；不写目录条目；按 D-54，内存和流式写出的 ZIP 本地头与中央目录均按 `OFD.xml`、`Document.xml`、可选注释索引及注释页、公共与文档资源描述、页面、图片、字体分组，同组保持生成顺序而非文件名字典序。临时 spool 的物理写入顺序不代表最终包顺序。writer 重开须清空上一轮资源及诊断，失败码保留至重开。
- 所有出包文件在集成测试中通过 XSD 校验（Schema 电子化自标准附录 A，放 `references/xsd/`，并与公开实现交叉核对）；同时检查：无未引用资源、无重复 ID、每页 `BaseLoc` 可解析、所有相对路径大小写与条目一致。
- 输出写入策略：页面 `Content.xml` 边生成边写入 ZIP；`PublicRes.xml`、`DocumentRes.xml`、`Document.xml`、`OFD.xml` 在收尾阶段根据已登记的资源/页面写出。若失败或取消，临时输出整体丢弃（D-12）。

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
