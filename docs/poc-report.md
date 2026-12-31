# P0 技术验证报告

- 日期：2026-12-31
- 分支：`poc/p0`
- SDK：MuPDF 1.28.7 商业版预编译库（`D:\Workspace\SDK\mupdf`，`include/` + `release/libmupdf.lib` + `release/libthirdparty.lib`；同版本源码树在 `D:\Workspace\OpenSource\mupdf`，仅查阅、不修改）
- 构建：MSVC v143（VS 2022 17.14）、CMake 3.31、x64；MuPDF 静态库使用动态 CRT（`/MD`）
- 参考工具：OFDRW 2.5.5（JDK 21.0.13.1）、zc310/ofd v0.3.2（`ofd-validator`、`ofd-converter`）
- 语料：`corpus/`（40 份真实 PDF，约 528 MB；P0 使用其中 ≤2 MB 的 8 份文档做探测与端到端验证），另用 pypdf 生成 4 份加密/损坏测试样本

## 1. 总体结论

**P0 验证通过，方案可行。** 已搭建 out-of-tree 原型（自定义 `fz_device` + 最小 OFD 写出），打通“PDF → 捕获 → OFD → 校验 → 两个独立 OFD 渲染器渲染 → 与 PDF 渲染逐像素对比”的完整闭环；生成的 OFD 通过 zc310 `ofd-validator --mode strict`（ZIP/XML/XSD/ID/路径）0 错误 0 警告，并能被 OFDRW 与 zc310/ofd-converter 正常打开渲染。

未发现阻断性风险；但确认了两个需要提前安排的重点：**裁剪 `CLIP_PATH` 在真实文档中极为常见（不实现会导致大量页面只能回退）**，以及**字体管线（嵌入字体字节提取已可行、CFF 需转换、逻辑字体名需要规范化）是主要工作量与差异来源**。

## 2. 原型与工具

| 项 | 位置 | 说明 |
|---|---|---|
| 原型程序 | `poc/src/`（`main.cpp`、`capture.cpp`、`ofd_writer.cpp`） | `p0_probe.exe`：`info / probe / fonts / convert / render` |
| 构建 | `poc/CMakeLists.txt` | `cmake -S poc -B poc/build -G "Visual Studio 17 2022" -A x64`；`cmake --build poc/build --config Release` |
| OFDRW 渲染封装 | `poc/tools/OfdRender.java` | 调用 `ImageExporter`，内置 `PPM = DPI/25.4` 换算 |
| 像素对比/统计 | `poc/tools/ImageCompare.java`、`ImageStats.java` | 仅依赖 JDK，输出 JSON 指标（阈值 16、差异像素率、MAE、最大差） |
| Java 字体探测 | `poc/tools/FontCheck.java` | 确认 JDK 能识别的字体族名 |
| 本地参考环境 | `D:\Workspace\Tools\jdk-21`、`D:\Workspace\Tools\ofdrw-2.5.5`、`D:\Workspace\Tools\ofd-zc310-0.3.2` | 均为当前用户级安装，无管理员权限改动 |
| 本地 XSD | `references/xsd/`（随仓库保存，D-30） | 18 个 XSD；来源 zc310/ofd 仓库 `internal/schema/xsd/`（与标准附录 A 对应，后续需逐文件与标准原文交叉核对） |

原型能力边界（P0 最小实现）：已支持路径裁剪 `clip_path`（嵌套裁剪栈快照 → 图元级 `<ofd:Clips>`）与描边文字 `stroke_text`（独立描边 `TextObject`）；描边裁剪、文字裁剪、图像裁剪、渐变/Pattern/软蒙版/混合组/旋转文字/旋转图片仍命中即整页回退并记原因码。不写嵌入字体（只写逻辑字体），但从 `FontFile2` 的 name 表解析匿名 `BaseFont` 的真实族名用于逻辑字体匹配；不做子集化；不做书签/链接；不做正式的 C ABI 与错误码封装。

