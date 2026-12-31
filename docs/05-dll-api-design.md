# 05 DLL 接口设计（草案）

> 状态：草案 v0.1，编码前评审冻结。头文件位置：`include/pdf2ofd/pdf2ofd.h`（P1 创建）。公开头文件必须能被纯 C（C99）与 C++ 编译器直接包含，不得包含任何 C++ 类型。

## 1. 设计原则

1. **纯 C ABI**：`extern "C"`、固定宽度整数、不透明内存由库统一释放；不跨边界抛异常，不暴露 STL。
2. **字符串统一 UTF-8**（含 Windows 文件路径）：库内部在 Windows 上转换为 UTF-16 调用宽字符文件 API，不依赖系统 ANSI 代码页。错误信息与日志为英文可读文本，稳定语义由原因码/状态码承担。
3. **可扩展结构体**：所有传入结构体首字段为 `uint32_t struct_size`，配套 `*_init` 函数填默认值；新增字段只能追加在末尾，库按调用方声明的 `struct_size` 读取。
4. **一次性调用，无隐藏全局状态**：每次转换独立，线程安全；不要求调用方初始化/销毁库。
5. **显式失败**：所有失败有状态码；错误信息写入调用方缓冲；输出原子提交；取消可中断。
6. **报告可选但建议**：通过 `options.report_path` 指定报告 JSON 输出位置；转换成功、失败、取消均尽力写出报告（失败不影响返回码，仅通过日志告警）。

## 2. 头文件草案

