# 测试固定样本说明

本目录保存 P1 测试使用的最小 PDF 样本，全部由项目自行构造，属于公有领域性质的小型测试数据（无第三方版权内容）：

| 文件 | 内容 | 用途 |
|---|---|---|
| `simple.pdf` | 2 页混合尺寸（300×200 pt、400×200 pt），Helvetica 文本、描边/填充路径、页面裁剪 | AUTO 矢量、页范围、确定性、原子性、报告 |
| `scan_jpeg.pdf` | 1 页 200×200 pt，单张 64×64 JPEG 覆盖整页 | 扫描件直通（JPEG passthrough） |
| `scan_flate.pdf` | 1 页 200×200 pt，单张 64×64 RGB Flate 图像覆盖整页 | 扫描件直通（PNG 解码重编码） |
| `shading.pdf` | 1 页轴向渐变着色（`/ShadingType 2`） | AUTO 整页回退、`VECTOR_ONLY` 返回 `UNSUPPORTED_FEATURE` |
| `encrypted_rc4.pdf` | `simple.pdf` 的 RC4-128 加密版本，用户口令 `test123`，owner 口令 `owner456` | 口令缺失/错误/正确与报告 `encrypted` 标志 |
| `rotated_crop.pdf` | 1 页，MediaBox 300×200 pt、CropBox 偏移、`/Rotate 90`，路径 + 旋转文字 | 页面几何 + 旋转文字 `TextObject CTM` |
| `rotated_text.pdf` | 1 页，0°/90°/180°/270° 四个文本方向 + 路径 | 任意角度旋转文字 |
| `rotated_image.pdf` | 1 页，JPEG 图片旋转 30° 放置 | 旋转图片 `ImageObject CTM` |

> 生成方式：`simple.pdf`、`scan_flate.pdf`、`shading.pdf` 与 `scan_jpeg.pdf` 用最小 PDF 对象脚本生成；`encrypted_rc4.pdf` 用 pypdf（RC4-128）生成。样本体积均很小，可随仓库分发。
