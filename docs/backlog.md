# 未完成任务清单（Backlog）

- 依据：`docs/07-roadmap-and-risks.md`、`docs/04-ofd-writer-design.md`、`docs/05-dll-api-design.md`、`docs/poc-report.md`、`docs/quality-baseline.md`
- 状态说明：`[x]` 已完成并验证；`[ ]` 未完成；P2 矢量主链路、P3 字体管线主体已完成（2026-12-31）
- 更新：2026-12-31（P3 收尾完成，下一步 P4）

## P0 技术验证（已完成）

- [x] out-of-tree 自定义 `fz_device` 捕获路径/文字/图片/裁剪
- [x] OFD 最小写出 + zc310 严格校验 + OFDRW/zc310 渲染对比
- [x] 数科阅读器兼容修复（路径局部坐标、`ImageObject` CTM、裁剪初始化）
- [x] 裁剪 `Clips`、描边文字、匿名 `BaseFont` 族名解析
- [x] 字体程序字节提取可行性、扫描件 DPI、加密/截断样本验证
- [x] P0 报告 `docs/poc-report.md`

## P1 工程骨架与首份基线

### 已完成

- [x] CMake 3.28+ / Presets（Release、Debug）+ MSVC `/W4 /WX` + `/MD`/`/MDd`
- [x] 内置 zlib 1.3.2（`third_party/zlib/`，D-29；不使用 vcpkg）
- [x] 公开 C ABI 头文件 `include/ofdium/ofdium.h`（C99/C++20 `namespace ofdium`）
- [x] `OFDium.dll` / `OFDium.lib`，仅导出 6 个规定函数
- [x] C ABI v1.0：文件接口、`ofdium_error_code`、窄字符路径（CP_ACP）、原子输出、取消、回执报告
- [x] 扁平 `src/` 实现（model/engine/capture/pipeline/ofd_writer/report/platform/abi）
- [x] OFD writer：确定性 XML/资源池/ID + zlib raw DEFLATE ZIP
- [x] 扫描件直通（JPEG 原始字节 / Flate→PNG）、`RASTER` 模式、整页回退
- [x] 基础矢量：路径、水平文字/描边文字、图片、路径裁剪（从 P0 移植）
- [x] 报告 `ofdium.report/1`：结果/输入/输出/选项/汇总/页/字体/告警
- [x] 单元测试、ABI 集成测试、纯 C 消费方测试（Release/Debug 全部通过）
- [x] 首份质量基线 `docs/quality-baseline.md`（3 份代表文档）

### 遗留待补

- [x] 语料库 v0 扩充：按用户确认取消，不再纳入本轮交付（D-37）
- [x] 自动化度量工具：`tools/ofdium_metrics.py` 整合转换、XSD 校验、zc310 strict、OFDRW/zc310 渲染与 ImageCompare，输出 `summary.json` / `summary.csv`；已跑通 27 份非加密固定夹具（另有 1 份加密口令样本）
- [x] 仓库内 18 个 XSD 接入自动化校验：`tools/ofd_xsd_validate.py` 编译全部 18 个 Schema 并按根元素校验包内 XML；CTest `ofdium.xsd` 覆盖正例与坏 XML 反例
- [x] 商业阅读器抽检矩阵：按用户确认取消，不再纳入本轮交付（D-37）
- [x] ABI v1 边界回归与跨编译器验证：补充 `struct_size`/错误缓冲截断/回调取消阶段/非法 CP_ACP 口令/预算边界等测试；MSVC Release/Debug 与 clang-cl 辅助构建均 4/4 通过（D-36 移除 report_path、password 改 CP_ACP）

## P2 矢量主链路（已完成）