```c
#ifndef PDF2OFD_PDF2OFD_H_
#define PDF2OFD_PDF2OFD_H_

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#  if defined(PDF2OFD_BUILD_DLL)
#    define PDF2OFD_API __declspec(dllexport)
#  elif defined(PDF2OFD_STATIC)
#    define PDF2OFD_API
#  else
#    define PDF2OFD_API __declspec(dllimport)
#  endif
#  define PDF2OFD_CALL __cdecl
#else
#  define PDF2OFD_API __attribute__((visibility("default")))
#  define PDF2OFD_CALL
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define PDF2OFD_ABI_VERSION 1u

/* 状态码：数值稳定，只追加，不重排 */
typedef enum pdf2ofd_status {
    PDF2OFD_OK = 0,
    PDF2OFD_ERR_INVALID_ARGUMENT = 1,
    PDF2OFD_ERR_IO = 2,
    PDF2OFD_ERR_OPEN_PDF = 3,
    PDF2OFD_ERR_PASSWORD_REQUIRED = 4,
    PDF2OFD_ERR_WRONG_PASSWORD = 5,
    PDF2OFD_ERR_UNSUPPORTED_INPUT = 6,
    PDF2OFD_ERR_UNSUPPORTED_FEATURE = 7,
    PDF2OFD_ERR_CANCELLED = 8,
    PDF2OFD_ERR_BUDGET_EXCEEDED = 9,
    PDF2OFD_ERR_OUT_OF_MEMORY = 10,
    PDF2OFD_ERR_INTERNAL = 11
} pdf2ofd_status;

typedef enum pdf2ofd_mode {
    PDF2OFD_MODE_AUTO = 0,        /* 矢量优先，不可表达时整页回退光栅 */
    PDF2OFD_MODE_VECTOR_ONLY = 1, /* 严格矢量：命中回退规则即返回 UNSUPPORTED_FEATURE */
    PDF2OFD_MODE_RASTER = 2       /* 每页整体光栅化为整页图片 */
} pdf2ofd_mode;

typedef enum pdf2ofd_font_policy {
    PDF2OFD_FONT_POLICY_AUTO = 0,          /* 源有嵌入则嵌入；无嵌入则逻辑字体引用系统字体（D-17） */
    PDF2OFD_FONT_POLICY_PREFER_TEXT = 1,   /* 不可嵌入时优先替换为随库开源字体并嵌入（保留文本层、自包含） */
    PDF2OFD_FONT_POLICY_PREFER_VISUAL = 2  /* 不可嵌入时优先轮廓化（视觉优先、放弃文本层） */
} pdf2ofd_font_policy;

typedef enum pdf2ofd_raster_format {
    PDF2OFD_RASTER_PNG = 0,  /* 无损，默认 */
    PDF2OFD_RASTER_JPEG = 1  /* 有损，仅当调用方明确选择 */
} pdf2ofd_raster_format;

typedef enum pdf2ofd_stage {
    PDF2OFD_STAGE_OPENING = 0,
    PDF2OFD_STAGE_ANALYZING = 1,
    PDF2OFD_STAGE_CONVERTING = 2,    /* 逐页转换期间 */
    PDF2OFD_STAGE_FINALIZING = 3,
    PDF2OFD_STAGE_WRITING_REPORT = 4
} pdf2ofd_stage;

typedef enum pdf2ofd_log_level {
    PDF2OFD_LOG_DEBUG = 0,
    PDF2OFD_LOG_INFO = 1,
    PDF2OFD_LOG_WARNING = 2,
    PDF2OFD_LOG_ERROR = 3
} pdf2ofd_log_level;

/* 选项：先调用 pdf2ofd_options_init，再按需修改字段 */
typedef struct pdf2ofd_options {
    uint32_t struct_size;                  /* 必须等于 sizeof(pdf2ofd_options)，由 init 填写 */
    pdf2ofd_mode mode;                     /* AUTO */
    pdf2ofd_font_policy font_policy;       /* AUTO */
    uint32_t first_page;                   /* 1 起始闭区间；0 表示第一页 */
    uint32_t last_page;                    /* 1 起始闭区间；0 表示最后一页 */
    const char* password;                  /* UTF-8；可为 NULL；调用期间有效，库不保留 */
    uint32_t fallback_dpi;                 /* 回退渲染 DPI；0 表示默认 300；有效 72..1200 */
    pdf2ofd_raster_format fallback_format; /* PNG */
    uint32_t jpeg_quality;                 /* 1..100；0 表示默认 90；仅 JPEG 回退/图像重编码使用 */
    uint64_t max_raster_pixels;            /* 单页回退位图像素上限；0 表示默认 64000000 */
    uint32_t max_ops_per_page;             /* 单页图元操作上限；0 表示默认 2000000 */
    const char* report_path;               /* UTF-8 报告 JSON 路径；可为 NULL；库不保留 */
    uint32_t flags;                        /* 保留，必须为 0；非 0 返回 INVALID_ARGUMENT */
} pdf2ofd_options;

typedef struct pdf2ofd_progress {
    pdf2ofd_stage stage;
    uint32_t page_index;   /* 0 起始；非 CONVERTING 阶段为 UINT32_MAX */
    uint32_t page_count;   /* 本次选中的总页数；分析完成前可能为 0 */
} pdf2ofd_progress;

/* 返回 0 继续；返回非 0 请求取消（同步在调用线程触发） */
typedef int (PDF2OFD_CALL *pdf2ofd_progress_fn)(const pdf2ofd_progress* progress, void* user_data);

/* 日志回调：message 仅在回调期间有效；同步在调用线程触发 */
typedef void (PDF2OFD_CALL *pdf2ofd_log_fn)(pdf2ofd_log_level level, const char* utf8_message, void* user_data);

/* 回调集合：可为 NULL；非 NULL 时必须由 init 初始化 */
typedef struct pdf2ofd_callbacks {
    uint32_t struct_size;
    pdf2ofd_progress_fn on_progress; /* 可为 NULL */
    pdf2ofd_log_fn on_log;           /* 可为 NULL */
    void* user_data;                 /* 原样透传给回调 */
} pdf2ofd_callbacks;

PDF2OFD_API void pdf2ofd_options_init(pdf2ofd_options* options);
PDF2OFD_API void pdf2ofd_callbacks_init(pdf2ofd_callbacks* callbacks);
PDF2OFD_API uint32_t pdf2ofd_abi_version(void);
PDF2OFD_API const char* pdf2ofd_version_string(void);            /* 库版本，静态字符串 */
PDF2OFD_API const char* pdf2ofd_status_string(pdf2ofd_status status); /* 状态名，静态字符串 */

/*
 * 文件转文件：
 *   utf8_pdf_path / utf8_ofd_path 为 UTF-8 路径；options 可为 NULL（全部默认）。
 *   callbacks 可为 NULL。error_message 可为 NULL（error_message_size 视为 0）。
 *   输出先写临时文件，成功后原子替换 utf8_ofd_path；失败/取消不产生目标文件。
 */
PDF2OFD_API pdf2ofd_status pdf2ofd_convert_file(
    const char* utf8_pdf_path,
    const char* utf8_ofd_path,
    const pdf2ofd_options* options,
    const pdf2ofd_callbacks* callbacks,
    char* error_message,
    size_t error_message_size);

/*
 * 内存转内存：
 *   pdf_data[0..pdf_size) 为输入；成功时 *out_ofd_data / *out_ofd_size 返回库分配的缓冲，
 *   调用方必须用 pdf2ofd_free_buffer 释放。失败或取消时 *out_ofd_data = NULL, *out_ofd_size = 0。
 */
PDF2OFD_API pdf2ofd_status pdf2ofd_convert_memory(
    const uint8_t* pdf_data,
    size_t pdf_size,
    uint8_t** out_ofd_data,
    size_t* out_ofd_size,
    const pdf2ofd_options* options,
    const pdf2ofd_callbacks* callbacks,
    char* error_message,
    size_t error_message_size);

PDF2OFD_API void pdf2ofd_free_buffer(void* buffer); /* 只能释放 convert_memory 返回的缓冲；NULL 安全 */

#ifdef __cplusplus
}
#endif

#endif /* PDF2OFD_PDF2OFD_H_ */
```

