# OFDium 交接文档（P0–P3）

> 交接日期：2026-12-31  
> 仓库：`D:\Workspace\Projects\Pdf2Ofd`  
> 当前分支：`develop`（工作区干净时）  
> 最近功能提交：`ab0b0a3 feat(p3): font embedding policies, CFF handling, vertical text and ABI revision`  
> 主工具链：VS2022 / MSVC x64（Release `/MD`、Debug `/MDd`，`/W4 /WX`，C++20）  
> 说明：本文件是给后续新会话的直接接手材料；所有长期设计约定仍以 `docs/decisions.md` 与 `docs/04`/`docs/05` 为准。

---

## 1. 目标

- 开发 Windows x64 C++ DLL **`OFDium.dll`**，将 PDF 转换为符合 **GB/T 33190-2016** 的 OFD（`DocType="OFD"`、`Version="1.0"`）。
- 使用 **MuPDF 1.28.7 商业 SDK**（out-of-tree 自定义 `fz_device` 捕获绘制事件），不修改 MuPDF 源码、不引入 vcpkg。
- 视觉一致优先，其次文本语义/可检索性，最后才是纯矢量和体积：
  - 能原生表达的路径/文字/图片/渐变/裁剪尽量矢量输出；
  - 无法表达或风险过高时显式整页回退为光栅图，并写入原因码与报告；禁止静默降级。
- 只做文件接口的纯 C ABI v1（6 个导出函数），公开头文件 `include/ofdium/ofdium.h`；报告自动写到 `<ofd_path>.report.json`。
- 当前阶段目标：**先完成全部功能实现，后期再做视觉/体积微调**（用户原话：“这两个都不需要了，先把功能都实现了后面在微调吧”）。
- P0、P1、P2、P3 主体已经完成；下一步主要进入 P4（高级图形与回退判定完善）和 P5（结构/性能/交付）。

---

## 2. 约束与偏好

### 2.1 项目硬约束（不可悄悄改变）

- 文档与面向用户的回复用中文；代码标识符、文件名、命令、API 名称保持英文。
- 文本文件 UTF-8（无 BOM）、LF 换行、末尾保留换行；仓库 `CMakeLists.txt` 历史上带 BOM，修改时注意不要扩散。
- 视觉一致优先于文本语义，文本语义优先于纯矢量与体积（D-02）。
- 所有回退必须显式：原因码 + 告警/报告；禁止静默降级（D-03、D-07）。
- `engine` 模块是唯一允许包含 MuPDF 头文件的模块；`model`/`ofd_writer`/`report` 不依赖 MuPDF；IR 不依赖 MuPDF/OFD XML 结构。
- 对外 ABI 为纯 C、UTF-8 字符串（路径/口令除外）、结构体首字段 `struct_size`；不得跨 ABI 暴露 C++ 类型或异常。
- 公开头文件只能导出 6 个函数：`ofdium_abi_version`、`ofdium_callbacks_init`、`ofdium_convert_file`、`ofdium_options_init`、`ofdium_error_string`、`ofdium_version_string`。
- ABI 经用户评审修订（D-36，2026-12-31）：
  - 移除 `ofdium_options.report_path`，`ofdium_options` 由 64 字节改为 **56 字节**；
  - 报告固定自动写到 `<ofd_path>.report.json`；
  - `options.password` 改为普通窄字符（CP_ACP），内部转 UTF-8 给 MuPDF。
- 默认及交付编译器保持 **VS2022 / MSVC x64**。clang-cl 只做 P1 遗留的辅助跨编译器验证（不改变默认 Preset/产物/ABI）。
- 用户明确取消（D-37）：
  - 不再要求语料库扩充到 100–200 份与 manifest；
  - 不再要求数科/福昕/WPS 商业阅读器抽检矩阵。
- 用户偏好：**先实现全部功能，后期再微调阈值、体积、UI/兼容性**；中途提问时不要停止任务，回答后继续完成手头工作。
- 当前系统 ANSI 代码页为 CP950；PowerShell 控制台中文可能乱码，向 Python 标准输入通过 here-string 直接传中文字面量曾导致文件被写成 `?`（见第 5 节失败方案）。

### 2.2 环境与外部工具路径