## 3. V-01 ～ V-13 验证结果

| 编号 | 验证项 | 结论 | 证据与说明 |
|---|---|---|---|
| V-01 | 事件捕获完整性 | **通过** | 在 Sifter、龍華、Furei、MESDLL、CMA 幻灯片、CMP_RST_032 上运行捕获：路径、填充/描边文字、图片、裁剪、渐变、Pattern、组、软蒙版、图层、忽略文字、Type3 检测均有计数（示例见第 4 节）。CLIP_PATH 出现频率最高 |
| V-02 | 坐标换算 | **部分通过** | 所有样本页面 `bound` 从 `(0,0)` 开始；OFD 页面尺寸 = `pt × 25.4/72`；CMP 第 2 页矢量转换后文字/路径/图片与 PDF 渲染叠加位置一致；扫描页与整页回退页尺寸对齐。**旋转页面/CropBox 偏移样本尚未实测**（见第 6 节待办） |
| V-03 | 文字 | **通过（水平、填充与描边文字）** | CMP 第 2 页输出 73 个 `TextObject` / 204 字形，`X/Y/DeltaX` 由逐字原点计算；字体名规范化后文字位置与 PDF 对齐（像素差异见第 4 节）。P0 后续增量已支持描边文字（`STROKE_TEXT` 原生映射，见 V-14）；竖排、旋转文字仍标记回退；`ignore_text`（不可见文字）计数正常 |
| V-04 | 字体信息与程序字节 | **部分通过** | 设备事件可直接得到 `gid` 与大部分 `ucs`（`fz_text_item`）。公开 `fz_font` 接口不暴露原始字体字节；但通过 PDF 层 API（`pdf_page_resources` + `pdf_load_stream`）已成功取出嵌入字体流：Sifter 第 1 页 4 个 Type0 TrueType（`FontFile2`，540–864 KB，带 ToUnicode）；Furei 第 1 页 2 个 Type1 裸 CFF（`FontFile3`，约 500 KB，头 `01 00 04 03`，无 ToUnicode 但设备事件仍有 Unicode）。CMP 第 2 页为未嵌入的 Calibri/Arial。**尚未实现写入 `<ofd:FontFile>` 子元素与 CFF→OTF 包装/子集化**（P1/P3） |
| V-05 | 字体轮廓化 | **未验证** | POC 仅检测到 Type3 并标记回退；本轮语料探测中未触发 Type3。轮廓化路径列为 P1/P3 |
| V-06 | 图片 | **通过（基本），含重要修正** | 扫描页 2480×3508 JPEG 原始字节直通（920,786 字节），OFD 内资源与源 JPEG 相同；CMP 第 2 页 18 个图片放置去重为 7 个资源（JPEG 直通 + PNG 重编码）；PNG 重编码回退图正常。**用户用数科 OFD 阅读器实测发现 01/03 打开空白**：`ImageObject` 缺 `CTM="w 0 0 h 0 0"`，OFDRW/zc310 会自动按 `Boundary` 拉伸而数科不显示；已补齐并重新生成样例（待用户复核）。SMask/ImageMask 已实现检测并标记回退，但未做专项样本验证 |
| V-07 | 特性识别与回退标记 | **通过** | 裁剪（路径/描边/文字/图片分别计数）、渐变、Pattern、组（区分普通/非默认）、软蒙版、图层、描边文字、忽略文字、Type3、旋转文字/图片、未映射 Unicode 均有计数并生成原因码；未出现“漏标后静默错误”的样本 |
| V-08 | OFD 合规与打开 | **部分通过** | 4 份生成 OFD（扫描矢量页、CMP 矢量页、回退页、加密回退页）经 zc310 `ofd-validator --mode strict` 校验全部为 **valid、errors=0, warnings=0**（校验 ZIP、XML、XSD、ID、路径）；OFDRW 与 zc310/ofd-converter 均可打开渲染。**商业阅读器实测**：用户在数科 OFD 阅读器中打开样例，发现 02 下划线缺失（路径坐标 bug，已修）、01/03 空白（ImageObject 缺 CTM，已修，v3 待复核）；02 在数科可正常打开。福昕 OFD、WPS 尚未抽检；本地 XSD 来源需与标准附录 A 逐文件核对 |
| V-09 | 整页回退渲染 | **通过** | Sifter 第 1 页整页回退图与 PDF 渲染对比：OFDRW 差异像素 0.37%、MAE 0.20；zc310 渲染器 1.23%、MAE 1.48（渲染器差异，内容一致） |
| V-10 | 构建链接 | **通过** | `release/libmupdf.lib` + `libthirdparty.lib` + `advapi32.lib`，MSVC `/MD` 成功构建运行；**`/MT` 链接失败**（库以 `/MD` 编译，缺少 `__imp__fullpath` 等 CRT 导入），正式工程必须统一 `/MD` |
| V-11 | 参考渲染器接入 | **通过（有重要发现）** | OFDRW `ImageExporter` 可无头渲染；参数是 **PPM（像素/毫米）** 而非 DPI。OFDRW 对逻辑字体只认常见字体族名：`ArialMT`/`Arial-BoldMT` 被当成未知字体退回衬线体，改为 `Arial` 并规范化后 CMP 第 2 页差异从 1.14%/MAE 1.30 降到 0.78%/MAE 0.58。`FontLoader.Preload()`/`enableSimilarFontReplace()` 对该场景无改善。按 D-22，OFDRW 结果仅作参考，不要求与其完全一致 |
| V-12 | 文档级/加密/损坏 | **部分通过** | 加密样本：无口令报“需要口令”、错口令报“口令错误”、正确口令可打开并转换（RC4-128）；仅 owner 口令样本可无口令打开。截断损坏样本：MuPDF 尝试修复但原型进程异常退出（`-1`），说明所有 MuPDF 调用（含 `fz_count_pages` 等）必须完整纳入 `fz_try/fz_catch` 并映射错误码；书签/链接读取尚未实现（P5） |
| V-13 | 扫描件回退按原图分辨率（Q-07） | **通过** | A4 扫描页原图 2480×3508（有效 DPI=300）；原型 `render_page_png` 在 300 DPI 输出恰为 2480×3508。强制整页回退（300 DPI）生成 OFD 4.34 MB（PNG）、转换约 1.34 s、渲染约 1.30 s；原图直通仅 0.92 MB 且无需渲染。结论已冻结为 **D-23**：扫描类回退页自动取 `max(源图有效 DPI, fallback_dpi)`，受 `max_raster_pixels` 约束 |
| V-14 | 裁剪与描边文字原生映射（P0 增量） | **通过（原型）** | 新增 `clip_path` → `<ofd:Clips>`、`stroke_text` → 独立描边 `TextObject`；CMP_RST_032 29/29 页、Sifter 4/4 页全部矢量输出（原 02 仅 1/29 页矢量、03 全回退）。zc310 strict 均 0 错 0 警（02 115 文件、03 13 文件）。OFDRW 全页平均差异：02 1.40%（最大 4.24%）、03 1.67%（最大 2.57%）；zc310：02 1.35%、03 2.69%。详见第 8 节 |