## 3. 接口语义约定

### 3.1 选项

| 字段 | 默认值 | 约束与说明 |
|---|---|---|
| `mode` | `AUTO` | 见 02/04 文档；`VECTOR_ONLY` 下任何回退触发均返回 `UNSUPPORTED_FEATURE` |
| `font_policy` | `AUTO` | `AUTO`（D-17）：源有可复用嵌入字体则嵌入，无嵌入字体则写逻辑字体引用系统字体；`PREFER_TEXT`：无法嵌入时优先替换开源字体并嵌入；`PREFER_VISUAL`：无法嵌入时优先轮廓化；详见 04 文档第 5.4 节 |
| `first_page` / `last_page` | 0 / 0 | 1 起始闭区间；`0` 表示默认端点；都非 0 时要求 `first_page <= last_page`；超出实际页数返回 `INVALID_ARGUMENT` |
| `password` | NULL | UTF-8；需要口令但未提供返回 `PASSWORD_REQUIRED`；错误返回 `WRONG_PASSWORD` |
| `fallback_dpi` | 300 | 72–1200；越界返回 `INVALID_ARGUMENT`（0 表示默认）；实际像素受 `max_raster_pixels` 约束，超限时自动降 DPI 并记 `RASTER_DPI_CLAMPED` 告警 |
| `fallback_format` | `PNG` | 回退整页图片编码格式；`RASTER` 模式也使用该格式 |
| `jpeg_quality` | 90 | 1–100；仅 JPEG 编码使用 |
| `max_raster_pixels` | 64,000,000 | 单页位图像素总数（宽 × 高）上限；0 表示默认 |
| `max_ops_per_page` | 2,000,000 | 矢量模式单页图元操作上限；0 表示默认 |
| `report_path` | NULL | 非空时写出报告 JSON；UTF-8 路径；报告写失败仅告警，不改变转换状态；取消/失败也尽力写出 |
| `flags` | 0 | 保留；必须为 0 |

- `struct_size` 必须等于库编译时的 `sizeof(pdf2ofd_options)`（当前 ABI 版本）；不等返回 `INVALID_ARGUMENT` 并在错误信息中说明所需大小。
- 所有指针字段在函数返回后不再被库访问；库不保留任何调用方指针。

### 3.2 返回值与错误信息

- 返回值为总状态：`PDF2OFD_OK` 表示输出已成功提交（报告写失败不影响 `OK`）。
- `error_message` 非空且 `error_message_size > 0` 时：失败时写入以 `\0` 结尾的 UTF-8 可读信息（超长截断）；成功时写入空串。内容不构成稳定契约，定位问题以状态码和报告为准。
- 状态码语义：

| 状态码 | 触发条件 |
|---|---|
| `OK` | 转换成功并已提交输出 |
| `INVALID_ARGUMENT` | 空指针、非法枚举、`struct_size` 不符、`flags != 0`、页码范围非法、DPI 越界等 |
| `IO` | 输入不存在/不可读、输出无法创建/写入、磁盘不足等 I/O 失败 |
| `OPEN_PDF` | MuPDF 无法打开或修复输入文档 |
| `PASSWORD_REQUIRED` / `WRONG_PASSWORD` | 加密 PDF 未提供口令 / 口令错误 |
| `UNSUPPORTED_INPUT` | 输入不是可处理的 PDF（如 XFA-only 无法渲染等，具体在 P0 明确） |
| `UNSUPPORTED_FEATURE` | `VECTOR_ONLY` 下命中回退规则，错误信息与报告包含原因码与页号 |
| `CANCELLED` | 进度回调返回非 0；输出不提交 |
| `BUDGET_EXCEEDED` | 预算无法满足（如回退 DPI 降到下限仍超像素上限；`VECTOR_ONLY` 超图元上限） |
| `OUT_OF_MEMORY` | 内存分配失败 |
| `INTERNAL` | 未归类的内部错误（必须附带错误信息；视为缺陷） |

