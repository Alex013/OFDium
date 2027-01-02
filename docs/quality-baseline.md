# 首份质量基线（P1）

- 日期：2026-12-31
- 版本：OFDium `0.1.0`（ABI v1，D-28）
- 引擎：MuPDF 1.28.7 商业版预编译库（`D:\Workspace\SDK\mupdf`）
- 压缩：zlib 1.3.2（内置源码，D-29）
- 校验器：zc310/ofd v0.3.2 `ofd-validator --mode strict`
- 参考渲染器：OFDRW 2.5.5（主）、zc310/ofd-converter 0.3.2（辅）
- 测试：`ctest --test-dir build/release -C Release`，3/3 通过（`ofdium.unit`、`ofdium.abi`、`ofdium.c_consumer`）；`ctest --preset debug` 同样 3/3 通过（Release `/MD` + MuPDF release 库；Debug `/MDd` + MuPDF debug 库）。
- 代表性语料（P1 首份基线先固定 3 份，完整 100–200 份语料扩展在 P2/P5 继续）：
  - **01** 龍華園區安全培訓計劃（1 页，A4 扫描件）
  - **02** CMP_RST_032（29 页，矢量文字/路径/图表位图/裁剪；包含 `sin_wave` 页）
  - **03** Sifter-Tool SOP（4 页，裁剪 + 描边文字 + 内嵌图片）

## 端到端结果（150 DPI 白底，与源 PDF 同页渲染逐像素对比，阈值 16）

| 用例 | 模式 | 页数 | OFD 大小 | OFDRW 平均差异 / 最大 / 平均 MAE | zc310 平均差异 / 最大 / 平均 MAE | 严格校验 |
|---|---|---:|---:|---|---|---|
| 01 龍華（扫描件） | AUTO，扫描件直通（JPEG 原始字节，`scan_page=true`，mode=vector） | 1 | 900.6 KB | 3.29% / 3.29% / 2.18 | 18.59% / 18.59% / 14.21 | valid，0 错 0 警（5 文件） |
| 02 CMP_RST_032 | AUTO，全部 vector | 29 | 543.4 KB | **1.40% / 4.24% / 0.89** | 1.35% / 4.19% / 0.80 | valid，0 错 0 警（115 文件） |
| 03 Sifter-Tool SOP | AUTO，全部 vector | 4 | 234.0 KB | **1.67% / 2.57% / 0.92** | 2.69% / 4.21% / 1.85 | valid，0 错 0 警（13 文件） |
| 02 CMP_RST_032 | `RASTER`，`fallback_dpi=150`，PNG | 29 | 2302.3 KB | **0.00% / 0.00% / 0.00** | 0.03% / 0.85% / 0.01 | valid，0 错 0 警（61 文件） |
| 03 Sifter-Tool SOP | `RASTER`，`fallback_dpi=150`，PNG | 4 | 1517.9 KB | 未重复度量（与 02 同类路径） | — | valid，0 错 0 警（11 文件） |

说明：

- 01 的扫描件直通在 OFD 中保留源 JPEG 原始字节（920,786 字节）及完整页边界；OFD 总大小 922,210 字节，XML 用 DEFLATE 压缩。zc310 的较高差异来自其对 JPEG 解码/缩放的渲染器行为（P0 已归类），不是 OFD 结构或内容缺失。
- 02/03 的矢量结果与 P0 原型页面对象一致，但 ZIP 改为 DEFLATE 压缩后体积明显下降（02：1.46 MB → 0.54 MB；03：0.27 MB → 0.23 MB），且通过严格校验。
- 02 `RASTER` 与源 PDF 的 MuPDF 150 DPI 渲染逐像素一致（OFDRW 0.00%）；zc310 仅首张 0.85% 的渲染器取整/重采样差异。
- 差异主要来源仍是逻辑字体替换/字重/抗锯齿（D-17；P1 不嵌入字体，报告记录 `FONT_SYSTEM_REFERENCE`）。

## P1 功能与验收对照

