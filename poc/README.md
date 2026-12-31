# P0 技术验证原型（`poc/`）

本目录是 P0 技术验证用的**一次性原型**，不是交付代码：用于验证 MuPDF 1.28.7 自定义设备捕获、最小 OFD 写出、参考渲染器对比、字体/图片/加密等关键假设。验证结论见 [docs/poc-report.md](../docs/poc-report.md)。

## 依赖

- MuPDF 1.28.7 商业版预编译库：`D:\Workspace\SDK\mupdf`（`include/`、`release/libmupdf.lib`、`release/libthirdparty.lib`；`/MD` 运行时）
- MSVC v143（VS 2022）、CMake ≥ 3.24
- JDK 21 + OFDRW 2.5.5（参考渲染器，位于 `D:\Workspace\Tools`）
- zc310/ofd v0.3.2 `ofd-validator.exe` / `ofd-converter.exe`（严格校验与第二参考渲染器，位于 `D:\Workspace\Tools\ofd-zc310-0.3.2`）

## 构建

```powershell
cmake -S poc -B poc/build -G "Visual Studio 17 2022" -A x64 -DPDF2OFD_MUPDF_ROOT=D:/Workspace/SDK/mupdf
cmake --build poc/build --config Release --target p0_probe -- /m:4
```

产物：`poc/build/Release/p0_probe.exe`（原型，未做 DLL / ABI / 完整错误处理）。

## 用法

```powershell
p0_probe info    <pdf> [--password pwd]
p0_probe probe   <pdf> [--page N] [--password pwd] [--json out.json]
p0_probe fonts   <pdf> [--page N] [--password pwd] [--json out.json]
p0_probe convert <pdf> <out.ofd> [--pages a-b] [--dpi N] [--raster] [--password pwd] [--report out.json]
p0_probe render  <pdf> <page> <out.png> [--dpi N] [--password pwd]
```

- `convert` 默认 `AUTO`：捕获后若命中任一未实现特性（描边裁剪、文字裁剪、图片裁剪、渐变、Pattern、透明组、软蒙版、旋转文字/图片、Type3 等）则整页回退为 150 DPI PNG；`--raster` 强制整页回退；`--pages` 为 1 起始闭区间/列表（如 `1`、`2-4`、`1,3`）。
- 已支持的矢量特性：填充/描边路径、水平填充文字、水平描边文字（`stroke_text` → 独立描边 `TextObject`）、图片（JPEG 直通/PNG 解码重编码）、路径裁剪（`clip_path` → `<ofd:Clips>`，支持嵌套活动裁剪栈）。
- 输出 OFD 只包含所选页面，并在包内重新编号为 `Page_0…`。
- 原型暂未实现嵌入字体（只写逻辑字体引用；对匿名 `BaseFont` 会从内嵌 TrueType 的 name 表解析真实族名）、渐变/蒙版等的原生映射。

## 工具

| 文件 | 用途 |
|---|---|
| `tools/OfdRender.java` | OFDRW `ImageExporter` 封装（`PPM = dpi / 25.4`） |
| `tools/ImageCompare.java` | 两图差异指标（差异像素率、MAE、最大差值，可输出 diff 图） |
| `tools/ImageStats.java` | 图像明暗/非白像素/包围盒统计 |
| `tools/FontCheck.java` | 检查 JDK 对字体名/族名的识别情况 |

编译示例：

```powershell
$jdk = "D:\Workspace\Tools\jdk-21\bin"
& "$jdk\javac.exe" -encoding UTF-8 -cp "D:\Workspace\Tools\ofdrw-2.5.5\lib\*" -d poc\tools\java-classes poc\tools\OfdRender.java
& "$jdk\javac.exe" -encoding UTF-8 -d poc\tools\java-classes poc\tools\ImageCompare.java poc\tools\ImageStats.java poc\tools\FontCheck.java
```

## 运行产物

`poc/out/`（已被 Git 忽略）保存原型输出、度量结果与 `deliver/` 人工对比包；`poc/out/P0-samples-for-review.zip` 为打好的样例包。`poc/out/full_export_02_03_vector/` 是 02/03 全页矢量版（29/29、4/4 页）及其渲染对比与 `P0-full-export-02-03-vector.zip`。

## 重要说明

- 原型的回退原因码是 P0 临时集合（`CLIP_PATH`、`STROKE_TEXT`、`TRANSPARENCY_GROUP` 等），正式原因码以 `docs/04-ofd-writer-design.md` 为准。
- `MediaFile`、`FontFile` 必须是子元素；`BaseLoc="Res"` 下的资源路径相对 `Res/`。
- zc310/ofd 与 OFDRW 都只是参考渲染器；正确性以 GB/T 33190-2016 / XSD 为准（D-22）。