### 3.3 回调

- 进度回调：在分析完成、阶段切换、每页开始/结束等时机同步触发；`page_index` 只在 `CONVERTING` 阶段有效。回调返回非 0 后，库尽快停止并清理临时文件，返回 `CANCELLED`；回调不会被再次调用（写报告阶段不再触发进度/日志回调？——设计：取消后允许触发一次 `ERROR` 级别日志与报告写入，不触发进度回调）。
- 日志回调：仅传递诊断信息（WARNING/ERROR 为主，DEBUG 默认不产生）；不得在日志回调中回调库的转换函数。
- 回调内不得让异常逃逸到 C 栈（C++ 调用方需自行 `try/catch`）；库对回调抛出的异常（C++ 场景）不做捕获，属于调用方未定义行为。
- 回调为同步调用，库不创建内部线程调用它们。

### 3.4 内存所有权

| 对象 | 所有者 | 释放方式 |
|---|---|---|
| `pdf_data`（内存输入） | 调用方 | 调用期间库只读；返回后不保留 |
| `options` 内字符串（`password`、`report_path`） | 调用方 | 调用期间有效，库不保留指针（需要时复制） |
| `error_message` 缓冲 | 调用方 | 库写入，调用方分配与释放 |
| `out_ofd_data`（内存输出） | 库分配，转移给调用方 | `pdf2ofd_free_buffer` |
| `user_data` | 调用方 | 原样透传，库不访问其内容 |

### 3.5 线程与并发

- 库内无可变全局状态；任意线程可用不同参数并发调用 `pdf2ofd_convert_file` / `pdf2ofd_convert_memory`。
- 同一次转换不可重入（不要在回调里递归调用转换）。
- 同一输出路径的并发写由调用方互斥；即使发生并发写，原子替换也保证目标文件不会是半成品（结果为最后一次成功提交者）。
- 进度/日志回调在调用线程同步执行；回调内做耗时操作会拖慢转换。

## 4. 降级报告 JSON 契约（草案 v1）

报告是验收与回归的核心输入。顶层 schema 标识为 `"pdf2ofd.report/1"`；字段只追加不删除，语义变化时升级 schema 版本。

```json
{
  "schema": "pdf2ofd.report/1",
  "tool": { "name": "pdf2ofd", "version": "0.1.0", "mupdf_version": "1.28.7" },
  "result": { "status": "OK", "status_code": 0, "message": "" },
  "input": { "page_count": 12, "selected_pages": 12, "first_page": 1, "last_page": 12, "encrypted": false },
  "output": { "pages_written": 12, "byte_size": 345678 },
  "options": {
    "mode": "auto", "font_policy": "auto", "fallback_dpi": 300,
    "fallback_format": "png", "jpeg_quality": 90,
    "max_raster_pixels": 64000000, "max_ops_per_page": 2000000
  },
  "summary": {
    "pages_total": 12,
    "pages_vector": 10,
    "pages_raster_fallback": 1,
    "pages_raster_forced": 0,
    "scan_pages": 3,
    "warning_count": 4,
    "fallback_reason_counts": { "BLEND_MODE": 1 }
  },
  "pages": [
    {
      "index": 0,
      "source_page": 1,
      "mode": "vector",
      "scan_page": false,
      "fallback_reasons": [],
      "raster_dpi": 0,
      "objects": { "text": 12, "paths": 34, "images": 2, "shadings": 0, "clips": 1 },
      "fonts": [
        { "name": "SimSun", "strategy": "embedded", "subset": false },
        { "name": "SimHei", "strategy": "system_reference", "subset": false }
      ],
      "warnings": [ { "code": "FONT_SYSTEM_REFERENCE", "message": "..." } ]
    }
  ],
  "warnings": [ { "code": "COLOR_CONVERTED", "page": 2, "message": "..." } ]
}
```

字段约定：

