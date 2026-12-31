# 测试固定样本说明

本目录保存 OFDium P1–P3 测试使用的最小 PDF 样本，全部由项目自行构造，属于公有领域性质的小型测试数据（无第三方版权内容）；`embedded_font.pdf` 嵌入的 Noto Emoji 字体与 `cff_opentype.pdf`/`cff_raw.pdf` 使用的 Noto Sans 字体来自 MuPDF 资源目录，采用 SIL Open Font License 1.1，仅用于字体嵌入回归。`PREFER_TEXT` 运行期替换字体取自 MuPDF 内置 Noto Serif 与 Source Han Serif（SIL OFL 1.1），不单独提交字体文件。

| 文件 | 内容 | 用途 |
|---|---|---|
| `simple.pdf` | 2 页混合尺寸（300×200 pt、400×200 pt），Helvetica 文本、描边/填充路径、页面裁剪 | AUTO 矢量、页范围、确定性、原子性、报告 |
| `scan_jpeg.pdf` | 1 页 200×200 pt，单张 64×64 JPEG 覆盖整页 | 扫描件直通（JPEG passthrough） |
| `scan_flate.pdf` | 1 页 200×200 pt，单张 64×64 RGB Flate 图像覆盖整页 | 扫描件直通（PNG 解码重编码） |
| `shading.pdf` | 1 页轴向渐变着色（`/ShadingType 2`） | P2 轴向渐变 `AxialShd` 矢量输出 |
| `radial_shading.pdf` | 1 页径向渐变着色（`/ShadingType 3`） | P2 径向渐变 `RadialShd` 矢量输出 |
| `pattern_fill.pdf` | 1 页平铺图案填充 | AUTO `PATTERN` 整页回退；`VECTOR_ONLY` 返回 `UNSUPPORTED_FEATURE` |
| `text_clip.pdf` | 1 页 `Tr=4` 文本裁剪（以 `CLIP` 字形为裁剪区填充红色矩形） | P2 文字裁剪转 `ClipPath` |
| `stroke_clip.pdf` | 1 页 `Tr=5` 描边文字并裁剪（蓝色描边文字 + 红色矩形按字形裁剪） | 描边文字与文本裁剪组合 |
| `clip_complex.pdf` | 1 页偶奇规则复合裁剪（回字形）再与矩形裁剪求交，并含裁剪区外图元 | 多 `Clip` 交集、偶奇裁剪归一化、裁剪外图元不显示 |
| `clip_degenerate.pdf` | 1 页退化零面积裁剪路径（线段裁剪） | AUTO `COMPLEX_CLIP` 回退；`VECTOR_ONLY` 列出原因码 |
| `stroke_shading_clip.pdf` | 1 页以渐变图案描边路径（触发描边裁剪设备事件） | AUTO `STROKE_CLIP` 显式回退；`VECTOR_ONLY` 诊断 |
| `group_softmask.pdf` | 1 页非图像图元使用 `/ExtGState /SMask` 亮度软蒙版 | AUTO `SOFT_MASK` 显式回退；`VECTOR_ONLY` 诊断 |
| `image_smask.pdf` | 1 页 64×64 RGB 图像带 `/SMask` 灰度软蒙版 | SMask 透明度烘焙到 PNG alpha（`clip_image_mask`） |
| `image_stencil.pdf` | 1 页 8×8 二值 `/ImageMask` 模板（绿色棋盘格） | ImageMask 着色为 RGBA PNG；极小模板最近邻放大 |
| `cmyk.pdf` | 1 页 DeviceCMYK 填充矩形与描边路径 | CMYK 转 RGB 并记录 `COLOR_CONVERTED` |
| `cmyk_image.pdf` | 1 页 8×8 DeviceCMYK 原始图像 | CMYK 图像转 RGB PNG，记录 `COLOR_CONVERTED`/`IMAGE_REENCODED` |
| `indexed_image.pdf` | 1 页 8×8 `/Indexed` 调色板图像 | Indexed 转 RGB PNG，记录 `COLOR_CONVERTED`/`IMAGE_REENCODED` |
| `embedded_font.pdf` | 1 页嵌入 TrueType 字体（`/FontFile2`，Noto Emoji） | P2/P3 整字体嵌入 `<ofd:FontFile>`，报告 `strategy: "embedded"` |
| `cff_opentype.pdf` | 1 页嵌入 OpenType/CFF 字体（`/FontFile3 /Subtype /OpenType`，Noto Sans Regular） | P3 整个 OTF 嵌入 `<ofd:FontFile>`（.otf），`FontName` 取内部名 |
| `cff_raw.pdf` | 1 页裸 CFF 字体流（`/FontFile3 /Subtype /Type1C`，Noto Sans CFF 表） | P3 字体程序不可用告警 `FONT_PROGRAM_UNUSABLE`；AUTO 系统引用，PREFER_TEXT 替换 |
| `cjk_substitute.pdf` | 1 页未嵌入的 Identity-H Type0 中文字体（带 ToUnicode）“中文测试” | P3 `PREFER_TEXT` 内置 CJK 替换字体（Source Han Serif SC，从 TTC 提取）；竖排夹具由它派生 |
| `vertical_text.pdf` | 1 页 `Identity-V` 中文竖排（同 `cjk_substitute.pdf` 内容） | P3 `ReadDirection="90"` + `DeltaY` 竖排 `TextObject` |
| `unmapped_unicode.pdf` | 1 页 Identity-H 未嵌入字体且无 ToUnicode | P3 不可靠 Unicode 映射改为字形轮廓化，告警 `UNICODE_UNMAPPED`/`FONT_OUTLINED` |
| `type3.pdf` | 1 页 Type3 字体（CharProcs 绘制矩形） | P3 Type3 处理：无法轮廓化时显式回退 `TYPE3_FONT` |
| `encrypted_rc4.pdf` | `simple.pdf` 的 RC4-128 加密版本，用户口令 `test123`，owner 口令 `owner456` | 口令缺失/错误/正确与报告 `encrypted` 标志 |
| `rotated_crop.pdf` | 1 页，MediaBox 300×200 pt、CropBox 偏移、`/Rotate 90`，路径 + 旋转文字 | 页面几何 + 旋转文字 `TextObject CTM` |
| `rotated_text.pdf` | 1 页，0°/90°/180°/270° 四个文本方向 + 路径 | 任意角度旋转文字 |
| `rotated_image.pdf` | 1 页，JPEG 图片旋转 30° 放置 | 旋转图片 `ImageObject CTM` |
| `radial_shading_eccentric.pdf` | 1 页，径向渐变经旋转+非均匀缩放（椭圆 `Eccentricity/Angle`） | P4 径向渐变完整参数映射 |
| `cmyk_jpeg.pdf` | 1 页，DeviceCMYK JPEG（DCTDecode）图像 | P4 图像编码长尾：CMYK JPEG 解码转 RGB PNG 重编码 |
| `structure.pdf` | 2 页，元数据（标题/作者/主题/关键词/日期）、2 级书签、URI 链接与内部 Goto 链接 | P5 文档结构：DocInfo 元数据、`Outlines`、`Annotations` 链接注释与页范围重映射 |

> 生成方式：各样本由最小 PDF 对象脚本生成（PDF 1.4，必要流使用 FlateDecode）；`encrypted_rc4.pdf` 用 pypdf（RC4-128）生成；`embedded_font.pdf` 嵌入 Noto Emoji Regular TrueType 字体；`cff_opentype.pdf`/`cff_raw.pdf` 提取自 Noto Sans Regular OTF；`vertical_text.pdf` 与 `cjk_substitute.pdf` 仅编码/WMode 不同。样本体积均很小，可随仓库分发。