- [x] 路径填充/描边/虚线/线帽/线接/填充规则（基础已实现）
- [x] 路径裁剪 + 多 Clip 交集/嵌套裁剪栈（基础已实现）
- [x] 水平文字 `TextObject` + `TextCode`（位置、`DeltaX/DeltaY`、颜色、Alpha）
- [x] 图片资源 JPEG 直通/PNG 重编码/去重
- [x] 图元 Alpha、页面范围选择与重新编号
- [x] **页面几何专项**：`CropBox` 偏移、`/Rotate` 旋转页面与 `fz_bound_page`/`fz_run_page` 坐标一致性测试与修正（`tests/data/rotated_crop.pdf`，OFDRW 差异 1.28%）
- [x] **旋转文字**：按基线方向写 `TextObject` 的 `CTM`（支持 0°/90°/180°/270° 与任意旋转；仅镜像 `MIRRORED_TEXT` 回退；`tests/data/rotated_text.pdf`）
- [x] **旋转图片**：旋转/翻转放置图片的 `Boundary + CTM` 映射（`tests/data/rotated_image.pdf`，与 PDF 渲染差异 0.002%）
- [x] **捕获设备状态安全**：把 `std::vector`/`std::map` 从 `calloc` 分配的 `CaptureDevice` 移入独立 `CaptureState`（修复 Debug STL 崩溃）
- [x] **复杂裁剪**：文字裁剪（`TEXT_CLIP` 字形轮廓转 `ClipPath`）、图片软蒙版裁剪（`IMAGE_CLIP` 将 `/SMask` 烘焙进 PNG alpha）、描边裁剪（`STROKE_CLIP` 仅由描边图案/渐变触发，保持显式回退并纳入诊断）
- [x] **裁剪边界**：退化/空裁剪（`COMPLEX_CLIP` 显式回退）、裁剪区完全在对象外、多 Clip 交集与偶奇 `FillRule` 归一化对照测试（`tests/data/clip_complex.pdf`、`clip_degenerate.pdf`）
- [x] **基础渐变**：轴向/径向渐变映射到 OFD `AxialShd`/`RadialShd`（17 色标离散化、`Extend` 位图、颜色转换告警；径向非相似变换回退 `SHADING`；`tests/data/shading.pdf`、`radial_shading.pdf`）
- [x] **图片透明度/掩码**：`/SMask` 与 `/ImageMask` 合成到 RGBA PNG alpha；极小图像/模板最近邻放大避免 OFDRW 双线性模糊（`tests/data/image_smask.pdf`、`image_stencil.pdf`）
- [x] **颜色空间**：CMYK/Indexed/ICC/专色通过 MuPDF 转换到 RGB 并记录 `COLOR_CONVERTED`；矢量和图像路径均有夹具（`cmyk.pdf`、`cmyk_image.pdf`、`indexed_image.pdf`）
- [x] **字体嵌入基础**：源 PDF 嵌入 TrueType（`FontFile2`）提取字体程序字节、解析 name 表并以内部 PostScript 名写 `FontName`/`<ofd:FontFile>`；报告 `strategy:"embedded"`（`tests/data/embedded_font.pdf`；CFF/子集化留在 P3）
- [x] **AUTO 页内资源回滚与重试**：每页写出预检 `preflight_page` 在独立资源池中验证；失败页未登记资源，按 `VECTOR_WRITE_FAILED` 改整页回退（`VECTOR_ONLY` 直接报错）；非有限几何预检有单元测试
- [x] **矢量覆盖率诊断**：`VECTOR_ONLY` 在错误信息与报告 `pages[].fallback_reasons` 列出该页全部原因码；报告增加 `pages[].grade` 与 `summary.grade_counts`（A/B/C/D 结构预判）
- [x] **办公/教材/扫描三类样本**视觉质量基线更新到 P2：01 扫描件直通、02 29 页矢量、03 4 页嵌入字体；21 份固定夹具全部通过 zc310 strict 校验并记录 OFDRW/zc310 差异（见 `docs/quality-baseline.md`）

## P3 字体管线（主体完成，细微调后置）