## 4. 端到端对比数据（150 DPI，白底）

| 用例 | 模式 | 页面尺寸（PDF / OFD 渲染） | OFDRW 差异像素率 / MAE | zc310 差异像素率 / MAE | 严格校验 |
|---|---|---|---|---|---|
| 龍華園區安全培訓計劃 第 1 页 | vector（JPEG 直通） | 1240×1754 / 1240×1755 | **3.29% / 2.18**（>64 差值为 0%） | 18.59% / 14.21 | 0 错 0 警（5 文件） |
| Sifter-Tool SOP 第 1 页 | raster_fallback（`STROKE_TEXT`） | 2481×1754 / 2481×1755 | **0.37% / 0.20** | 1.23% / 1.48 | 0 错 0 警（5 文件） |
| CMP_RST_032 第 2 页 | vector（6 路径 + 73 文字对象 + 18 图片放置） | 1275×1650 / 1275×1650 | **0.67% / 0.44**（规范化字体名 + 路径局部坐标修正后） | 0.62% / 0.37 | 0 错 0 警（12 文件） |

说明：

- 差异像素率 = 任一 RGB 通道绝对差 >16 的像素占比（`ImageCompare` 默认阈值）；OFD 渲染高度多 1px 属于渲染器取整，比较时按中心对齐重叠区域（`size_mismatch=false`）。
- 扫描页 zc310 的较大差异来自其 JPEG 解码/缩放后的整体明暗与重采样（非黑白内容缺失；OFD 内嵌 JPEG 字节与源一致），属于渲染器差异，不是 OFD 结构问题；OFDRW 与 MuPDF 渲染更接近。
- CMP 第 2 页字体全部为未嵌入系统字体（Calibri / Arial Bold / Arial）；规范化为字体族名后两个渲染器指标接近，剩余差异主要是字形 hinting/抗锯齿与少量字重差异。