| P1 退出标准 | 状态 | 证据 |
|---|---|---|
| 扫描件与 `RASTER` 模式端到端可用 | 通过 | 01 扫描件直通、02/03 `RASTER` 输出通过严格校验并可被 OFDRW/zc310 渲染 |
| OFD 通过 XSD/严格校验 | 通过 | 上表 5 份 OFD 全部 `valid`，errors=0 warnings=0 |
| 错误路径 | 通过 | `ofdium.abi` 覆盖参数非法、IO、`OPEN_PDF`、`PASSWORD_REQUIRED`/`WRONG_PASSWORD`、`UNSUPPORTED_FEATURE`、页码越界、`error_message` 截断 |
| 取消 | 通过 | `OPENING`/`CONVERTING` 取消返回 `CANCELLED`、无输出提交、取消后不再有进度回调、已有目标文件不被破坏 |
| 原子输出 | 通过 | 失败/取消保留已有目标内容、无 `.tmp` 残留；成功替换 |
| 确定性 | 通过 | 同输入+选项两次输出 OFD 字节与报告完全一致（固定 ID/顺序/时间戳 + zlib DEFLATE） |
| 报告契约 v1 | 通过 | 成功/失败/取消/报告写失败场景；`ofdium.report/1` 字段与 `summary` 校验 |
| 纯 C 消费方 | 通过 | `tests/c_consumer.c` 以 C99 编译、包含 `include/ofdium/ofdium.h`、链接 `OFDium.lib` 并成功转换 |
| DLL 导出符号 | 通过 | `dumpbin /EXPORTS` 仅 6 个函数：`ofdium_abi_version`、`ofdium_callbacks_init`、`ofdium_convert_file`、`ofdium_error_string`、`ofdium_options_init`、`ofdium_version_string` |
| 扫描件直通 | 通过 | 01 `scan_page=true`、OFD 内 `Res/image_0.jpg` 与源 JPEG 字节一致（920,786 字节） |
| 首份基线指标 | 通过 | 即本文件 |

## 当前已知边界（P1 范围）

- **矢量能力**：把 P0 已验证的路径、文字（填充+描边）、图片、路径裁剪移植到正式分层实现；描边裁剪、文字裁剪、图片裁剪、渐变、Pattern、软蒙版、透明组、旋转文字/图片仍按原因码整页回退（`STROKE_CLIP`、`TEXT_CLIP`、`IMAGE_CLIP`、`SHADING`、`PATTERN`、`SOFT_MASK`、`GROUP_TRANSPARENCY`、`BLEND_MODE`、`ROTATED_TEXT`、`ROTATED_IMAGE`、`VERTICAL_TEXT`、`TYPE3_FONT`、`UNMAPPED_UNICODE`）。`tests/data/shading.pdf` 触发 AUTO 回退；`VECTOR_ONLY` 返回 `UNSUPPORTED_FEATURE`。
- **字体**：即 P1 只写逻辑字体引用（D-17 的无嵌入分支），`FONT_SYSTEM_REFERENCE` 告警；`PREFER_TEXT`/`PREFER_VISUAL` 返回 `UNSUPPORTED_FEATURE`，嵌入 `FontFile`/CFF→OTF/子集化在 P3。
- **页面几何**：`CropBox`/`/Rotate` 旋转页面专项样本尚未验证（P2/P4），当前按 MuPDF `fz_bound_page` 结果输出。
- **完整性**：截断/损坏 PDF 的异常处理已由 `fz_try/fz_catch` 包裹（P1 测试覆盖非 PDF 文本），大规模畸形样本回归在 P5。
- **语料**：首份基线只覆盖 3 份代表文档；完整语料分层与批量度量在 P2/P5 扩展。

## 复现命令

```powershell
cmake --preset release -DOFDIUM_MUPDF_ROOT=D:/Workspace/SDK/mupdf
cmake --build --preset release
ctest --preset release
# 示例（报告自动写到 out\simple.ofd.report.json）：
build\release\bin\Release\ofdium-cli.exe tests\data\simple.pdf out\simple.ofd
```