- [x] 嵌入字体完整流程：TrueType（`FontFile2`）与 OpenType/CFF（`FontFile3 /OpenType`）字体程序提取、内部 `name` 表校验、`FontName` 一致性、整字体嵌入（`.ttf`/`.otf`）
- [x] CFF（`FontFile3` 裸 CFF/Type1）处理策略：OpenType/CFF 直接嵌入；裸 CFF/Type1 明确告警 `FONT_PROGRAM_UNUSABLE`，AUTO 回退系统引用、`PREFER_TEXT` 替换、`PREFER_VISUAL` 轮廓化
- [x] 子集化（保留 GID 映射；TrueType 清空未用 glyf/OpenType 重建 CharStrings；失败的字体保留整字体并报告 `subset:false`；跨页共享一次子集结果，见 D-39）：`embedded_font.pdf` 295 KB→10 KB、`cff_opentype.pdf` 188 KB→94 KB、PREFER_TEXT CJK 18.2 MB→6.7 MB；OFDRW/zc310 视觉指标与整字体基线持平
- [x] 字体策略三选项完整实现：`AUTO` / `PREFER_TEXT` / `PREFER_VISUAL`（替换字体嵌入、轮廓化、报告策略与告警）
- [x] 系统字体引用（D-17）：逻辑字体名/族名规范化与常见中文字体别名扩展（STSong/PingFang SC 等；商业阅读器矩阵按 D-37 取消）
- [x] `PREFER_TEXT` 内置开源替换字体接入与许可证登记：拉丁 Noto Serif、CJK Source Han Serif SC（内置 TTC 子字体提取），见 `docs/third-party-notices.md`
- [x] Type3、无 ToUnicode/CMap、竖排文字：Type3 无法轮廓化时显式回退 `TYPE3_FONT`；无 ToUnicode 字形轮廓化并记 `UNICODE_UNMAPPED`；竖排文字输出 `ReadDirection="90"` + `DeltaY`
- [x] `CGTransform` 连字（多字符对应单字形）映射：IR 字形簇 + `CodePosition/CodeCount/GlyphCount/Glyphs` 写出；仅内嵌/替换字体写 GID，`DeltaX/DeltaY` 按绘制字形序列计算；非内嵌字体连字轮廓化（D-39）
- [x] 字体错误/告警细化：`FONT_PROGRAM_UNUSABLE`、`FONT_SUBSTITUTED`、`FONT_OUTLINED`、`UNICODE_UNMAPPED`
- [x] 字体专项样本集：TrueType/OTF(CFF)/裸 CFF、未嵌入替换、Type3、无 ToUnicode、竖排（`tests/data/embedded_font.pdf`、`cff_opentype.pdf`、`cff_raw.pdf`、`cjk_substitute.pdf`、`vertical_text.pdf`、`unmapped_unicode.pdf`、`type3.pdf`）
- [ ] 文本抽取/位置误差指标纳入自动度量（后置到 P4/P5 微调窗口，按用户确认先收尾当前成果再进 P4）
- [ ] 微调：CID-keyed CFF 的 Private/local subrs 进一步裁剪（当前保留原始 local subrs，大 CJK 子集仍有约 6–8 MB，收益有限后置）

## P4 高级图形与回退判定完善（已完成，2027-01-01）

- [x] 渐变完整映射：色标离散化（17 色标）、Extend 位图、径向参数（任意仿射 CTM 的 `Eccentricity/Angle` 椭圆参数，D-41）；函数型/网格着色（type 1/4–7）结论为显式回退 `MESH_SHADING`（OFD Gouraud/LaGouraud 不完整覆盖其语义）
- [x] Pattern/平铺图案、软蒙版、混合模式/透明组/隔离/挖空组的原生映射或逐项结论：normal 混合 + alpha=1 + 非挖空透明组（含隔离/声明色彩空间）等价展平（D-40）；Pattern/软蒙版/非 Normal 混合/alpha<1/挖空组保持显式回退（D-34）。镜像/反射文字改用 `TextObject CTM` 原生输出（D-40）
- [x] 复杂裁剪（文字/图片/描边裁剪）完整判定与实现（P2 已实现文字/图片/偶奇裁剪；P4 结论：描边图案/渐变裁剪保持 `STROKE_CLIP`、退化裁剪保持 `COMPLEX_CLIP` 显式回退）
- [x] 图像编码长尾：JBIG2/CCITT/JPX、CMYK/ICC、异常掩码：统一经 MuPDF 解码，非 RGB/灰度显式转 RGB 后 PNG 重编码（`IMAGE_REENCODED`/`COLOR_CONVERTED`），失败显式 `IMAGE_DECODE_FALLBACK`；新增 `cmyk_jpeg.pdf` 与本地 CCITT/ICC 语料验证（D-42）
- [x] 预算策略完善：图元上限（捕获阶段提前停止追加，D-43）、像素上限自动降 DPI（`RASTER_DPI_CLAMPED` 告警，72 DPI 仍超限返回 `BUDGET_EXCEEDED`）、回退栅格格式/JPEG 质量控制
- [x] 回退原因码与 `docs/04` 7.2 对齐：补齐 `SHADING`、`TYPE3_FONT` 行；`docs/04` 7.2 与 `src/model.h` 常量对齐（历史保留常量不删除）
- [x] 基于完整语料的回退比例优化：本地 159 份语料向量模式扫描回退页 3.62%→0.87%（`GROUP_TRANSPARENCY` 41→4、`MIRRORED_TEXT` 12→0；剩余 BLEND_MODE 8、GROUP_TRANSPARENCY 4、COMPLEX_CLIP 1；30M/5M 两份大文件扫描超时待性能/预算阶段排查）

