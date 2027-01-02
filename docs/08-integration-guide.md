# 08 集成指南、限制清单与已知问题

本文面向调用方与交付验收，说明 `OFDium.dll` 的集成方式、交付物布局、验证方法、当前限制与已知问题。

## 1. 交付物与目录

通过 CMake 安装到指定前缀（下列布局以 `install/` 为例；验证新版本时使用独立空目录，避免混入旧文件）：

```
install/
├─ bin/OFDium.dll                 动态库（导出 6 个 C ABI 函数，含版本资源 1.0.0.0）
├─ bin/ofdium-cli.exe             调试/批量转换命令行
├─ lib/OFDium.lib                 导入库
├─ include/ofdium/ofdium.h        唯一公开头文件（C99 / C++ 兼容，C++ 下 namespace ofdium）
└─ share/doc/ofdium/
   ├─ README.md
   ├─ 04-ofd-writer-design.md
   ├─ 05-dll-api-design.md
   ├─ 08-integration-guide.md
   ├─ 09-limitations-and-known-issues.md
   ├─ 10-performance-comparison-report.md
   ├─ quality-baseline.md
   ├─ decisions.md
   ├─ third-party-notices.md
   └─ zlib-LICENSE.txt
```

运行时依赖：Windows x64、系统 UCRT 和与 MSVC v143 匹配的 x64 Visual C++ Redistributable。Release 使用 `/MD`，依赖 `MSVCP140.dll`、`VCRUNTIME140.dll`、`VCRUNTIME140_1.dll`；静态链接 MuPDF 和 zlib 不代表静态链接 CRT。Debug `/MDd` 仅用于开发。部署时让 CLI 与 `OFDium.dll` 同目录，不将开发机上的调试运行库复制给用户。MuPDF 为商业授权组件，不再分发其源码；最终对外分发须遵守与 Artifex 的许可合同。

## 2. 快速集成（纯 C）

```c
#include <ofdium/ofdium.h>

ofdium_options opt;
ofdium_options_init(&opt);              /* struct_size = sizeof(ofdium_options)（56 字节） */
opt.mode = OFDIUM_MODE_AUTO;            /* AUTO / VECTOR_ONLY / RASTER */
opt.font_policy = OFDIUM_FONT_POLICY_AUTO;

char err[512] = {0};
ofdium_error_code rc =
    ofdium_convert_file("input.pdf", "output.ofd", &opt, NULL, err, sizeof(err));
if (rc != OFDIUM_OK) {
    /* err 为 UTF-8 错误信息；ofdium_error_string(rc) 为稳定错误名 */
}
```

- 路径与口令使用 Windows 当前 ANSI 代码页（CP_ACP）普通窄字符（D-26/D-36）；错误/日志/报告为 UTF-8。
- 输出采用“临时文件 + 原子替换”，失败或取消不会留下半成品 OFD（D-12）。
- 报告固定自动写到 `<ofd_path>.report.json`（D-36），无需配置路径。
- 回调结构 `ofdium_callbacks` 支持进度、日志与返回非 0 取消；`user_data` 原样回传。
- 结构体首字段 `struct_size`：`ofdium_options_init` / `ofdium_callbacks_init` 必须调用；只追加字段，ABI 保持 v1（D-28/D-36）。

### 2.1 导出函数（仅 6 个）

| 函数 | 说明 |
|---|---|
| `ofdium_abi_version` | 返回 `OFDIUM_ABI_VERSION`（1） |
| `ofdium_version_string` | 返回 `"1.0.0"` |
| `ofdium_error_string` | 错误码 → 稳定英文名 |
| `ofdium_options_init` | 初始化选项结构与默认值（0 表示采用库默认） |
| `ofdium_callbacks_init` | 初始化回调结构 |
| `ofdium_convert_file` | 文件到文件转换，自动写出侧车报告 |

### 2.2 选项要点

| 字段 | 默认 | 说明 |
|---|---|---|
| `mode` | `AUTO` | `VECTOR_ONLY` 命中不支持特性返回 `UNSUPPORTED_FEATURE`（预算超限为 `BUDGET_EXCEEDED`），不写 OFD；`RASTER` 强制整页光栅 |
| `font_policy` | `AUTO` | `AUTO`：有可嵌入字体则嵌入，否则逻辑字体系统引用；`PREFER_TEXT`：替换为内置开源 Noto Serif / Source Han Serif SC；`PREFER_VISUAL`：字形轮廓化 |
| `first_page/last_page` | 0/0 | 1 起始闭区间；0 表示首页/末页 |
| `fallback_dpi` | 300 | 回退渲染 DPI（72..1200），受 `max_raster_pixels` 约束自动降 DPI 并告警 |
| `fallback_format` | PNG | `PNG` 或 `JPEG`；`jpeg_quality` 1..100 |
| `max_ops_per_page` | 2000000 | 单页图元上限；超限或触发裁剪、蒙版内部预算时记 `PAGE_BUDGET_EXCEEDED`，按转换模式处理 |
| `max_raster_pixels` | 64000000 | 单页位图像素上限；0 或 >=1000000 |

### 2.3 命令行

`ofdium-cli --version` 查看产品与 ABI 版本；`--help` 查看选项。示例：`ofdium-cli input.pdf output.ofd --mode auto --first 1 --last 2 --dpi 300`。页码从 1 开始，范围包含两端。`--` 可结束选项解析，以便传入以连字符开头的路径。数值须为不带符号的十进制整数，不接受尾随字符、越界值、重复选项或反向页区间。CLI 不回显口令，但命令行参数可能出现在进程列表中，敏感应用宜通过 DLL 传入口令。