- 仓库根：`D:\Workspace\Projects\Pdf2Ofd`
- MuPDF SDK：`D:/Workspace/SDK/mupdf`（`include/`、`release/libmupdf.lib`、`debug/`）
- MuPDF 源码参考：`D:\Workspace\OpenSource\mupdf`（查 API/渲染器行为用）
- JDK 21：`D:\Workspace\Tools\jdk-21\bin\java.exe`
- OFDRW 2.5.5：`D:\Workspace\Tools\ofdrw-2.5.5\lib`
- zc310 validator：`D:\Workspace\Tools\ofd-zc310-0.3.2\ofd-validator-windows-amd64\ofd-validator\ofd-validator.exe`
- zc310 converter：`D:\Workspace\Tools\ofd-zc310-0.3.2\ofd-converter-windows-amd64\ofd-converter\ofd-converter.exe`
- Java 度量类源码：`poc/tools/OfdRender.java`、`poc/tools/ImageCompare.java`；`poc/tools/java-classes/` 被 `.gitignore` 忽略，度量脚本会自动用 `javac` 编译到 `out/metrics*/java_classes/`。
- Python：PATH 上的 `python` 为 `D:\Program Files\Python314\python.exe`（带 `lxml`）；CMake 找 Python 时显式用 `find_program(OFDIUM_PYTHON)` 避免误选无 `lxml` 的 Python315。
- 本地验证输出目录：`out/`（忽略提交）；构建目录：`build/release`、`build/debug`、`build/clang-cl`（均忽略提交）。
- 本地语料：`corpus/`（约 40+ 份，忽略提交）；固定样本：`tests/data/`（28 份 PDF 已提交）。

---

## 3. 已完成工作

### 3.1 P0 / P1 基础设施

- 自定义 `fz_device` 捕获路径、文字、图片、裁剪、渐变、组/蒙版事件；P0 验证报告见 `docs/poc-report.md`。
- CMake 3.28+ / Presets（`release`、`debug`）/ Visual Studio 17 2022 / x64；`/W4 /WX`；Release `/MD`、Debug `/MDd`。
- 公开 C ABI v1：`include/ofdium/ofdium.h`；仅 6 个导出函数；C++ 下 `namespace ofdium` 包裹（D-27）。
- 扁平 `src/`（无子目录）：`abi.cpp`、`pipeline.*`、`engine.*`、`capture.*`、`model.*`、`ofd_writer.*`、`report.cpp`、`platform.*`。
- 内置 zlib 1.3.2（`third_party/zlib/`，D-29）；OFD writer 确定性 ZIP/ID/资源池/原子写。
- `tools/ofdium_cli.cpp` 调试 CLI；`tests/data/` 固定样本与 `tests/data/README.md`。
- P1 基线 `docs/quality-baseline.md`；P1 遗留工具（下方 3.4）已完成。

### 3.2 P2 矢量主链路（已完成）

- 页面几何：CropBox 偏移、`/Rotate` 页面旋转、旋转文字（TextObject CTM）、旋转图片（ImageObject Boundary+CTM）。
- 渐变：轴向 `AxialShd`、径向 `RadialShd`（17 色标离散化、`Extend`、颜色转换告警；径向非相似变换回退 `SHADING`）。
- 裁剪：
  - 普通路径裁剪 + 多 `Clip` 交集；
  - 文字裁剪（`fz_outline_glyph` → `ClipPath`）；
  - 偶奇裁剪在捕获阶段按轮廓包含深度重定向并写 `Rule="NonZero"`（规避 OFDRW/zc310 忽略 `Rule="Even-Odd"` 的问题，D-31）；
  - 图片 SMask 裁剪把透明度烘焙进 PNG alpha；
  - 退化裁剪显式回退 `COMPLEX_CLIP`；`STROKE_CLIP`（仅描边图案/渐变触发）保留显式回退（D-34）。
- 图片：JPEG 直通、PNG 重编码/去重、`ImageMask` 着色 RGBA PNG、透明 alpha；对 ≤16 px 极小图像/模板最近邻整数放大避免 OFDRW 双线性模糊（D-32）。
- 颜色：CMYK/Indexed/ICC/专色经 MuPDF 转 RGB 并记录 `COLOR_CONVERTED`；图片重编码记录 `IMAGE_REENCODED`。
- 字体嵌入基础：PDF `FontFile2` TrueType 提取、`name` 表解析、`<ofd:FontFile>` 嵌入、内部 `FontName`。
- AUTO 页级写出预检：`preflight_page` 在独立资源池验证该页 XML，失败回滚并按 `VECTOR_WRITE_FAILED` 整页回退；非有限几何 `fmt_num` 抛异常被预检捕获。
- 矢量覆盖率/分级：`VECTOR_ONLY` 错误与报告列出完整原因码；报告新增 `pages[].grade` 与 `summary.grade_counts`（A/B/C/D 结构预判，D-33）。
- P2 基线与固定样本见 `docs/quality-baseline.md:68`。

