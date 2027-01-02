# 09 限制清单与已知问题

> 更新时间：2027-01-01（安全与质量治理 P2）

## 1. 范围限制（设计决定）

| 项目 | 结论 | 依据 |
|---|---|---|
| 平台 | Windows x64（不做 x86/arm64） | D-15 |
| 输出格式 | GB/T 33190-2016 基础 OFD（`Version=1.0`、`DocType=OFD`） | D-06 |
| 签名/加密/OFD-A/OFD-H | 不支持 | D-06 |
| 扫描件 | 只保证视觉无损；不做 OCR/双层文字 | D-04 |
| 内存/流式接口 | 仅文件接口（`ofdium_convert_file`） | D-25 |
| 回退粒度 | 整页回退（不做对象级局部回退） | D-03 |
| 语料扩充/商业阅读器矩阵 | 已取消（保持 OFDRW/zc310/XSD 自动校验） | D-37 |
| ABI | 纯 C、6 个导出函数、`struct_size` 可扩展、v1 冻结 | D-08/D-28/D-36 |

## 2. 显式回退原因码（非缺陷，按 D-03/D-07 必须记录）

| 原因码 | 触发条件 | 处理 |
|---|---|---|
| `BLEND_MODE` | PDF 非 Normal 混合模式 | 整页光栅回退 |
| `GROUP_TRANSPARENCY` | 透明组 alpha<1 或挖空组 | 整页光栅回退（normal+alpha=1 非挖空组已等价展平，D-40） |
| `PATTERN` | 平铺 Pattern 填充/描边 | 整页光栅回退 |
| `SOFT_MASK` | 非图片图元使用亮度/alpha 软蒙版 | 整页光栅回退（图片 SMask 已烘焙到 PNG alpha） |
| `STROKE_CLIP` | 描边图案/渐变触发描边裁剪 | 整页光栅回退 |
| `COMPLEX_CLIP` | 退化零面积/无法归一化偶奇裁剪 | 整页光栅回退 |
| `TYPE3_FONT` | Type3 字体且 MuPDF 无法提供字形轮廓 | 整页光栅回退 |
| `MESH_SHADING` | 函数型（type 1）或网格（type 4–7）着色 | 整页光栅回退 |
| `SHADING` | 退化/无效渐变参数或不能保持等色线方向的轴向渐变 | 整页光栅回退（旋转/非均匀缩放的径向渐变已原生映射，D-41） |
| `IMAGE_DECODE_FALLBACK` | 图像解码失败或无有效像素 | 整页光栅回退 |
| `PAGE_BUDGET_EXCEEDED` | 超过 `max_ops_per_page` 或触发裁剪、蒙版内部保护（D-53） | 整页光栅回退；VECTOR_ONLY 返回 `BUDGET_EXCEEDED` |
| `VECTOR_WRITE_FAILED` | AUTO 矢量页写出预检失败 | 回滚资源并整页回退 |
| `RASTER_RENDER_FAILED` | 回退渲染失败 | 转换失败 |
| `UNSUPPORTED_EVENT` | 未知事件或标量线宽无法表示的非相似描边 | 整页回退 |

告警类（非回退）：`COLOR_CONVERTED`、`IMAGE_REENCODED`、`RASTER_DPI_CLAMPED`、`FONT_SYSTEM_REFERENCE`、`FONT_PROGRAM_UNUSABLE`、`FONT_SUBSET_FAILED`、`FONT_SUBSTITUTED`、`FONT_OUTLINED`、`UNICODE_UNMAPPED`、`PDF_REPAIRED`、`MUPDF_WARNING`。

## 3. 字体相关已知限制

- 系统字体引用（`AUTO` 默认，D-17）依赖阅读环境字体；缺字体或不同阅读器的替代策略会导致字形/布局差异，报告会记录 `FONT_SYSTEM_REFERENCE`。
- `PREFER_TEXT` 替换字体为内置 Noto Serif（拉丁）/Source Han Serif SC（CJK）；替换会改变外观，但不丢文本；缺字时该文本段轮廓化。
- `PREFER_VISUAL` 轮廓化保持视觉但丢失文本层（报告 `FONT_OUTLINED`）。
- 字体子集化保留 GID；TrueType 清空未用 glyf；OpenType/CFF 重建 CharStrings，未用写 endchar；CID-keyed CFF 的 Private/local subrs 未裁剪，大 CJK 替换字体子集仍约 6–8 MB（D-39）。
- `CGTransform` 仅对多字符→单字形连字写出；非内嵌字体连字改为轮廓化（D-39）。
- Type3 字体当前无法轮廓化时整页回退 `TYPE3_FONT`。
- 文本抽取/位置误差指标尚未纳入自动度量（后置项，D-39）。

## 4. 图形/图像/结构已知限制

- 非图片软蒙版、Pattern、非 Normal 混合模式、组 alpha<1/挖空组：OFD 1.0 无等价原生语义，显式整页回退。
- 图像长尾（CMYK/ICC/Indexed/CCITT/JBIG2/JPX）解码转 RGB PNG，统一记 `IMAGE_REENCODED`/`COLOR_CONVERTED`；JPX/JBIG2 可用性取决于 MuPDF 构建开关，失败时显式回退。
- 图片 SMask 烘焙为 RGBA PNG；极小图像（≤16 px）按 D-32 最近邻整数放大。
- 仅映射元数据、书签（大纲）与链接注释；不映射附件、自定义标引、签章、加密、OCG 图层、表单字段与非链接注释外观。
- 书签/链接内部跳转若目标页不在 `first_page..last_page` 输出范围内会被过滤；URI 保留。

## 5. 验证与兼容性说明

- 固定样本 31 份（30 非加密 + 1 加密）：Release/Debug `ctest` 通过（unit/abi/c_consumer/xsd/robustness），全量度量 18 XSD + zc310 strict + OFDRW/zc310 渲染对比通过。
- 本地语料 159 份向量模式扫描：回退页 0.87%；剩余显式回退均记录原因码。
- OFDRW 2.5.5 忽略 `RadialShd` 的 `Eccentricity/Angle` 属性，椭圆径向渐变在 OFDRW 下会按圆渲染；zc310 输出与 PDF 一致（0.48%）。按 D-22 不以 OFDRW 否定符合标准的输出。
- 商业阅读器（数科/福昕/WPS）兼容矩阵按 D-37 取消；未做该矩阵的实测承诺。
- 性能：阶段 A（D-45）文档级字体缓存与阶段 B（D-46）页面级流式管线 + 流式 ZIP 已完成（详见 `docs/10-performance-comparison-report.md`）：`5M.pdf`（943 页）约 156.9 s/618.8 MB → 12.5 s/31 MB，`30M.pdf`（2143 页）31 s/47.8 MB 且 zc310 strict valid；峰值内存不再随页数线性增长。未实现并行页处理与图片资源跨页并行编码。典型小样本（2 页）Release 转换 < 0.1 s。
- 健壮性：空文件、截断、随机字节损坏、超大长度声明输入均返回错误码、不崩溃、不留半成品（`ofdium.robustness`）。

## 6. 后续可选方向（P6，不承诺日期）

- 区域/对象级局部回退；Pattern/软蒙版/混合模式原生或近似表达；网格/函数着色映射到 Gouraud/LaGouraud。
- 字体子集 local subrs 进一步裁剪、文本抽取/位置误差自动度量、大文档并行化/流式写出。
- 可选：`mutool` 集成 / OFD 输入 handler / DLL 渲染 OFD→PNG 与文字搜索定位等新 ABI 函数。
