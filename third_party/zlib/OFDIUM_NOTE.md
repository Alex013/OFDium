# 内置 zlib 1.3.2

- 来源：MuPDF 1.28.7 源码树 `thirdparty/zlib/`（本机 `D:\Workspace\OpenSource\mupdf\thirdparty\zlib`），上游为 zlib 1.3.2。
- 用途：OFD 包内 ZIP 条目的 raw DEFLATE 压缩（`deflateInit2(..., -MAX_WBITS, ...)`）与 CRC32；不用于 PDF 解析/渲染。
- 许可：zlib License，见同目录 `LICENSE`；可随闭源 DLL 分发，交付时在第三方声明中列出。
- 仅保留 zlib 核心源码（不含 gzip 文件接口与构建脚本），由根 `CMakeLists.txt` 的 `ofdium_zlib` 静态目标以独立警告级别编译；不修改源码。