| 字段 | 说明 |
|---|---|
| `result.status` / `status_code` | 与 C API 返回值一致；`status` 为稳定英文枚举名（如 `"OK"`、`"CANCELLED"`） |
| `pages[].mode` | `"vector"`（矢量模式，含扫描件图像直出）、`"raster_fallback"`（AUTO 回退）、`"raster_forced"`（RASTER 模式） |
| `pages[].fallback_reasons[]` | 稳定原因码列表（见 04 文档第 7.2 节）；非回退页为空 |
| `pages[].raster_dpi` | 整页回退实际使用的 DPI；非回退页为 0 |
| `pages[].objects` | 各类型对象计数（矢量模式下为实际写出的对象；回退页记录 1 个 image） |
| `pages[].fonts[]` | 实际使用的字体及策略：`embedded` / `system_reference`（逻辑字体，未嵌入）/ `substituted` / `outlined`；`outlined` 时可无 `subset` 字段；`system_reference` 时 `subset` 恒为 `false`，并伴随 `FONT_SYSTEM_REFERENCE` 告警 |
| `warnings[]` | 全局告警列表（含页码）；页面内的 `warnings` 与全局列表可重复出现同一事件，汇总时以 `summary.warning_count` 为准 |
| `warnings[].code` | 稳定代码（04 文档 7.2）；`message` 为英文可读说明，不属于稳定契约 |
| `summary.fallback_reason_counts` | 原因码 → 出现次数（按页面去重或按原因计数，实现时固定并在契约测试中固化） |

- 报告文件本身使用 UTF-8、无 BOM、合法 JSON；字符串正确转义。
- 报告写失败：不影响转换状态，仅通过日志回调（若存在）给出 WARNING；测试需覆盖“报告路径不可写但转换成功”的场景。
- 失败/取消时：`result` 反映真实状态，`pages` 只包含已完成的页（可选），`summary` 与之一致。

## 5. 调用时序

```
调用方                                  pdf2ofd.dll
  │  options_init / 填字段                  │
  │  convert_file(pdf, ofd, &opt, &cb, ...)│
  │ ───────────────────────────────────────>│ 校验参数（失败立即返回）
  │ <──── on_progress { OPENING } ──────────│ 打开 PDF（必要时口令）
  │ <──── on_progress { ANALYZING } ────────│ 页数/几何/元数据
  │   for each page:                        │
  │ <──── on_progress { CONVERTING, i } ────│ 捕获 -> 规划 -> 写出（或回退渲染）
  │ <──── on_progress { CONVERTING, i+1 } ──│ （或结束回调）
  │ <──── on_progress { FINALIZING } ───────│ 收尾写 PublicRes/DocumentRes/Document/OFD.xml，提交
  │ <──── on_progress { WRITING_REPORT } ───│ 写报告
  │ <──── 返回值 + error_message ────────────│
  │  convert_memory: pdf2ofd_free_buffer     │
```

## 6. 兼容性与版本演进

- `PDF2OFD_ABI_VERSION` 仅在破坏性变更时递增（移除函数、改变既有字段语义）；新增函数、追加枚举值、追加结构体字段不递增。
- 枚举：数值固定；新增值追加在已有值之后；调用方需容忍未知值（库永远不返回头文件之外的值）。
- 结构体：字段只能追加在末尾；库按 `struct_size` 读取调用方实际提供的字节数；`*_init` 总是填满当前头文件大小并设默认值。
- 库版本字符串遵循语义化版本；报告 `tool.version` 与 `pdf2ofd_version_string()` 一致。

## 7. 待冻结问题

1. `UNSUPPORTED_INPUT` 与 `OPEN_PDF` 的边界（例如 XFA-only PDF 是打不开、能打开但无法渲染、还是回退整页）需 P0 实测后确定；
2. 扫描件“按原图固有分辨率整页回退”是否需要独立选项（当前仅通过 DPI + 像素预算表达）；
3. 是否需要在 `flags` 中暴露“固定时间戳/写入当前时间”等可复现性开关；
4. 报告是否需要 `pages[].fallback_reason_counts` 的逐页明细以支持按原因统计（当前全局汇总已有）；
5. 是否需要 `pdf2ofd_convert_stream`（自定义读/写回调）以支持大文件零落地（v1 不做）。

> 已确认（D-17）：`font_policy` 枚举保持 `AUTO` / `PREFER_TEXT` / `PREFER_VISUAL` 三项，不新增独立枚举；`AUTO` 对无嵌入字体的文档写逻辑字体引用系统字体（`strategy: "system_reference"`）。