### 探测统计（8 份 ≤2 MB 文档，每份最多前 10 页）

| 文档 | 页数 | 各页回退原因（节选） |
|---|---|---|
| Sifter-Tool SOP | 4 | `STROKE_TEXT` ×3；`CLIP_PATH` ×3 |
| 龍華園區安全培訓計劃 | 1 | 无（VECTOR，JPEG 直通） |
| Furei_bringup… | 3 | `CLIP_PATH` ×3、`TRANSPARENCY_GROUP`/`IMAGE_CLIP`/`ROTATED_IMAGE` ×2 |
| MESDLL(V3.65) | 402 | 前 10 页全部含 `CLIP_PATH`，部分含 `STROKE_TEXT` |
| CMA_RD_SW_軟件發佈流程 | 11 | 前 10 页全部含 `TRANSPARENCY_GROUP, CLIP_PATH, IMAGE_CLIP, ROTATED_IMAGE`，部分有 `STROKE_TEXT`/`SHADING` |
| CMA_RD_SW_SVN使用規範 | 20 | 前 10 页全部 `TRANSPARENCY_GROUP, CLIP_PATH` |
| Python安装教程(CSDN) | 9 | 全部 `TRANSPARENCY_GROUP, CLIP_PATH, SOFT_MASK, IMAGE_CLIP` |
| CMP_RST_032 | 29 | 前 10 页中仅第 2 页 VECTOR，其余全部 `CLIP_PATH` |

## 5. 关键发现与设计修正