### 3.3 P3 字体管线主体（已完成）

- 嵌入字体：
  - `FontFile2` TrueType → `.ttf` 整字体嵌入；
  - `FontFile3 /OpenType`（`OTTO` 或 TrueType 轮廓）→ `.otf`/`.ttf` 整字体嵌入；
  - `FontName` 取字体 name 表 nameID 6，缺失回退 nameID 1；支持 BaseFont、去子集前缀名、Type0 后代字体名、字体内部名多别名匹配。
- 裸 CFF（`Type1C`/`CIDFontType0C`）或 Type1：记录 `FONT_PROGRAM_UNUSABLE`；AUTO 回退系统引用，`PREFER_TEXT` 替换，`PREFER_VISUAL` 轮廓化。
- 字体策略三选项（D-38）：
  - `AUTO`：源可嵌入则嵌入，否则系统引用 `FONT_SYSTEM_REFERENCE`；
  - `PREFER_TEXT`：拉丁用 MuPDF 内置 **Noto Serif**（OTF，约 283 KB），CJK 用 MuPDF 内置 **Source Han Serif SC**（从内置 TTC 子字体提取为独立 OTF），报告 `substituted` + `FONT_SUBSTITUTED`；替换字库缺字时轮廓化避免缺字；
  - `PREFER_VISUAL`：不可嵌入字体用 `fz_outline_glyph` 转 `PathObject`（保留填充/描边），报告 `outlined` + `FONT_OUTLINED`。
- `UNICODE_UNMAPPED`：无可靠 Unicode 映射的字形轮廓化而非整页回退，报告告警 `UNICODE_UNMAPPED`/`FONT_OUTLINED`。
- 竖排文字：输出 `ReadDirection="90"` + `DeltaY`（`CharDirection` 默认 0），不再回退 `VERTICAL_TEXT`。
- Type3：尝试轮廓化；当前 MuPDF 不提供 Type3 轮廓时显式整页回退 `TYPE3_FONT`。
- 系统字体别名扩充：STSong/STKaiti/STFangsong/PingFang SC 等。
- 许可登记：`docs/third-party-notices.md`。
- P3 固定样本已加入 `tests/data/`（详见 `tests/data/README.md`）：
  - `embedded_font.pdf`（TrueType）
  - `cff_opentype.pdf`（OTF/CFF 嵌入）
  - `cff_raw.pdf`（裸 CFF，告警/替换）
  - `cjk_substitute.pdf`（未嵌入 CJK，带 ToUnicode）
  - `vertical_text.pdf`（`Identity-V` 中文竖排）
  - `unmapped_unicode.pdf`（无 ToUnicode，轮廓化）
  - `type3.pdf`（Type3 回退）
- P3 基线见 `docs/quality-baseline.md:115`；验证结果：`cff_opentype` OFDRW 0.46%、`unmapped_unicode` 0.61%、`type3` 回退 0.18%、竖排 1.71%；`PREFER_TEXT` 拉丁替换约 1.20%、CJK 替换（18.23 MB OFD，整字体）约 1.05%。

### 3.4 P1 遗留工具与回归（已完成）

- `tools/ofdium_metrics.py`：整合转换、XSD 校验、zc310 strict、OFDRW/zc310 渲染、ImageCompare；输出 `out/metrics*/summary.json`、`summary.csv`。
- `tools/ofd_xsd_validate.py`：编译 `references/xsd/` 全部 18 个 XSD，按根元素校验包内 XML；支持 CLI 和模块调用。
- `tests/test_xsd.py` → CTest `ofdium.xsd`：覆盖 10 份夹具正例 + 故意破坏 `Size` 的坏 XML 反例。
- ABI 边界回归：`tests/test_abi.cpp` 增加 `struct_size` 0/偏小/偏大、error 缓冲截断/零长度/NULL、回调各阶段取消、负向/空 user_data、口令 CP_ACP 非法字节、预算超限、路径冲突、侧车报告等。
- clang-cl 辅助验证：`build/clang-cl` 构建并 4/4 测试通过（详见第 8 节）。

