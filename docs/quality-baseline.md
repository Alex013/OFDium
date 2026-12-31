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
# 示例：
build\release\bin\Release\ofdium-cli.exe tests\data\simple.pdf out\simple.ofd --report out\simple_report.json
```

（基线度量脚本/命令沿用 `poc/tools/OfdRender.java`、`poc/tools/ImageCompare.java` 与 zc310 `ofd-validator`/`ofd-converter`；P1 度量产物保存在本地 `out\p1_verify\`，不入库。）


## P2 ??????????2026-12-31?

- ??????????????????????? 21 ??`tests/data/`???????? PDF????? zc310 strict ???errors=0?warnings=0??
- ?????????`--mode auto --dpi 150`?? PDF ? 150 DPI ??????????? 01/02/03 ???? AUTO ?????
- ????? P1?`ImageCompare` ?? 16?OFD ??? 150 DPI ??????????? / ???? / ?? MAE??

### ??????P2 ?????

| ?? | ????? | OFD ?? | OFDRW ??/??/MAE | zc310 ??/??/MAE | ???? | ?????? |
|---|---|---:|---|---|---|---|
| 01 ??????? | AUTO?vector 1 ??????? | 900.6 KB | 3.29% / 3.29% / 2.18 | 18.59% / 18.59% / 14.21 | valid 0/0 | A1 |
| 02 CMP_RST_032 | AUTO?vector 29 ? | 543.9 KB | 1.40% / 4.24% / 0.89 | 1.35% / 4.19% / 0.80 | valid 0/0 | A4 / B25 |
| 03 Sifter-Tool SOP | AUTO?vector 4 ??TrueType ?????? | 819.1 KB | 1.61% / 2.52% / 0.76 | 2.69% / 4.21% / 1.85 | valid 0/0 | A4 |

- 03 ? 4 ??????? `<ofd:FontFile>` ????????? `FONT_SYSTEM_REFERENCE`???? P1 ? 234 KB ?? 819 KB?????????????? P3??????? P1 ???
- 02 ? B ???? `COLOR_CONVERTED`/`IMAGE_REENCODED` ??????????????

### P2 ??????

| ?? | ??/??? | OFD ?? | OFDRW ??/??/MAE | zc310 ??/??/MAE | ???? | ???? |
|---|---|---:|---|---|---|---|
| `shading.pdf` | vector????? `AxialShd`? | 1,280 B | 0.48% / 0.48% / 0.68 | 0.48% / 0.48% / 0.62 | A | valid 0/0 |
| `radial_shading.pdf` | vector????? `RadialShd`? | 1,339 B | 0.48% / 0.48% / 0.62 | 0.48% / 0.48% / 0.47 | A | valid 0/0 |
| `rotated_crop.pdf` | vector?????+CropBox? | 1,670 B | 1.28% / 1.28% / 2.07 | 2.66% / 2.66% / 2.03 | A | valid 0/0 |
| `rotated_text.pdf` | vector?0/90/180/270? ??? | 1,726 B | 2.48% / 2.48% / 3.45 | 3.34% / 3.34% / 3.24 | A | valid 0/0 |
| `rotated_image.pdf` | vector????? CTM? | 2,433 B | 0.00% / 0.00% / 0.06 | 0.25% / 0.25% / 0.18 | A | valid 0/0 |
| `text_clip.pdf` | vector?????? | 2,048 B | 1.23% / 1.23% / 1.89 | 1.07% / 1.07% / 1.44 | A | valid 0/0 |
| `stroke_clip.pdf` | vector?`Tr=5` ????+????? | 2,100 B | 1.90% / 1.90% / 2.43 | 1.87% / 1.87% / 1.73 | A | valid 0/0 |
| `clip_complex.pdf` | vector???????+????+?????? | 1,272 B | 1.39% / 1.39% / 1.79 | 0.67% / 0.67% / 0.41 | A | valid 0/0 |
| `image_smask.pdf` | vector?`/SMask` ?? PNG alpha? | 7,797 B | 0.00% / 0.00% / 1.01 | 0.00% / 0.00% / 0.88 | A | valid 0/0 |
| `image_stencil.pdf` | vector?`/ImageMask` ?? RGBA? | 3,478 B | 1.71% / 1.71% / 1.15 | 1.71% / 1.71% / 1.25 | A | valid 0/0 |
| `cmyk.pdf` | vector?DeviceCMYK ??? RGB? | 1,169 B | 0.00% / 0.00% / 0.04 | 0.67% / 0.67% / 0.33 | B | valid 0/0 |
| `cmyk_image.pdf` | vector?DeviceCMYK ??? RGB PNG? | 2,758 B | 0.72% / 0.72% / 0.45 | 0.89% / 0.89% / 0.46 | B | valid 0/0 |
| `indexed_image.pdf` | vector?Indexed ??? RGB PNG? | 3,459 B | 1.91% / 1.91% / 1.21 | 1.91% / 1.91% / 1.29 | B | valid 0/0 |
| `embedded_font.pdf` | vector?`/FontFile2` ?????? | 295,280 B | 0.60% / 0.60% / 0.45 | 1.74% / 1.74% / 1.20 | A | valid 0/0 |
| `pattern_fill.pdf` | raster_fallback / `PATTERN` | 4,708 B | 9.11% / 9.11% / 2.66 | 9.19% / 9.19% / 2.70 | C | valid 0/0 |
| `clip_degenerate.pdf` | raster_fallback / `COMPLEX_CLIP` | 2,874 B | 0.00% / 0.00% / 0.00 | 0.00% / 0.00% / 0.00 | C | valid 0/0 |
| `stroke_shading_clip.pdf` | raster_fallback / `STROKE_CLIP` | 6,277 B | 0.39% / 0.39% / 0.17 | 0.20% / 0.20% / 0.06 | C | valid 0/0 |
| `group_softmask.pdf` | raster_fallback / `SOFT_MASK` | 3,338 B | 0.38% / 0.38% / 0.11 | 0.38% / 0.38% / 0.11 | C | valid 0/0 |

???

- `pattern_fill.pdf` ?????? PNG ?? PDF ? MuPDF 150 DPI ????????ImageCompare 0.00%??OFDRW/zc310 ? 9% ?????????? 417?417 ??????????????????/????????????????????
- `image_stencil.pdf` ? `indexed_image.pdf` ? 8?8 ?????? ?16 px ?????????????? OFDRW ??????? 35% ??????????? 1.71% / 1.91%??zc310 ???????????????
- ?????? `clip_complex.pdf` ???????????? `NonZero` ???????????? `Clip/Area/Path@Rule="Even-Odd"` ????
- ???????? `simple.pdf`?2 ??OFDRW 0.84%??`scan_jpeg.pdf`?0.00%??`scan_flate.pdf`?0.00%?? P1 ????? 21 ?????? `tests/data/README.md`?
