# 第三方组件与字体许可登记

本文件登记 OFDium 源码与运行时使用的第三方组件、开源字体及许可信息；发布打包时随交付物附带完整许可文本。

| 组件/资源 | 版本/来源 | 许可 | 用途与说明 |
|---|---|---|---|
| zlib | 1.3.2（源码内置 `third_party/zlib/`，取自 MuPDF 同版本源码） | zlib License（见 `third_party/zlib/LICENSE`） | OFD ZIP DEFLATE 压缩 |
| MuPDF | 1.28.7（商业授权 SDK，不随仓库分发；`OFDIUM_MUPDF_ROOT` 提供） | 商业许可 / Artifex | PDF 解析、设备捕获、回退渲染、字形轮廓（`fz_outline_glyph`） |
| MuPDF 内置 Base14/Noto/思源字体 | 随 MuPDF SDK 链接进 `OFDium.dll` 的内置字体资源 | 各字体随 MuPDF 的许可：URW Base14（AGPL/Artifex 商业条款覆盖）、Noto（SIL OFL 1.1）、Source Han Serif（SIL OFL 1.1）、Droid/Charis 等见 MuPDF `resources/fonts/*/COPYING` 或 `NOTICE` | `PREFER_TEXT` 替换字体：拉丁使用内置 **Noto Serif**（SIL OFL 1.1）；CJK 使用内置 **Source Han Serif SC**（SIL OFL 1.1，从内置 TTC 提取子字体）；不额外拷贝字体文件到仓库 |
| 测试夹具 `embedded_font.pdf` | 嵌入 Noto Emoji Regular（来自 MuPDF `resources/fonts/noto/NotoEmoji-Regular.ttf`） | SIL OFL 1.1 | 仅测试固定样本，随仓库分发 |
| 测试夹具 `cff_opentype.pdf`/`cff_raw.pdf` | 嵌入/引用 Noto Sans Regular（来自 MuPDF `resources/fonts/noto/NotoSans-Regular.otf` 及其 CFF 表） | SIL OFL 1.1 | 仅测试固定样本，随仓库分发 |

说明：

- `PREFER_TEXT` 的替换字体在运行时通过 MuPDF 公共接口 `fz_lookup_builtin_font` / `fz_lookup_cjk_font` 取得，字节来自已链接的 MuPDF 内置字体资源；OFD 输出中的 `<ofd:FontFile>` 会嵌入该字体程序，使用时须遵守对应 OFL 要求（不得单独出售字体、保留版权与许可声明）。
- MuPDF 商业许可与 Artifex 的条款以采购合同为准；本表仅登记本项目源码与测试夹具直接涉及的许可。
- 仓库内 `references/` 的标准文本与 XSD 仅作为规范依据，不属于运行时第三方代码。
