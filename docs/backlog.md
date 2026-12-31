# 未完成任务清单（Backlog）

- 依据：`docs/07-roadmap-and-risks.md`、`docs/04-ofd-writer-design.md`、`docs/05-dll-api-design.md`、`docs/poc-report.md`、`docs/quality-baseline.md`
- 状态说明：`[x]` 已完成并验证；`[ ]` 未完成；P2 正在进行中
- 更新：2026-12-31（P1 完成、P2 启动）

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

- [ ] 语料库 v0 扩充：当前 `corpus/` 40 份、基线仅 3 份，规划目标 100–200 份（持续补充公开可分发/用户提供样本）
- [ ] 自动化度量工具：把 OFDRW/zc310/ImageCompare/XSD 校验整合为可重复执行的脚本或 `ofdium` 工具子命令
- [ ] 仓库内 18 个 XSD 接入自动化校验（当前用 zc310 validator；`references/xsd/` 尚未在测试中直接用 Schema 校验）
- [ ] 商业阅读器抽检矩阵：数科/福昕/WPS 对 P1 新输出复核并记录差异
- [ ] ABI v1 细节回归：更多 `struct_size`/截断/回调边界组合；跨编译器（clang-cl）验证

## P2 矢量主链路（进行中）

- [x] 路径填充/描边/虚线/线帽/线接/填充规则（基础已实现）
- [x] 路径裁剪 + 多 Clip 交集/嵌套裁剪栈（基础已实现）
- [x] 水平文字 `TextObject` + `TextCode`（位置、`DeltaX/DeltaY`、颜色、Alpha）
- [x] 图片资源 JPEG 直通/PNG 重编码/去重
- [x] 图元 Alpha、页面范围选择与重新编号
- [x] **页面几何专项**：`CropBox` 偏移、`/Rotate` 旋转页面与 `fz_bound_page`/`fz_run_page` 坐标一致性测试与修正（`tests/data/rotated_crop.pdf`，OFDRW 差异 1.28%）
- [x] **旋转文字**：按基线方向写 `TextObject` 的 `CTM`（支持 0°/90°/180°/270° 与任意旋转；仅镜像 `MIRRORED_TEXT` 回退；`tests/data/rotated_text.pdf`）
- [x] **旋转图片**：旋转/翻转放置图片的 `Boundary + CTM` 映射（`tests/data/rotated_image.pdf`，与 PDF 渲染差异 0.002%）
- [x] **捕获设备状态安全**：把 `std::vector`/`std::map` 从 `calloc` 分配的 `CaptureDevice` 移入独立 `CaptureState`（修复 Debug STL 崩溃）
- **复杂裁剪**：描边裁剪 `STROKE_CLIP`、文字裁剪 `TEXT_CLIP`、图片掩码裁剪 `IMAGE_CLIP`
- [ ] **裁剪边界**：退化/空裁剪、裁剪区完全在对象外、多 Clip 组合与 `FillRule` 对照测试
- [ ] **基础渐变**：轴向/径向渐变映射到 OFD（当前 `SHADING` 回退）
- [ ] **图片透明度/掩码**：SMask/ImageMask 合成到 PNG alpha，或按规范输出二值掩码
- [ ] **颜色空间**：CMYK/ICC/Indexed/专色转换到 OFD 可表达颜色空间，记录 `COLOR_CONVERTED`
- [ ] **字体嵌入基础**：源 PDF 嵌入 TrueType 写 `<ofd:FontFile>`（`FontName` 与字体内部名一致）；CFF→OTF 与子集化衔接 P3
- [ ] **AUTO 页内资源回滚与重试**：单页矢量写出失败时回滚资源池并改整页回退（`VECTOR_WRITE_FAILED`）
- [ ] **矢量覆盖率诊断**：`VECTOR_ONLY` 准确列出每个未覆盖特性/原因码；A/B/C/D 分布统计
- [ ] **办公/教材/扫描三类样本**视觉质量达标与基线扩充到更多页/文档

## P3 字体管线

- [ ] 嵌入字体完整流程：字体程序提取、`FontName` 一致性校验、整字体嵌入
- [ ] CFF（`FontFile3` 裸 CFF）→ OTF 包装或替换策略
- [ ] 子集化（先测试后启用；保留 GID/文本抽取/像素回归）
- [ ] 字体策略三选项完整实现：`AUTO` / `PREFER_TEXT` / `PREFER_VISUAL`（当前后两者返回 `UNSUPPORTED_FEATURE`）
- [ ] 系统字体引用（D-17）：逻辑字体名/族名规范化扩展、常见中文字体别名、各阅读器匹配固化
- [ ] `PREFER_TEXT` 内置开源替换字体接入与许可证登记
- [ ] Type3、无 ToUnicode/CMap、`CGTransform` 连字、竖排文字
- [ ] 字体错误/告警细化：`FONT_PROGRAM_UNUSABLE`、`FONT_SUBSTITUTED`、`FONT_OUTLINED`、`UNICODE_UNMAPPED`
- [ ] 字体专项样本集（公文五类字体、Type3、CFF、未嵌入、无 ToUnicode）与文本抽取/位置误差指标

## P4 高级图形与回退判定完善

- [ ] 渐变完整映射：色标离散化、Extend、径向参数、网格/函数着色
- [ ] Pattern/平铺图案、软蒙版、混合模式/透明组/隔离/挖空组的原生映射或逐项结论
- [ ] 复杂裁剪（文字/图片/描边裁剪）完整判定与实现
- [ ] 图像编码长尾：JBIG2/CCITT/JPX、CMYK/ICC、异常掩码
- [ ] 预算策略完善：图元上限、像素上限自动降 DPI、回退质量与体积优化
- [ ] 回退原因码与 `docs/04` 7.2 完全对齐（当前临时原因码 `SHADING`、`IMAGE_MASK` 等需归并）
- [ ] 基于完整语料的回退比例优化（降低 `CLIP_PATH` 以外的回退分布）

## P5 结构、性能与交付打磨

- [ ] 书签（Outline/大纲）输出
- [ ] 链接注释与元数据（标题/作者/创建修改时间等）映射到 `DocInfo`
- [ ] 性能与内存基线与优化：热点、大页数/大图、资源复用、流式写出
- [ ] 多阅读器兼容性矩阵（数科、福昕、WPS）与差异修正
- [ ] DLL 打包、版本信息、许可证声明（MuPDF、zlib、替换字体）与第三方声明
- [ ] 集成指南、限制清单、已知问题文档；API 冻结检查
- [ ] 错误注入与健壮性测试（畸形/超大/截断/压缩炸弹类样本、模糊测试）
- [ ] 最终验收语料通过校准后的阈值；D 级清零；交付物齐全

## P6 长尾与可选方向（不承诺日期）

- [ ] 真实语料长尾修复（新 PDF 导出器、特殊字体、异常结构）
- [ ] 区域/对象级局部回退研究（不作为 v1 承诺）
- [ ] 可选：`mutool` 集成 / OFD 输入 handler
- [ ] 可选：DLL 渲染 OFD→PNG、文字搜索定位等新 ABI 函数（用户提到后续可能需要）
- [ ] 依赖升级回归（MuPDF、zlib、阅读器）