退出码：0 为成功（包括帮助、版本），1 为转换失败，2 为参数错误。成功转换默认仅输出 `wrote ...`，降级详情看侧车报告。

## 3. 报告与诊断

- 报告 schema：`ofdium.report/1`；字段见 `docs/05-dll-api-design.md`。
- 关键字段：`result.error/error_code/message`、`summary`（各模式页数、`grade_counts`、`fallback_reason_counts`）、`pages[]`（`mode`、`grade`、`fallback_reasons`、`raster_dpi`、`objects`、`fonts[]` 含 `subset`、`warnings[]`）。
- 页级结构等级：A（全矢量无降级）、B（矢量但有降级告警）、C（整页光栅/强制 `RASTER`）、D（VECTOR_ONLY 失败页）。
- 所有回退必须带原因码（见 `docs/04-ofd-writer-design.md` 7.2）；禁止静默降级（D-03/D-07）。

## 4. 文档结构支持（P5）

- 元数据：PDF `Title/Author/Subject/Keywords/CreationDate/ModDate` 映射到 `OFD.xml` 的 `DocInfo` 对应字段；日期规范化为 `YYYY-MM-DD`；`Creator` 固定写 `OFDium` 并附 `CreatorVersion`。
- 书签：PDF 大纲树映射为 `Doc_0/Document.xml` 的 `<ofd:Outlines>` 嵌套 `OutlineElem`；目标页通过 `Goto/Dest(Type=Fit, PageID)` 指向输出页；页范围外的内部跳转被过滤，URI 书签保留。
- 链接：页面链接注释生成 `Doc_0/Annotations.xml` 与 `Doc_0/Annotations/Page_N.xml`（`Annot Type="Link"` + 透明 PathObject 的 `Actions`：`URI` 或 `Goto`）；同样进行页范围重映射。
- 未实现/显式省略：附件、自定义标引、签章、加密、Layer/OCG、表单字段、注释外观图形（高亮/水印等非链接注释不映射）。

## 5. 构建、测试与打包

```powershell
# 依赖：VS2022/MSVC x64、CMake>=3.28、MuPDF 1.28.7（third_party/mupdf 或 OFDIUM_MUPDF_ROOT）
cmake --preset release -DOFDIUM_REQUIRE_FULL_DEPS=ON
cmake --build --preset release
ctest --preset release --output-on-failure        # 完整验收要求无跳过项

cmake --preset debug
cmake --build --preset debug
ctest --preset debug --output-on-failure

cmake --install build/release --config Release --prefix build/check-install
./tools/package_deliverable.ps1 -BuildDir build/release -OutRoot build/check-package
```

发布包仅使用非 ASan 的 Release 构建，目标目录须避免与旧包重名。安装与打包都以 CMake 的安装规则为准。缺少 Python 或 lxml 时 XSD 测试必须失败；严格验收还须准备独立视觉工具和 `out/metrics_phaseB/summary.json`，不能把依赖跳过视为完整通过。

自动化度量（30 份非加密固定样本，外部工具 OFDRW 2.5.5 / zc310 0.3.2 / Python lxml）：

```powershell
python -B tools/ofdium_metrics.py --out build/metrics_final --baseline out/metrics_phaseB/summary.json
python tools\ofd_xsd_validate.py output.ofd --json out\xsd.json
```

## 6. 产品阶段历史验证基线

- 固定样本 31 份（30 非加密 + 1 加密）：全量度量通过，全部 18 XSD valid、zc310 strict valid。
- 本地 159 份语料向量模式扫描：回退页比例 0.87%（剩余显式回退均有原因码与书面结论）。
- 视觉/体积/性能基线见 `docs/quality-baseline.md`。

## 7. 已知限制与问题

详见 `docs/09-limitations-and-known-issues.md`；核心结论：

- 本版本只面向 Windows x64、基础 OFD（`Version=1.0`、`DocType=OFD`）；不生成 OFD-A/OFD-H、签章或加密。
- 扫描件只保证视觉无损，不做 OCR、不生成可搜索文字层（D-04）。
- 显式整页回退保留：非 Normal 混合模式（`BLEND_MODE`）、组 alpha<1/挖空组（`GROUP_TRANSPARENCY`）、Pattern（`PATTERN`）、非图片软蒙版（`SOFT_MASK`）、描边图案/渐变裁剪（`STROKE_CLIP`）、退化/无法归一化裁剪（`COMPLEX_CLIP`）、Type3 无法轮廓（`TYPE3_FONT`）、函数/网格着色（`MESH_SHADING`）。
- 系统字体引用（`FONT_SYSTEM_REFERENCE`）依赖阅读环境字体；`PREFER_TEXT`/`PREFER_VISUAL` 可自包含但分别带来替换外观或文本层丢失。
- CID-keyed CFF 子集保留的 Private/local subrs 约 8 MB 未裁剪；文本抽取/位置误差指标尚未纳入自动度量（D-39）。
- OFDRW 2.5.5 忽略 `RadialShd Eccentricity/Angle`，椭圆径向渐变请以 zc310 或标准阅读器验证（D-22/D-41）。
- 多阅读器矩阵（数科/福昕/WPS）按 D-37 取消；已用 OFDRW 2.5.5、zc310 0.3.2、18 XSD 与 zc310 strict 交叉验证。
- 性能：2000+ 页大文档全量矢量转换耗时较长（分钟级），适合批处理/后台任务；未做并行化与流式写出。