（基线度量脚本/命令沿用 `poc/tools/OfdRender.java`、`poc/tools/ImageCompare.java` 与 zc310 `ofd-validator`/`ofd-converter`；P1 度量产物保存在本地 `out\p1_verify\`，不入库。）

## P2 矢量主链路增量基线（2026-12-31）

- 同一天、同一测试环境与工具版本；固定样本扩充到 21 份（`tests/data/`，全部为最小合成 PDF），均通过 zc310 strict 校验（errors=0、warnings=0）。
- 固定样本测量参数：`--mode auto --dpi 150`（与 PDF 侧 150 DPI 渲染一致）；代表性语料 01/02/03 仍按默认 AUTO 参数测量。
- 度量口径同 P1：`ImageCompare` 阈值 16，OFD 输出按 150 DPI 渲染；表内为“平均差异 / 最大差异 / 平均 MAE”。

### 代表性语料（P2 重新测量）

| 用例 | 模式与页数 | OFD 大小 | OFDRW 平均/最大/MAE | zc310 平均/最大/MAE | 严格校验 | 结构等级分布 |
|---|---|---:|---|---|---|---|
| 01 龍華（扫描件） | AUTO，vector 1 页，扫描件直通 | 900.6 KB | 3.29% / 3.29% / 2.18 | 18.59% / 18.59% / 14.21 | valid 0/0 | A1 |
| 02 CMP_RST_032 | AUTO，vector 29 页 | 543.9 KB | 1.40% / 4.24% / 0.89 | 1.35% / 4.19% / 0.80 | valid 0/0 | A4 / B25 |
| 03 Sifter-Tool SOP | AUTO，vector 4 页（TrueType 整字体嵌入） | 819.1 KB | 1.61% / 2.52% / 0.76 | 2.69% / 4.21% / 1.85 | valid 0/0 | A4 |

- 03 的 4 页全部字体已从 `<ofd:FontFile>` 嵌入，报告不再出现 `FONT_SYSTEM_REFERENCE`；体积由 P1 的 234 KB 增至 819 KB，原因是整字体嵌入（子集化留 P3）。渲染差异与 P1 持平。
- 02 的 B 级页来自 `COLOR_CONVERTED`/`IMAGE_REENCODED` 等已记录降级告警；无回退页。

### P2 特性固定样本

| 夹具 | 模式/原因码 | OFD 大小 | OFDRW 平均/最大/MAE | zc310 平均/最大/MAE | 结构等级 | 严格校验 |
|---|---|---:|---|---|---|---|
| `shading.pdf` | vector（轴向渐变 `AxialShd`） | 1,280 B | 0.48% / 0.48% / 0.68 | 0.48% / 0.48% / 0.62 | A | valid 0/0 |
| `radial_shading.pdf` | vector（径向渐变 `RadialShd`） | 1,339 B | 0.48% / 0.48% / 0.62 | 0.48% / 0.48% / 0.47 | A | valid 0/0 |
| `rotated_crop.pdf` | vector（页面旋转+CropBox） | 1,670 B | 1.28% / 1.28% / 2.07 | 2.66% / 2.66% / 2.03 | A | valid 0/0 |
| `rotated_text.pdf` | vector（0/90/180/270° 文字） | 1,726 B | 2.48% / 2.48% / 3.45 | 3.34% / 3.34% / 3.24 | A | valid 0/0 |
| `rotated_image.pdf` | vector（旋转图片 CTM） | 2,433 B | 0.00% / 0.00% / 0.06 | 0.25% / 0.25% / 0.18 | A | valid 0/0 |
| `text_clip.pdf` | vector（文字裁剪） | 2,048 B | 1.23% / 1.23% / 1.89 | 1.07% / 1.07% / 1.44 | A | valid 0/0 |
| `stroke_clip.pdf` | vector（`Tr=5` 描边文字+文字裁剪） | 2,100 B | 1.90% / 1.90% / 2.43 | 1.87% / 1.87% / 1.73 | A | valid 0/0 |
| `clip_complex.pdf` | vector（偶奇环路裁剪+矩形交集+裁剪外图元） | 1,272 B | 1.39% / 1.39% / 1.79 | 0.67% / 0.67% / 0.41 | A | valid 0/0 |
| `image_smask.pdf` | vector（`/SMask` 烘焙 PNG alpha） | 7,797 B | 0.00% / 0.00% / 1.01 | 0.00% / 0.00% / 0.88 | A | valid 0/0 |
| `image_stencil.pdf` | vector（`/ImageMask` 着色 RGBA） | 3,478 B | 1.71% / 1.71% / 1.15 | 1.71% / 1.71% / 1.25 | A | valid 0/0 |
| `cmyk.pdf` | vector（DeviceCMYK 矢量转 RGB） | 1,169 B | 0.00% / 0.00% / 0.04 | 0.67% / 0.67% / 0.33 | B | valid 0/0 |
| `cmyk_image.pdf` | vector（DeviceCMYK 图像转 RGB PNG） | 2,758 B | 0.72% / 0.72% / 0.45 | 0.89% / 0.89% / 0.46 | B | valid 0/0 |
| `indexed_image.pdf` | vector（Indexed 图像转 RGB PNG） | 3,459 B | 1.91% / 1.91% / 1.21 | 1.91% / 1.91% / 1.29 | B | valid 0/0 |
| `embedded_font.pdf` | vector（`/FontFile2` 整字体嵌入） | 295,280 B | 0.60% / 0.60% / 0.45 | 1.74% / 1.74% / 1.20 | A | valid 0/0 |
| `pattern_fill.pdf` | raster_fallback / `PATTERN` | 4,708 B | 9.11% / 9.11% / 2.66 | 9.19% / 9.19% / 2.70 | C | valid 0/0 |
| `clip_degenerate.pdf` | raster_fallback / `COMPLEX_CLIP` | 2,874 B | 0.00% / 0.00% / 0.00 | 0.00% / 0.00% / 0.00 | C | valid 0/0 |
| `stroke_shading_clip.pdf` | raster_fallback / `STROKE_CLIP` | 6,277 B | 0.39% / 0.39% / 0.17 | 0.20% / 0.20% / 0.06 | C | valid 0/0 |
| `group_softmask.pdf` | raster_fallback / `SOFT_MASK` | 3,338 B | 0.38% / 0.38% / 0.11 | 0.38% / 0.38% / 0.11 | C | valid 0/0 |

说明：

- `pattern_fill.pdf` 的回退页内嵌 PNG 与源 PDF 的 MuPDF 150 DPI 渲染逐像素一致（ImageCompare 0.00%）；OFDRW/zc310 的 9% 差异来自参考渲染器把 417×417 高对比平铺图案图像再次按页面尺寸缩放/抗锯齿，属于渲染器局限，不作为转换缺陷。
- `image_stencil.pdf` 与 `indexed_image.pdf` 为 8×8 极小图像；对 ≤16 px 图像做最近邻整数放大是为避免 OFDRW 双线性放大造成 35% 级模糊差异（放大后降至 1.71% / 1.91%），zc310 结果保持一致，几何与比例不变。
- 偶奇裁剪路径 `clip_complex.pdf` 已按轮廓包含深度重定向为 `NonZero` 写出，规避参考渲染器忽略 `Clip/Area/Path@Rule="Even-Odd"` 的差异。
- 其余固定样本 `simple.pdf`（2 页，OFDRW 0.84%）、`scan_jpeg.pdf`（0.00%）、`scan_flate.pdf`（0.00%）与 P1 一致；所有 21 份夹具均纳入 `tests/data/README.md`。

## P3 字体管线增量基线（2026-12-31）

- 固定样本增至 27 份，全部通过 18 个 XSD 直接校验与 zc310 strict 校验；`python tools/ofdium_metrics.py --out out/metrics_p3_all` 27/27 通过。
- P3 新增夹具在 AUTO / 150 DPI 下的结果：

| 夹具 | 策略/模式 | 报告字体策略 | OFDRW 平均/最大/MAE | zc310 平均/最大/MAE | 严格校验 |
|---|---|---|---:|---|---|
| `cff_opentype.pdf` | vector（OTF/CFF 整字体嵌入） | embedded（NotoSans-Regular） | 0.46% / 0.46% / 0.33 | 0.56% / 0.56% / 0.66 | valid 0/0 |
| `cff_raw.pdf` | vector（裸 CFF 不可用，AUTO 系统引用） | system_reference（FONT_PROGRAM_UNUSABLE） | 1.49% / 1.49% / 2.95 | 1.16% / 1.16% / 2.08 | valid 0/0 |
| `cjk_substitute.pdf` | vector（未嵌入 CJK 字体，AUTO 系统引用） | system_reference（SimSun） | 1.71% / 1.71% / 2.45 | 1.78% / 1.78% / 2.58 | valid 0/0 |
| `vertical_text.pdf` | vector（竖排 `ReadDirection=90` + `DeltaY`） | system_reference（SimSun） | 1.71% / 1.71% / 2.45 | 1.78% / 1.78% / 2.58 | valid 0/0 |
| `unmapped_unicode.pdf` | vector（无 ToUnicode，字形轮廓化） | outlined（UNICODE_UNMAPPED） | 0.61% / 0.61% / 0.52 | 0.74% / 0.74% / 0.76 | valid 0/0 |
| `type3.pdf` | raster_fallback / `TYPE3_FONT` | — | 0.18% / 0.18% / 0.07 | 0.29% / 0.29% / 0.18 | valid 0/0 |

- `PREFER_TEXT`（`simple.pdf` 拉丁）替换为 Noto Serif OTF（289,412 B），报告 `substituted` + `FONT_SUBSTITUTED`，OFDRW 差异约 1.20%；`PREFER_TEXT`（`cjk_substitute.pdf`）替换为 Source Han Serif SC OTF（23,613,432 B，从内置 TTC 提取），整字体嵌入时 OFD 约 18.23 MB；`PREFER_VISUAL`（`simple.pdf`）全部字形轮廓化，报告 `outlined` + `FONT_OUTLINED`，OFDRW 差异约 0.67%。

### P3 收尾基线（2026-12-31，D-39：保留 GID 的子集化 + CGTransform）

- Release 构建 `ctest --preset release` 4/4 通过；`python tools/ofdium_metrics.py --out out/metrics_p3_final` 27/27 通过（全部 18 XSD valid、zc310 strict valid，视觉指标与 P3 整字体基线一致）。
- 体积与视觉回归：
  - `embedded_font.pdf`：OFD 由整字体约 296 KB 降至 **10,355 B**（报告 `subset:true`），OFDRW 0.60%/0.45、zc310 1.74%/1.20 与基线一致。
  - `cff_opentype.pdf`：OFD 由 187,783 B 降至 **93,787 B**（报告 `subset:true`），OFDRW 0.46%/0.33、zc310 0.56%/0.66 与基线一致。
  - `PREFER_TEXT`（`simple.pdf`）：Noto Serif 子集后 OFD **96,412 B**。
  - `PREFER_TEXT`（`cjk_substitute.pdf`，Source Han Serif SC CID-keyed CFF）：OFD 由 18.23 MB 降至 **约 6.67 MB**（报告 `subset:true`，保留的 Private/local subrs 约 8 MB 未裁剪），OFDRW 1.05%、zc310 1.24%（解压后字体 9.05 MB）。
- `CGTransform` 连字：单元测试覆盖多字符→单字形 `CGTransform`/`Glyphs` 与按绘制字形序列的 `DeltaX`；非内嵌字体连字强制轮廓化、不写 GID。
- 仍后置：文本抽取/位置误差指标、CID-keyed CFF local subrs 进一步裁剪。

### P4 增量基线（2026-12-31，D-40：透明组展平 + 镜像文字 CTM）

- 本地 `corpus/` 159 份 PDF、约 1400+ 页，`--mode vector-only --dpi 150` 扫描：
  - 改造前：回退页 3.62%（45 页），`GROUP_TRANSPARENCY` 41、`MIRRORED_TEXT` 12、`BLEND_MODE` 8、`COMPLEX_CLIP` 1（另 30M.pdf/5M.pdf 扫描超时）。
  - 改造后：回退页 **0.87%**（13 页），`BLEND_MODE` 8、`GROUP_TRANSPARENCY`（alpha<1/挖空）4、`COMPLEX_CLIP` 1；`MIRRORED_TEXT` 已清零（12→0）。
- 镜像文字样本 `corpus/11.pdf`（6 页，SimSun 系统引用）：OFD 全矢量输出，OFDRW 平均/最大 1.99%/2.69%、MAE 1.13；zc310 5.15%/6.20%、MAE 4.80（单一样本，环境字体与渲染器差异未进一步归类）。
- 仍保留显式回退：非 Normal 混合模式、组 alpha<1/挖空组、退化/描边裁剪；待后续处理：大文件超时（性能/预算）、Pattern/软蒙版、图像编码长尾。

### 性能优化阶段 B 基线（2027-01-01，D-46/D-47；对比报告 `docs/10-performance-comparison-report.md`）

- 同机 Release、同一 CLI 参数，峰值 RSS 采样进程树（30ms）；单次测量时间受机器负载/杀毒扫描影响有波动，内存数据稳定。
- 三版本对比（完整逐项表格见 `docs/10-performance-comparison-report.md` 与 `out/phaseB/comparison_report.md`）：

| 用例 | 基线 p5-baseline | 阶段 A | 阶段 B |
|---|---:|---:|---:|
| `bench_sys_200`（200 页系统文字） | 0.78 s / 32.0 MB / 199,909 B | 0.72 s / 26.5 MB / 199,909 B | 0.40 s / 9.4 MB / 199,909 B |
| `bench_embedded_100`（100 页嵌入 OTF） | 0.45 s / 43.8 MB / 186,095 B | 0.28 s / 20.0 MB / 186,095 B | 0.25 s / 9.5 MB / 186,095 B |
| `bench_emoji_100`（100 页嵌入 TTF） | 0.66 s / 48.6 MB / 70,067 B | 0.39 s / 8.7 MB / 70,067 B | 0.35 s / 8.4 MB / 70,067 B |
| `bench_cjk_sub_20`（20 页 PREFER_TEXT CJK） | 8.69 s / 498.5 MB / 6,681,345 B | 5.19 s / 96.3 MB / 6,681,345 B | 3.78 s / 71.7 MB / 6,681,345 B |
| `corpus/5M.pdf`（943 页嵌入字体文字） | 156.85 s / 618.8 MB / 7,413,589 B | 147.42 s / 245.4 MB / 7,413,589 B | 12.48 s / 31.0 MB / 7,565,479 B |
| `structure.pdf`（2 页） | 0.09 s / 1.9 MB / 3,622 B | 0.10 s / 7.5 MB / 3,622 B | 0.10 s / 7.5 MB / 3,622 B |

- `5M.pdf` 输出字节变化原因：D-47 修复了同名嵌入/系统字体别名歧义（旧版把部分系统文字错配到仅含少量字形的嵌入子集字体），新版严格校验 0 错 0 警；`bench_sys_200`/`embedded_100`/`emoji_100`/`cjk_sub_20`/`structure` 三版本输出 SHA-256 完全一致；固定样本 30/30 输出与 P5 基线字节一致。
- `corpus/30M.pdf`（2143 页）：阶段 B 全量矢量转换 **31.04 s / 47.8 MB**，输出 16,850,381 B，zc310 strict **valid（errors=0, warnings=0, files=2150）**；阶段 A/基线在该样本上远超批处理时限（未完成），阶段 B 已可完成。
- 内存特征：峰值 RSS 与页数基本解耦（`5M` 31 MB、`30M` 47.8 MB），由“全页 IR + 整包 ZIP”降为“当前页 + 唯一资源元数据 + 磁盘 spool”。
- 回归：Release/Debug `ctest` 5/5；固定样本 30/30 全量度量通过（18 XSD + zc310 strict + OFDRW/zc310 视觉对比），30 个非加密固定样本输出与 P5 基线字节一致。

### 性能优化阶段 A 基线（2027-01-01，D-45；对比版本 `p5-baseline`）

- 保留对比版本：Git 标签 `p5-baseline`；基线二进制位于 `out/baseline_p5/bin/`，基准 PDF 与结果位于 `out/bench/`。
- 同机 Release、同一 CLI 参数、峰值 RSS 按进程（含子进程）30ms 采样；输出 OFD 与基线 **SHA-256 完全一致**（无格式/视觉变化）：

| 用例 | 基线耗时 / 峰值 RSS / 输出 | 阶段 A 耗时 / 峰值 RSS / 输出 | 变化 |
|---|---|---|---|
| `bench_sys_200.pdf`（200 页系统字体文字） | 0.35 s / 31.1 MB / 199,909 B | 0.32 s / 30.2 MB / 199,909 B | 基本持平（待阶段 B 流式化） |
| `bench_embedded_100.pdf`（100 页嵌入 NotoSans OTF） | 0.44 s / 44.2 MB / 186,095 B | 0.27 s / 17.5 MB / 186,095 B | 耗时 -39%，内存 -60% |
| `bench_emoji_100.pdf`（100 页嵌入 TrueType） | 0.64 s / 48.6 MB / 70,067 B | 0.20 s / 8.4 MB / 70,067 B | 耗时 -69%，内存 -83% |
| `bench_cjk_sub_20.pdf`（20 页，`PREFER_TEXT` Source Han） | 3.05 s / 502.9 MB / 6,681,345 B | 1.81 s / 97.6 MB / 6,681,345 B | 耗时 -41%，内存 -81% |
| `corpus/5M.pdf`（943 页，嵌入字体文字） | 93.7 s / 619.2 MB / 7,413,589 B | 62.8 s / 245.2 MB / 7,413,589 B | 耗时 -33%，内存 -60%，输出字节一致 |

- 说明：阶段 A 解决跨页重复读取/复制字体与重复提取替换字体；全页 `PageIR` 常驻与整包 ZIP 内存组装仍未改变（系统字体多页文档内存仍随页数增长），阶段 B 将改为页面级流式管线 + 流式 ZIP 写出。
- 回归：Release/Debug `ctest` 5/5，固定样本 30/30 全量度量通过。

### P5 最终交付基线与验收（2027-01-01，D-44）

- 固定样本 31 份（30 非加密 + 1 加密）：`python tools/ofdium_metrics.py --out out/metrics_final` **30/30 通过**；全部 18 XSD valid、zc310 strict valid；结构等级合计 **A=21、B=6、C=5、D=0**（D 级清零）。
- 新增结构夹具 `structure.pdf`（2 页，中文元数据、2 级书签、URI 链接 + 内部 Goto 链接）：OFD 输出通过 18 XSD 与 zc310 strict；OFDRW 1.19%/最大 1.22%/MAE 1.73、zc310 1.13%/最大 1.24%/MAE 1.29；`OFD.xml` 含 Title/Author/Subject/Keywords/CreationDate/ModDate，`Document.xml` 含嵌套 `Outlines` 与 `Annotations` 入口，`Annotations/Page_0.xml`/`Page_1.xml` 含 URI/Goto 动作；页范围裁剪时内部跳转正确过滤。
- 测试：Release 与 Debug `ctest` 均为 **5/5 通过**（unit / abi / robustness / c_consumer / xsd）；`ofdium.robustness` 覆盖空文件、截断、随机损坏与超大长度声明。
- 交付检查：`OFDium.dll` 版本资源 0.1.0.0；`dumpbin /exports` 仅 6 个 `ofdium_*` 符号；阶段 B 最终产物通过 `cmake --install build/release --config Release --prefix install` 安装到 `install/`（bin/lib/include/share/doc）。
- 性能基线（本机 Release，`--mode auto`）：
  - `simple.pdf`（2 页）/`structure.pdf`（2 页）：< 0.1 s；
  - `corpus/5M.pdf`（943 页，全矢量）：约 3 分 40 秒，输出约 7.41 MB，报告 A=943、无回退；
  - `corpus/30M.pdf`（2143 页）：分钟级批处理任务（未纳入自动测试）；未实现并行页处理与流式写出，列为已知限制。

#### P4 收尾汇总（2027-01-01）

- 固定样本 30 份（29 非加密 + 1 加密），`python tools/ofdium_metrics.py --out out/metrics_p4_final` **29/29 通过**：全部 18 XSD valid、zc310 strict valid。
- 新增/完成项：D-41 径向渐变椭圆参数、D-42 图像编码长尾、D-43 捕获期图元预算；D-40 透明组展平与镜像文字。Release/Debug `ctest` 均 4/4 通过。

#### P4 图像编码长尾（D-42）

- 新增 `cmyk_jpeg.pdf`（32×32 DeviceCMYK DCTDecode 图像）：OFD 矢量页（B 级），报告 `IMAGE_REENCODED` + `COLOR_CONVERTED`；OFDRW 0.96% / MAE 3.08、zc310 0.93% / MAE 2.67，XSD 与 zc310 strict 通过。
- 本地语料：CCITT 样本（`2.pdf`、`2_已签章.pdf`）图像全部重编码 PNG，无 `IMAGE_DECODE_FALLBACK`（仅剩透明组显式回退）；ICC 样本（`1-demo11.pdf`）图像无解码回退（仅剩 `BLEND_MODE` 显式回退）。
- 结论：非 RGB/灰度（CMYK/ICC/Indexed）与 CCITT/JBIG2/JPX 均解码转 RGB PNG 重编码；不直通原始长尾编码流。

#### P4 渐变补充（D-41）

- 新增 `radial_shading_eccentric.pdf`（径向渐变经旋转 30° + x 方向 1.5 倍非均匀缩放）：OFD 输出 `RadialShd Eccentricity="0.745356" Angle="150"` 且全矢量；zc310 渲染与 PDF 差异 **0.48% / MAE 0.49**（符合 PDF）；OFDRW 2.5.5 忽略椭圆参数差异 63.86% / MAE 21.45，记为参考渲染器局限。

## 安全与质量治理 P1 回归（2027-01-01）

本节以独立提交 `2a5a78b` 为安全治理 P0，对应 D-49～52，不替代前文产品阶段的历史结果。

- MSVC v143 x64：Debug、Release、ASan 各通过 11/11 项 CTest；每种配置含 24 项 DLL 黑盒、24 项门禁用例及 351 项捕获检查。Debug 与 Release 的 `ofdium_test_memory --full` 均通过，额外并发复测各 480/480，句柄均为 59 → 59，工作目录清理成功。Debug CRT 净增 0 块、0 字节；预编译 SDK 不属于完整插桩范围。
- Release，AUTO、150 DPI、通道阈值 16，XSD 与 zc310 strict 通过。固定 30 份、32 页对照 `out/metrics_phaseB/summary.json`，两阅读器的 `diff_ratio`、`mae` 共 128 项与基线相同。新增 7 份动态样本、7 页对照 P0 同机渲染，28 项中 20 项不变、8 项改善、0 项退化。两组均实际执行门禁，结果分别位于本机 `build/p1-final-fixed/summary.json`、`build/p1-final-shapes/summary.json`。
- 非等比描边差异像素比（OFDRW / zc310）由 1.35% / 1.36% 降至 0.58% / 0.00%（四舍五入），斜切文字由 1.90% / 2.11% 降至 0.51% / 0.61%。不能据此认定所有阅读器均已达到低绝对误差：复合偶奇裁剪的 OFDRW 差异仍为 15.31%，普通渐变对照的 zc310 差异仍为 76.82%。
- ABI v1 的 6 个导出保持不变；以上为本机回归结果，不是正式发布或覆盖全部 PDF 特性的保证。

## 安全治理 P2（2027-01-01，D-53～55）

- 相对 `93a7321`，开启 `OFDIUM_REQUIRE_FULL_DEPS=ON`，Debug 12/12、Release 13/13、ASan 12/12，无跳过。仅普通 Release 执行部署测试。隔离配置模拟 Python 缺失，XSD、部署两项均失败，CTest 退出 8。
- `ofdium_test_memory --full`：Release 通过。Debug 首次并发额外复测三步私有字节分别增加 152、124、9056 KiB，连续超过 64 KiB，触发原有失败判据；当时另有构建和测试，未证实因果。停止其他项目负载后同一程序连续两次完整通过，额外并发各 480/480，末步分别回落 8844、10708 KiB。三次 Debug 句柄均 59 → 59，CRT 净增 0 块、0 字节，未调整阈值。首次异常原因未定位，后续仍须关注；预编译 SDK 非完整插桩，不作无泄漏保证。
- `build/p2-final-fixed` 与 `build/p2-final-shapes` 的 `summary.json` 分别对照同名 P1 组。37 份、39 页均通过 XSD 与 zc310 strict，两个 gate 均实际执行并通过。OFDRW、zc310 每页 `diff_ratio` 与 `mae` 共 128 + 28 项全部相同。仅表示相对无退化，未消除历史高绝对误差。
- 部署首轮未输出 MuPDF 依赖检查结论，补齐两个 PE 的实际检查后通过。安装、暂存与 ZIP 文件一致，拒绝覆盖和 Debug 打包。产品 0.2.1、文件版本 0.2.1.0、ABI v1 六个导出；沿用既有标签版本号，不表示已发布此工作区。性能数据见 [同机对照](10-performance-comparison-report.md)。