### 3.5 ABI 修订（D-36）已落地

- `include/ofdium/ofdium.h`：`ofdium_options` 56 字节，无 `report_path`；`password` 为 CP_ACP 窄字符。
- `src/abi.cpp`：`options.password` 通过 `platform::acp_to_utf8` 校验/转换；`opts.report_path = opts.ofd_path + L".report.json"`；自动写侧车报告。
- `tools/ofdium_cli.cpp` 移除 `--report`；`tools/ofdium_metrics.py` 和测试改为读取 `<ofd_path>.report.json`。
- 文档同步：`docs/05`、`docs/02`、`docs/04`、`docs/decisions.md`（D-36）、`README.md`。

---

## 4. 当前状态

- 分支/提交：
  - `develop`：`ab0b0a3`（已推送 `origin/develop`），本交接文档提交后会再前进一个提交；
  - `main`：`0439c31`（落后 develop 两个功能提交 + 本交接文档提交；且 `0439c31` 中的 `docs/decisions.md`、`docs/quality-baseline.md`、`tests/data/README.md` 含之前误写入的 `?` 乱码，已在 develop 修复）；
  - `poc/p0`：`0439c31`（保留历史分支）。
- 工作区：交接前为干净状态（本文件写入后需提交）。
- 测试：
  - MSVC Release：`ctest --preset release` 4/4 通过（`ofdium.unit`、`ofdium.abi`、`ofdium.c_consumer`、`ofdium.xsd`）。
  - MSVC Debug：`ctest --preset debug` 4/4 通过。
  - clang-cl 辅助构建：`ctest --test-dir build/clang-cl` 4/4 通过。
  - 固定样本：`tests/data/` 28 份 PDF（27 份非加密 + 1 份 `encrypted_rc4.pdf`）；`python tools/ofdium_metrics.py --out out/metrics_p3_all` 27/27 通过，全部通过 18 XSD 与 zc310 strict。
- 已实现的 OFD 矢量能力：页面旋转/CropBox、水平/旋转/竖排文字（含内嵌 TTF/OTF、替换、轮廓化）、路径填充/描边/虚线、裁剪（路径/文字/偶奇/图片 SMask）、轴向/径向渐变、图片 JPEG 直通/PNG/SMask/ImageMask/颜色转换。
- 已知显式回退：`PATTERN`、`STROKE_CLIP`（仅描边图案/渐变）、`SOFT_MASK`（非图片图元）、`BLEND_MODE`、`GROUP_TRANSPARENCY`、`MESH_SHADING`、`TYPE3_FONT`（无法轮廓时）、`COMPLEX_CLIP`、径向非相似变换 `SHADING`、超预算 `PAGE_BUDGET_EXCEEDED`。
- 报告自动写到 `<ofd_path>.report.json`；`source_page` 为 1 起始源页号，`pages[].grade` 为结构预判。

---

## 5. 阻塞项

- **硬阻塞：无**。
- 软限制 / 需注意：
  1. **字体子集化未做**：`PREFER_TEXT` CJK 和整字体嵌入会让 OFD 很大（例如 `cjk_substitute.pdf` 的 `PREFER_TEXT` 输出约 18.23 MB）；留待体积微调阶段。
  2. **CGTransform 连字（多字符→单字形）未做**；文本抽取/位置误差指标尚未纳入自动度量。
  3. **Type3 轮廓化失败**：MuPDF `fz_outline_glyph` 对当前 Type3 样本返回空，已显式回退 `TYPE3_FONT`；若后续要支持，需要自行解析 Type3 CharProc 或替换方案。
  4. **clang-cl 仅辅助**：本地没有独立 LLVM 安装，使用 VS 离线包内 clang-cl 17.0.3；其版本低于 MSVC 14.44 STL 要求（需要 `-D_ALLOW_COMPILER_AND_STL_VERSION_MISMATCH`），且不能把 `lld-link.exe` 放在 clang-cl 同目录（MuPDF 静态库为 MSVC LTCG，会报 “is not a native COFF file”）。正式构建/交付仍必须用 VS2022。
  5. **`main` 分支未同步**：当前最新代码与文档修复只在 `develop`；`main` 还包含乱码文档。决定合并后执行 `git checkout main && git merge --ff-only develop && git push origin main`。
  6. **Git 推送代理不稳定**：偶发 `CONNECT tunnel failed, response 403` / SSL EOF，重试 2–4 次通常成功。
  7. **环境依赖**：度量脚本需要本机路径的 Java/OFDRW/zc310/p0_probe；`ofdium.xsd` 需要 PATH Python 安装 `lxml`（当前 Python314 可用，Python315 不可用）。