1. **裁剪是矢量覆盖率的首要瓶颈**：几乎所有真实办公/技术文档页面都使用裁剪路径。P0 严格回退策略下大量页面只能整页光栅化；P2 必须优先实现 `Clips`（并处理对象空间相对坐标），否则 C 级回退比例会很高。
2. **`MediaFile` / `FontFile` 是子元素，不是属性**：`CT_MultiMedia` 与 `CT_Font` 的 XSD 都是 `xs:sequence`。P0 最初把 `MediaFile` 写成属性，OFDRW 静默忽略资源导致整页空白；改成 `<ofd:MediaFile>image_0.jpg</ofd:MediaFile>`（资源根 `BaseLoc="Res"`）后渲染正常。设计文档已同步修正。
3. **逻辑字体名必须规范化**：PDF 字体名常为 PostScript 名或带子集前缀（`ABCDEF+Arial-BoldMT`、`ABCDEE+微软雅黑,Bold`、`AAAAAB+SFHello-Regular`、`CIDFont+F1`）。OFDRW 只识别常见字体族名；原型已加别名表（ArialMT→Arial、Calibri-Bold→Calibri+Bold、微软雅黑→Microsoft YaHei、SimSun 等），PDF 层字体提取与替换时也要复用这张表。
4. **字体程序字节获取可行，但有工作量**：公开 `fz_font` 不暴露原始字节，需走 PDF 层对象（已验证可行）。提取出的字体多为**整字体**（Type0 TrueType 0.5–0.86 MB/个，会显著增大 OFD，需要子集化）；CFF 是**裸 CFF 流**而非 OpenType 容器，需包装为 OTF 或替换；名字为 `CIDFont+F1` 的字体无法靠系统引用匹配。
5. **渲染器之间存在实现差异**：OFDRW 与 zc310/ofd-converter 都能无头渲染，但同一 OFD 的像素结果不同（扫描页最明显）。必须采用 D-22 的方法：以国标/XSD 为正确性依据，多渲染器 + 商业阅读器交叉归类，不迁就单一渲染器。
6. **健壮性需系统化**：加密 PDF 的三种口令路径已验证；截断损坏 PDF 会让原型异常退出，正式实现必须把全部 MuPDF 调用（包括页数统计、打开、修复）包进 `fz_try/fz_catch` 并映射为明确状态码。
7. **XSD 校验已可用**：zc310 `ofd-validator --mode strict` 对 3 份输出全部通过（errors/warnings/infos 均为 0）；其内置 Schema 与标准附录 A 的电子化 XSD 仍需逐项核对（本地 `references/xsd/` 已准备 18 个 XSD 供核对）。
8. **`PathObject` 的 `AbbreviatedData` 是对象空间坐标，不是页面坐标**（规范 8.1.4：路径数据以 `Boundary` 左上角为原点、单位毫米）。P0 原型最初把页面绝对毫米坐标直接写进 `AbbreviatedData`，路径被平移到 `Boundary` 之外又被 `Boundary` 裁剪，表现为 CMP 第 2 页 6 条链接文字的下划线（6 个细长蓝色填充矩形）全部消失；改为“页面毫米 − Boundary.x/y”的局部坐标后下划线恢复正常，同时 OFDRW 指标从 0.78%/0.58 降到 0.67%/0.44、zc310 从 0.73%/0.52 降到 0.62%/0.37。这是用户人工对比样例时发现的问题，说明“XSD 通过 + 两个渲染器指标看似正常”仍可能漏掉整类对象错误，后续验收必须保留人工抽检与对象级断言。
9. **`ImageObject` 必须写 `CTM` 才能兼容数科 OFD 阅读器**：按规范 8.1.4，先由 `Boundary` 平移到对象空间，再在对象空间内应用 `CTM`；图像在对象空间是 `[0,1]×[0,1]` 单位正方形，需要 `CTM="w 0 0 h 0 0"`（与 `Boundary` 宽高一致）拉伸到放置区域。原型最初只写 `Boundary` 不写 `CTM`：OFDRW 与 zc310/ofd-converter 会自动按 `Boundary` 拉伸（因而度量正常），但数科 OFD 阅读器不显示图像——纯图像页（01 扫描件直通、03 整页回退）整页空白，02 中的小图标也缺失。v3 已为所有 `ImageObject` 补上 `CTM`（待用户在数科复核）。这说明**只靠 OFDRW/zc310 两个渲染器做回归不够，必须加入商业阅读器（数科、福昕、WPS）抽检**，并把它作为 P1 固定验收环节。
10. **`fz_new_derived_device` 用 calloc 分配、不执行 C++ 默认成员初始化**（第 8 节增量实测）：`CaptureDevice::current_clip_set = -1` 实际被零初始化为 `0`，导致早于任何裁剪捕获的文字/路径在写出时被错误关联到之后才出现的 `clip_sets[0]`；03 第 2 页全部 22 个文字对象因此被第一张图片的裁剪矩形截断、出现半行缺失。在 `capture_page` 中显式初始化全部状态（尤其 `current_clip_set = -1`）后修复。正式实现中捕获设备内部状态应放在独立构造的 C++ 状态对象中，避免依赖 calloc 零值恰好等于合法初值。