## P5 结构、性能与交付打磨（已完成，2027-01-01）

- [x] 书签（Outline/大纲）输出：PDF 大纲树映射 `Document.xml/Outlines`（`Goto/Dest` + 嵌套子节点，D-44）
- [x] 链接注释与元数据（标题/作者/创建修改时间等）映射到 `DocInfo`：`OFD.xml/DocInfo` 与 `Doc_0/Annotations*`（URI/Goto，页范围重映射）；新增 `structure.pdf` 夹具与单测/ABI 测试
- [x] 性能与内存基线与优化：记录典型小文档与 943 页/2143 页大文档基线（见 `docs/quality-baseline.md`）；未做并行/流式写出（列入限制清单）
- [x] 多阅读器兼容性矩阵（数科、福昕、WPS）：按 D-37 取消，保留 OFDRW 2.5.5 / zc310 0.3.2 / 18 XSD 交叉验证结论与 OFDRW 径向渐变局限登记
- [x] DLL 打包、版本信息、许可证声明（MuPDF、zlib、替换字体）与第三方声明：版本资源 0.1.0.0、CMake install、`tools/package_deliverable.ps1`、`docs/third-party-notices.md`
- [x] 集成指南、限制清单、已知问题文档；API 冻结检查：`docs/08`、`docs/09`；导出符号 6 个、options 56 字节、报告侧车路径校验通过
- [x] 错误注入与健壮性测试：新增 `ofdium.robustness`（空/截断/损坏/超大流声明与 120 组确定性损坏输入）
- [x] 最终验收语料通过校准后的阈值；D 级清零；交付物齐全：固定样本 31 份（30 非加密）度量 30/30 通过，grade A21/B6/C5/D0，XSD + zc310 strict 全通过；Release/Debug ctest 5/5

## P6 长尾与可选方向（不承诺日期）

- [x] 性能阶段 A（D-45）：文档级字体程序缓存/跨页 `shared_ptr` 共享、替换字体缓存、容器预分配；`p5-baseline` 保留对比
- [x] 性能阶段 B（D-46）：页面级流式管线 + 流式 ZIP 写出 + 资源流式化（临时 spool + 原子提交，ZIP 顺序/输出保持兼容）；5M 943 页 → 约 12s/31MB，30M 2143 页 → 31s/47.8MB 且 strict valid
- [x] 字体资源别名歧义与缺 cmap 映射修复（D-47）：同名嵌入/系统字体按变体分键 + 字体 buffer 比对；缺 Unicode cmap 的嵌入字符强制 1:1 `CGTransform`
- [ ] 真实语料长尾修复（新 PDF 导出器、特殊字体、异常结构）
- [ ] 区域/对象级局部回退研究（不作为 v1 承诺）
- [ ] 可选：`mutool` 集成 / OFD 输入 handler
- [ ] 可选：DLL 渲染 OFD→PNG、文字搜索定位等新 ABI 函数（用户提到后续可能需要）
- [ ] 依赖升级回归（MuPDF、zlib、阅读器）