### 失败过的方案/踩坑记录（避免新会话重复）

- **PowerShell here-string 管道给 Python 写中文**：`@'...中文...'@ | python -X utf8 -` 在 CP950 控制台下把中文变成 `?`，曾损坏 `docs/decisions.md` D-31~D-35、`docs/quality-baseline.md` P2 段、`tests/data/README.md`；已在 `develop` 修复。**以后修改含中文文件请用 `edit`/`write` 工具，或只给 Python 传 ASCII 路径、从 UTF-8 文件读中文**。
- **报告路径**：原 `options.report_path` 被用户认为无用，已移除；不要重新加回字段（除非用户要求 ABI v2）。
- **OFDRW 偶奇裁剪**：直接写 `Rule="Even-Odd"` 会被 OFDRW/zc310 当 NonZero 填满环；已改为轮廓重定向 + `NonZero`。
- **OFDRW 极小图双线性模糊**：8×8 ImageMask/Indexed 图差异 35%，已改为 ≤16 px 最近邻放大到约 256 px，差异降至 ~1.7–1.9%。
- **方正字体路径**：旧 `poc` 阶段 `PathObject` 曾写绝对坐标、`ImageObject` 曾缺 CTM（数科不显示图片）——这些 P0 修复必须保留，不能回退。
- **CaptureDevice 内存**：`fz_new_derived_device` 用 `calloc` 不构造 C++ 成员；任何非平凡状态放 `CaptureState`，不要加 `std::vector/std::map` 到 `CaptureDevice`。
- **CFF**：最初尝试直接找 `DroidSansFallbackFull` 失败（SDK 未编入该字体）；改用 `fz_lookup_builtin_font("Noto Serif")`（拉丁）和 `fz_lookup_cjk_font(FZ_ADOBE_GB)`（TTC 子字体 2 = Source Han Serif SC，运行时抽取并修复 checksum）。
- **clang-cl lld-link**：提取的 `lld-link.exe` 无法链接 MuPDF MSVC LTCG 静态库；删除 `lld-link.exe` 后 clang-cl 使用 MSVC `link.exe` 成功。另首次缺 Clang 内置资源头导致 `wmemcmp` 展开成未解析的 `_mm_*` 符号，补提取 `x64/lib/clang/17/include` 与 `lib/windows` 到 `Temp\opencode\lib\clang\17\` 后正常。
- **CMake Python**：`find_package(Python3)` 曾选到 `D:/Programs/Python/Python315/python.exe` 缺 `lxml`，导致 `ofdium.xsd` 失败；已改为 `find_program(OFDIUM_PYTHON NAMES python python3)` 并检测 `import lxml`。
- **主分支错放**：早期 P0–P2 一直提交在 `poc/p0`，用户要求后已 fast-forward 到 `main` 并新建 `develop`；新功能请提交 `develop`，不要再用 `poc/p0`。

---

## 6. 关键决策

完整表见 `docs/decisions.md`（当前 D-01 ~ D-38）。最相关：

- **D-02**：视觉一致 > 文本语义 > 纯矢量/体积。
- **D-03 / D-07**：无法原生表达时整页回退；必须显式原因码/告警/报告。
- **D-17**：默认 `AUTO` 字体策略：有可复用嵌入字体则嵌入，否则逻辑字体系统引用。
- **D-22**：国标/XSD 是最终依据；OFDRW 不是规范裁决者。
- **D-25**：只保留文件接口，无内存转换/`ofdium_free_buffer`。
- **D-26**：路径用 CP_ACP 普通窄字符；错误/日志/报告 UTF-8。**D-36 修订**：口令也改为 CP_ACP。
- **D-27**：C++ 下 `namespace ofdium` 包裹，导出符号仍 C 链接。
- **D-28**：ABI v1；**D-36 修订**：移除 `report_path`、options 56 字节、侧车报告。
- **D-29**：内置 zlib 1.3.2，不用 vcpkg。
- **D-30**：`references/` 标准 PDF、txt、18 个 XSD 已提交。
- **D-31**：偶奇裁剪重定向为 `NonZero`。
- **D-32**：极小图像/模板最近邻放大（≤16 px → 约 256 px）。
- **D-33**：报告追加 `pages[].grade`、`summary.grade_counts`（A/B/C/D 结构预判）。
- **D-34**：`STROKE_CLIP`/`SOFT_MASK`/`PATTERN`/`BLEND_MODE`/`GROUP_TRANSPARENCY` 保持显式回退。
- **D-35**：VS2022/MSVC 是正式工具链；clang-cl 仅辅助验证（`__builtin_offsetof` 条件宏在 `src/abi.cpp`）。
- **D-36**：移除 `report_path`（64→56 字节）、报告自动写 `<ofd_path>.report.json`、password 改 CP_ACP、ABI 仍 v1（未发布前基线修订）。
- **D-37**：取消语料库扩充与商业阅读器抽检矩阵。
- **D-38**：P3 字体策略与内置替换字体（Noto Serif / Source Han Serif SC，OFL 1.1）；裸 CFF 显式告警回退；子集化后置。

---

## 7. 待处理的用户请求

按用户最近指示（“这两个都不需要了，先把功能都实现了后面在微调吧”；“进行 P3 阶段任务”；“编写交接文档”）：

1. **完成后继阶段功能**（下一步建议 P4）：
   - 打开 `docs/backlog.md:76`（P4）逐项实现：渐变完整映射（网格/函数着色、径向 Scaling/Extend 细节）、Pattern/软蒙版/透明组/混合模式、描边裁剪（轮廓转填充或布尔）、图片编码长尾 JBIG2/CCITT/JPX/CMYK JPEG/ICC、预算策略与原因码对齐。
   - P5（`docs/backlog.md:86`）：书签/链接/元数据映射、性能与内存优化、DLL 打包/版本资源/第三方许可、集成文档、错误注入/模糊测试、最终验收。
2. **P3 微调项（后置，用户要求先功能后微调）**：
   - 字体子集化（TrueType/OpenType；保留 GID/文本抽取/像素回归）；
   - `CGTransform` 连字映射；
   - 文本抽取/位置误差指标纳入自动度量；
   - 整字体嵌入导致的大文件优化。
3. **分支同步待确认**：将 `develop` 合并/快进到 `main`（尤其 `main` 目前还有上述乱码文档）；用户此前要求“合并到 main 并创建 develop”，但 P3 后尚未再次指示是否立即同步 main。
4. **显式回退项是否继续做**（按优先级）：`STROKE_CLIP`、非图片软蒙版、Pattern、透明组/混合模式、Type3 轮廓化。当前均按 D-03/D-34/D-37 记录原因码或取消范围。

---

## 8. 关键文件与已验证命令

### 8.1 关键文件与行号（当前 `develop` 工作树）

| 文件 | 关键位置/行号 | 说明 |
|---|---|---|
| `include/ofdium/ofdium.h` | `ofdium_options` L89；`password` L101；`ofdium_callbacks` L117；`ofdium_convert_file` L138 | 公开 C ABI（options 56 字节，无 report_path；password CP_ACP） |
| `src/abi.cpp` | `OFDIUM_OFFSETOF` L15/17；`ofdium_options_init` L78；`ofdium_callbacks_init` L88；`ofdium_convert_file` L110；`opts.report_path =` L217 | ABI 校验、口令 ACP→UTF-8、侧车报告路径派生 |
| `src/pipeline.cpp` | `collect_font_reports` L248；`write_report_if_requested` L301；`run_conversion` L324；`preflight_page` L428 | 页面循环、字体/告警报告、AUTO 页级回滚、报告写盘 |
| `src/engine.cpp` | `Document::open` L65；`capture_page` L190；`render_page` L206 | 唯一接触 MuPDF 的封装 |
| `src/capture.cpp` | `normalize_even_odd_clip` L255；`record_path` L474；`outline_text_span` L524；`extract_ttc_subfont` L613；`ensure_substitute_font` L698；`record_text` L800；`record_image` L1015；`cb_fill_shade` L1339；`cb_fill_image_mask` L1436；`cb_clip_image_mask` L1562；`build_font_map` L1876；`capture_page_impl` L1968 | 自定义设备捕获、裁剪归一化、字体策略/替换/轮廓化、图片/渐变/SMask |
| `src/ofd_writer.cpp` | `fmt_num` L23；`clips_xml` L213；`intern_font` L430；`intern_image` L483；`page_xml` L502；`finish` L695；`preflight_page` L794 | XML/ZIP/资源去重；非有限几何抛异常 |
| `src/model.h` | `EmbeddedFont` L57；`TextOp` L73；`FontUsage` L138；`PageIR` L174；原因码 L282 起（`kFontProgramUnusable` L316 等） | IR 与原因码常量 |
| `src/model.cpp` | `PageIR::add_font_usage` L27；`canonicalize_font` L120（别名表 L165 起） | 字体使用去重与逻辑字体名规范化 |
| `src/report.cpp` | `page_grade` L63；`to_json` L82 | 报告 JSON 与 A/B/C/D 结构预判 |
| `src/platform.cpp` | `acp_to_wide` L32；`acp_to_utf8` L51；`write_file_atomic` L163 | 路径/口令编码、原子写 |
| `src/engine.h` | `capture_page` 签名含 `font_policy` | 字体策略从 pipeline 传到 engine |
| `tools/ofdium_cli.cpp` | `main` L29（支持 `--font-policy auto|prefer-text|prefer-visual`，无 `--report`） | 调试 CLI |
| `tools/ofdium_metrics.py` | `process_case` L158；`write_summary` L328；`main` L400 | 27 份非加密夹具自动度量（转换+18 XSD+zc310 strict+双渲染器像素对比） |
| `tools/ofd_xsd_validate.py` | `validate_ofd` L63；`main` L121 | 编译全部 18 个 XSD 并校验 OFD 内 XML |
| `tests/test_abi.cpp` | `report_for` L85；`main` L140；P2 段 L417；P3 字体段 L497 | Release/Debug ABI 集成测试（含侧车报告、字体策略、CFF/Type3/竖排等） |
| `tests/test_unit.cpp` | `main` L25 | 字体名规范化、报告分级、预检非有限几何 |
| `tests/test_xsd.py` | `main` L21 | CTest XSD 正反例 |
| `tests/data/` | 28 份 PDF；说明 `tests/data/README.md` | 固定样本 |
| `docs/backlog.md` | P3 L62；P4 L76；P5 L86；P6 L97 | 未完成清单（P1 遗留已完成/已取消） |
| `docs/decisions.md` | D-31 L37 ~ D-35 L41；D-36 L42；D-37 L43；D-38 L44 | 决策记录（D-01 ~ D-38） |
| `docs/quality-baseline.md` | P2 段 L68；P3 段 L115 | 当前性能/视觉基线（27 份非加密夹具 + 01/02/03） |
| `docs/04-ofd-writer-design.md` | 5.4 字体 L125；5.7 渐变 L179；5.8 组/蒙版 L183；7.2 原因码 L224 | OFD 映射/回退设计 |
| `docs/05-dll-api-design.md` | 2.2 布局表 L183 附近；3.4 字体策略 L270 附近；3.7 报告契约 L297 附近 | ABI/报告契约（D-36 修订后） |
| `docs/third-party-notices.md` | 全文 | zlib/MuPDF/字体许可登记 |
| `docs/06-test-and-metrics.md` | 11 工具 L177；12 当前状态 L188 | 度量/工具规划与状态 |
| `CMakePresets.json` | `release` / `debug` presets | Visual Studio 17 2022 x64 |
| `tests/CMakeLists.txt` | `ofdium.unit`、`ofdium.abi`、`ofdium.c_consumer`、`ofdium.xsd` | CTest 注册（XSD 依赖 PATH Python + lxml） |

### 8.2 已验证命令

在仓库根 `D:\Workspace\Projects\Pdf2Ofd` 下执行：

```powershell
# 配置 / 构建 / 测试（MSVC VS2022，正式工具链）
cmake --preset release -DOFDIUM_MUPDF_ROOT=D:/Workspace/SDK/mupdf
cmake --build --preset release
ctest --preset release --output-on-failure
# 结果：4/4 通过