## 6. 未完成项与 P1/P2 建议优先级

**P0 未完成/待补**：商业阅读器抽检新版（数科已实测并发现三处兼容/实现问题，最新矢量版待复核；福昕、WPS 未测）；Type3/CFF 轮廓化验证（V-05）；旋转页面/CropBox 偏移坐标验证；描边裁剪/文字裁剪/图片裁剪专项；SMask/ImageMask 专项；嵌入 `<ofd:FontFile>` 与子集化；完整语料（40 份中仅探测 8 份前 10 页，端到端扩展到 02 全 29 页与 03 全 4 页）；XSD 与标准附录 A 对照。

**建议优先级**：

1. **P1 工程骨架**：C ABI、选项/错误码、pipeline、逐步补齐所有 MuPDF 调用的异常保护（吸收本次截断样本教训）；引入 zc310 `ofd-validator` 作为开发期校验工具，最终以自建 XSD 校验为准；搭建自动化度量脚本（调用 `p0_probe`/OFDRW/zc310/ImageCompare）。
2. **P2 矢量主链路：固化 P0 已验证的 `Clips` 与 `STROKE_TEXT`**：把原型中的路径裁剪、描边文字映射整理进正式 IR/writer 并补齐边界情况（嵌套/多个 Clip 交集、Area 并集、裁剪路径与描边外扩、`TransFlag` 多阅读器兼容）；再补描边裁剪/文字裁剪/图片裁剪、旋转文字/图片、CropBox/`/Rotate` 页面坐标测试。
3. **P1/P3 字体管线**：PDF 层提取 `<ofd:FontFile>`（TTF 先整字体嵌入，再做子集化）；CFF→OTF 包装评估或替换；逻辑字体规范化表扩展（含从嵌入字体 name 表解析匿名 `BaseFont`、中文系统字体）；用 OFDRW + zc310 + 商业阅读器验证字体匹配。
4. **语料补充**：数电发票/红头公文、真实扫描件（黑白/灰度/彩扫、300/600 DPI、OCR 层）、含渐变/透明/软蒙版的设计稿、Type3/CFF 字体、旋转页面、书签/链接文档；加密样本原型已能自行生成（`corpus/encrypted/` 下 RC4-128 用户口令、owner-only、截断样本，均为本地生成、不入库）。
5. **正式测量矩阵**：至少 2 个 OFD 渲染器（OFDRW 主 + zc310 辅）＋商业阅读器抽检；按类别固化基线阈值后再发布。

## 7. 本地生成的测试样本（`corpus/encrypted/`，已被忽略）

| 文件 | 构造方式 | 预期/实测行为 |
|---|---|---|
| `enc_rc4_user_test123.pdf` | CMP 第 1–2 页，RC4-128，用户口令 `test123`，owner `owner456` | 无口令报错、错口令报错、正确口令可打开并转换 |
| `enc_rc4_user_test456.pdf` | CMP 第 2 页，RC4-128，用户口令 `test456` | 同上（可测试不同口令） |
| `enc_rc4_owner_only.pdf` | CMP 第 1 页，仅 owner 口令 `ownerOnly321` | 无用户口令可直接打开 |
| `truncated_cmp_half.pdf` | CMP 原文件截半 | 触发 MuPDF 修复并暴露异常退出问题（待 P1 修正） |

## 8. P0 增量：`Clips` 与 `STROKE_TEXT` 原生映射（用户反馈后）

用户用数科阅读器检查 02/03 全页导出后反馈：02 除第 2 页外、03 全部页面因 `CLIP_PATH`/`STROKE_TEXT` 整页回退成 150 DPI 位图，放大后图表和文字发虚。随后在 P0 原型中补齐两类事件的原生映射，重新导出 **02 全部 29 页** 与 **03 全部 4 页**（输出目录 `poc/out/full_export_02_03_vector/`，本地生成、不入库）：