cmake --preset debug -DOFDIUM_MUPDF_ROOT=D:/Workspace/SDK/mupdf
cmake --build --preset debug
ctest --preset debug --output-on-failure
# 结果：4/4 通过

# 单个夹具转换（报告自动写到 out\simple.ofd.report.json）
build\release\bin\Release\ofdium-cli.exe tests\data\simple.pdf out\simple.ofd

# 字体策略 / 模式
build\release\bin\Release\ofdium-cli.exe tests\data\simple.pdf out\p3_text.ofd --font-policy prefer-text
build\release\bin\Release\ofdium-cli.exe tests\data\simple.pdf out\p3_visual.ofd --font-policy prefer-visual
build\release\bin\Release\ofdium-cli.exe tests\data\pattern_fill.pdf out\p3_pattern.ofd --mode vector-only

# 自动化度量（27 份非加密固定样本，约 1 分钟）
python tools\ofdium_metrics.py --out out\metrics_p3_all
# 结果：27/27 ok；全部 xsd=valid、strict=valid；summary.json/summary.csv 在 out\metrics_p3_all\

# 单个 OFD 的 18 XSD 直验
python tools\ofd_xsd_validate.py out\p3_text.ofd --json out\p3_text_xsd.json
# 结果：status=valid, xsd_loaded=18

# zc310 strict 校验
D:\Workspace\Tools\ofd-zc310-0.3.2\ofd-validator-windows-amd64\ofd-validator\ofd-validator.exe `
  --mode strict --format json -o out\p3_text_validate.json out\p3_text.ofd

# 参考渲染 / 比较（度量脚本已自动完成；手工路径示例）
# OFDRW:  java -Djava.awt.headless=true -cp "D:\Workspace\Tools\ofdrw-2.5.5\lib\*;<java-classes>" OfdRender <ofd> <dir> 150 0
# zc310:  ofd-converter --format png --dpi 150 -o <dir> <ofd>
# 比较:   java -Djava.awt.headless=true -cp "<java-classes>" ImageCompare <pdf.png> <ofd.png> 16
```

### 8.3 clang-cl 辅助验证（可选，失败方案见第 5 节）

当前临时工具位于 `C:\Users\G1662364\AppData\Local\Temp\opencode\llvm\clang-cl.exe`（VS 离线包 `D:\Workspace\Tools\VS2022\VS2022Offine\Microsoft.VisualStudio.VC.Llvm.Clang,version=17.11.35102.99,productarch=neutral\payload.vsix` 中的 `Contents/VC/Tools/Llvm/x64/bin/clang-cl.exe` 解出；资源头在 `Temp\opencode\lib\clang\17\`）。如临时目录被清理需重新解出，且**不要**把 `lld-link.exe` 放到同目录。

已验证命令（必须在 VS 开发者环境里运行，使 MSVC `link.exe`/Windows SDK 可用）：

```powershell
cmd /c "call ""D:\Program Files\Microsoft Visual Studio\2022\Community\Common7\Tools\VsDevCmd.bat"" -arch=x64 -host_arch=x64 >nul && cmake -S D:\Workspace\Projects\Pdf2Ofd -B D:\Workspace\Projects\Pdf2Ofd\build\clang-cl -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=C:/Users/G1662364/AppData/Local/Temp/opencode/llvm/clang-cl.exe -DCMAKE_CXX_COMPILER=C:/Users/G1662364/AppData/Local/Temp/opencode/llvm/clang-cl.exe -DCMAKE_CXX_FLAGS=-D_ALLOW_COMPILER_AND_STL_VERSION_MISMATCH -DOFDIUM_MUPDF_ROOT=D:/Workspace/SDK/mupdf -DOFDIUM_MUPDF_CONFIG=release -DOFDIUM_BUILD_TESTS=ON && cmake --build D:\Workspace\Projects\Pdf2Ofd\build\clang-cl"
ctest --test-dir build\clang-cl --output-on-failure
# 结果：4/4 通过
```

注意：这是辅助验证，不是交付构建；正式配置/产物以 `release`/`debug` 预设为准。

### 8.4 后续接手建议顺序

1. 查看 `git status -sb`、`git log --oneline -5`；保持工作区干净，新功能从 `develop` 开分支或直接提交 `develop`。
2. 读本文件第 7 节 + `docs/backlog.md` 的 P4/P5；优先做 P4 功能（尤其 Pattern/软蒙版/透明组/描边裁剪/图像编码长尾/预算策略）。
3. 若需要更新 `main`，在确认当前 `develop` 通过全部测试后执行 `git checkout main && git merge --ff-only develop && git push origin main`，同时修复 `main` 上原有乱码文档（develop 已修复）。
4. 修改中文文档一律用编辑工具直接写文件，不要用 PowerShell 管道把中文送进 Python 标准输入。
5. 每次改动后至少跑：`cmake --build --preset release`、`ctest --preset release --output-on-failure`、`python tools\ofdium_metrics.py --out out\metrics_latest`；改动 Debug 相关（STL/内存状态）时加跑 `ctest --preset debug`。