- **`clip_path`**：捕获阶段维护活动裁剪栈（页面坐标 pt）并为每个图元记录裁剪快照索引；写出阶段按规范 8.4 把每个 `Clip` 写成 `Path/Area`，`Path.Boundary` 相对于被修饰图元 `Boundary`，`AbbreviatedData` 相对于该裁剪 `Path` 自己的 `Boundary`，使用 `<ofd:Clips TransFlag="false">`。多 Clip 交集由多个 `<ofd:Clip>` 表达。
- **`stroke_text`**：MuPDF 对 PDF `Tr=2`（填充+描边）分别触发 `fill_text`/`stroke_text`，原型把两者写成独立的填充与描边 `TextObject`，描边对象带 `Stroke="true" Fill="false"` 与 `LineWidth`/`Cap`/`Join`/`MiterLimit`/`DashPattern`/`DashOffset`，子元素顺序按 XSD。
- **字体族解析**：03 的 PDF 把 `/BaseFont` 匿名成 `CIDFont+F1…F8`，直接写逻辑字体名时 OFDRW 回退到默认字体并丢失 Wingdings 3 项目符号。增量实现从 `FontFile2` 的 TrueType `name` 表（nameID 1）解析真实族名（Calibri、Microsoft YaHei、SimSun、PMingLiU、Wingdings 3、Arial），仅用于逻辑字体 `FontName/FamilyName`；按 D-17 仍应在 P1 改为嵌入字体。
- **修复实现 bug**：`fz_new_derived_device` 使用 `calloc` 分配设备内存，不运行 C++ 默认成员初始化；`current_clip_set` 被零初始化为 `0` 而不是 `-1`，导致 03 第 2 页文字被错误绑定到后续第一张图片的裁剪区。显式初始化后 03 第 2 页文字恢复完整。

### 全页矢量导出指标（150 DPI，白底，与源 PDF 同页渲染逐像素对比）

| 用例 | 模式（页数） | OFD 大小 | OFDRW 差异均值 / 最大 / 平均 MAE | zc310 差异均值 / 最大 / 平均 MAE | 严格校验 |
|---|---|---|---|---|---|
| CMP_RST_032 全部 29 页 | vector 29 / raster 0 | 1.46 MB（原 150 DPI 回退版 2.23 MB） | 1.40% / 4.24% / 0.89 | 1.35% / 4.19% / 0.80 | valid，0 错 0 警（115 文件） |
| Sifter-Tool SOP 全部 4 页 | vector 4 / raster 0 | 0.27 MB（原 150 DPI 回退版 1.48 MB） | 1.67% / 2.57% / 0.92 | 2.69% / 4.21% / 1.85 | valid，0 错 0 警（13 文件） |

- 02 的最差页为第 4 页（OFDRW 4.24%，主要来自字体字形宽度/抗锯齿差异）、第 7 页（3.51%）；第 16 页等带 800×600 原始图表的页面仍以原像素尺寸写入 OFD 图片资源，坐标轴、标签、说明文字全部是矢量对象；抽看第 16 页与源 PDF 几乎无差别。
- 03 四个页面均为真实文字对象 + 描边对象 + 原始图片资源；最差为第 2 页（OFDRW 2.57%），主要是逻辑字体替代与 glyph 宽度差异，文字内容、项目符号和图片位置均已恢复。
- 已知局限：仍只写逻辑字体（未嵌入 `FontFile`），03 的 `Microsoft YaHei`/`SimSun`/`PMingLiU`/`Wingdings 3` 依赖阅读器机器字体；02 的图表是 800×600 位图（源 PDF 本身分辨率上限）。数科兼容性待用户打开本批矢量 OFD 复核。
