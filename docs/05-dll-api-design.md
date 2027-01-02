# 05 DLL 接口设计（OFDium C ABI v1 评审稿）

> 状态：**v1.0 已冻结（2026-12-31，用户确认按当前功能进入 P1）**；同日经用户评审修订（D-36）：移除 `options.report_path`（`ofdium_options` 64→56 字节），报告固定写到 `<ofd_path>.report.json`；`options.password` 改为普通窄字符（CP_ACP）。P1 阶段据此创建公开头文件与正式实现，不再变更既有字段/枚举/函数语义；后续扩展只能追加。
>
> 交付物命名：动态库 `OFDium.dll`、导入库 `OFDium.lib`、公开头文件 `include/ofdium/ofdium.h`（唯一对外头文件，可被纯 C99 与 C++ 直接包含）。公开 ABI 符号统一前缀 `ofdium_` / `OFDIUM_`；报告 schema 为 `ofdium.report/1`，`tool.name` 为 `"OFDium"`。仓库目录名 `Pdf2Ofd` 继续作为项目代号保留（D-24）。

## 1. 设计原则

1. **纯 C ABI**：`extern "C"`、固定宽度整数、不透明内存由库统一释放；不跨边界抛异常，不暴露 STL 或 C++ 类型。
2. **字符编码边界**：文件路径参数（`pdf_path`、`ofd_path`）与 `options.password` 使用**普通窄字符**（Windows 当前系统 ANSI 代码页 CP_ACP，与普通 Win32/C 运行时窄路径一致，不限制为 UTF-8）；库内部按 CP_ACP 转为 UTF-16/UTF-8 后调用宽字符文件 API 与 MuPDF 口令接口。错误信息、日志与报告 JSON 为 UTF-8。错误信息与日志为英文可读文本，稳定语义由错误码/原因码承担。
3. **可扩展结构体**：所有传入结构体首字段为 `uint32_t struct_size`，配套 `*_init` 函数填默认值；字段只能追加在末尾。库只读取调用方声明的 `struct_size` 范围内的字段（见 3.1）。
4. **一次性调用，无隐藏全局状态**：每次转换独立、线程安全；不要求调用方初始化/销毁库。
5. **显式失败**：所有失败有稳定状态码；错误信息写入调用方缓冲；输出原子提交；支持取消。
6. **报告随输出自动生成**：报告 JSON 固定写到输出 OFD 同目录 `<ofd_path>.report.json`；凡是已通过路径校验的调用（成功、失败、取消）均尽力写出报告；报告自身写失败不影响转换状态，只通过日志回调告警。

## 2. 公开头文件（拟冻结内容）

> 审核通过后按此内容创建 `include/ofdium/ofdium.h`；除笔误或评审修改外不再改动。保证 C99 可编译。

```c
#ifndef OFDIUM_OFDIUM_H_
#define OFDIUM_OFDIUM_H_

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#  if defined(OFDIUM_BUILD_DLL)
#    define OFDIUM_API __declspec(dllexport)
#  elif defined(OFDIUM_STATIC)
#    define OFDIUM_API
#  else
#    define OFDIUM_API __declspec(dllimport)
#  endif
#  define OFDIUM_CALL __cdecl
#else
#  define OFDIUM_API __attribute__((visibility("default")))
#  define OFDIUM_CALL
#endif

#ifdef __cplusplus
namespace ofdium {
extern "C" {
#endif

#define OFDIUM_ABI_VERSION 1u
#define OFDIUM_VERSION_MAJOR 0u
#define OFDIUM_VERSION_MINOR 2u
#define OFDIUM_VERSION_PATCH 1u
#define OFDIUM_VERSION_STRING "1.0.0"

/* 错误码：数值稳定，只追加，不重排；OFDIUM_OK=0 表示无错误。 */
typedef enum ofdium_error_code {
    OFDIUM_OK = 0,
    OFDIUM_ERR_INVALID_ARGUMENT = 1,
    OFDIUM_ERR_IO = 2,
    OFDIUM_ERR_OPEN_PDF = 3,
    OFDIUM_ERR_PASSWORD_REQUIRED = 4,
    OFDIUM_ERR_WRONG_PASSWORD = 5,
    OFDIUM_ERR_UNSUPPORTED_INPUT = 6,
    OFDIUM_ERR_UNSUPPORTED_FEATURE = 7,
    OFDIUM_ERR_CANCELLED = 8,
    OFDIUM_ERR_BUDGET_EXCEEDED = 9,
    OFDIUM_ERR_OUT_OF_MEMORY = 10,
    OFDIUM_ERR_INTERNAL = 11
} ofdium_error_code;

/* 转换模式。 */
typedef enum ofdium_mode {
    OFDIUM_MODE_AUTO = 0,        /* 矢量优先，不可表达时整页回退光栅 */
    OFDIUM_MODE_VECTOR_ONLY = 1, /* 严格矢量：命中回退规则即返回 UNSUPPORTED_FEATURE/BUDGET_EXCEEDED */
    OFDIUM_MODE_RASTER = 2       /* 每页整体光栅化为整页图片 */
} ofdium_mode;

/* 字体策略：AUTO 按 D-17；PREFER_TEXT/PREFER_VISUAL 为显式可选策略。 */
typedef enum ofdium_font_policy {
    OFDIUM_FONT_POLICY_AUTO = 0,
    OFDIUM_FONT_POLICY_PREFER_TEXT = 1,
    OFDIUM_FONT_POLICY_PREFER_VISUAL = 2
} ofdium_font_policy;

/* 整页光栅图片格式。 */
typedef enum ofdium_raster_format {
    OFDIUM_RASTER_PNG = 0,  /* 无损，默认 */
    OFDIUM_RASTER_JPEG = 1  /* 有损，仅在显式选择时使用 */
} ofdium_raster_format;

/* 转换阶段。 */
typedef enum ofdium_stage {
    OFDIUM_STAGE_OPENING = 0,
    OFDIUM_STAGE_ANALYZING = 1,
    OFDIUM_STAGE_CONVERTING = 2, /* 逐页转换期间 */
    OFDIUM_STAGE_FINALIZING = 3,
    OFDIUM_STAGE_WRITING_REPORT = 4
} ofdium_stage;

typedef enum ofdium_log_level {
    OFDIUM_LOG_DEBUG = 0,
    OFDIUM_LOG_INFO = 1,
    OFDIUM_LOG_WARNING = 2,
    OFDIUM_LOG_ERROR = 3
} ofdium_log_level;

/*
 * 选项：先调用 ofdium_options_init(&opt)，再按需修改字段。
 * 结构体大小 56 字节（Windows x64，ABI v1）；末尾只能追加字段。
 * 报告 JSON 固定写到输出 OFD 同目录的 "<ofd_path>.report.json"。
 */
typedef struct ofdium_options {
    uint32_t struct_size;                  /* 必须为 sizeof(ofdium_options)，由 init 填写 */
    ofdium_mode mode;                      /* AUTO */
    ofdium_font_policy font_policy;        /* AUTO */
    uint32_t first_page;                   /* 1 起始闭区间；0 表示第一页 */
    uint32_t last_page;                    /* 1 起始闭区间；0 表示最后一页 */
    uint32_t fallback_dpi;                 /* 回退/RASTER 渲染 DPI；0 默认 300；有效 72..1200 */
    ofdium_raster_format fallback_format;  /* PNG */
    uint32_t jpeg_quality;                 /* 1..100；0 默认 90；仅 JPEG 编码使用 */
    uint32_t max_ops_per_page;             /* 单页图元操作上限；0 默认 2000000 */
    uint32_t flags;                        /* 保留；必须为 0 */
    uint64_t max_raster_pixels;            /* 单页位图像素上限；0 默认 64000000 */
    const char* password;                  /* 普通窄字符（CP_ACP）；NULL 表示未提供；调用期间有效，库不保留 */
} ofdium_options;

typedef struct ofdium_progress {
    ofdium_stage stage;
    uint32_t page_index; /* 0 起始；非 CONVERTING 阶段为 UINT32_MAX */
    uint32_t page_count; /* 本次选中页数；ANALYZING 完成前为 0 */
} ofdium_progress;

/* 进度回调：返回 0 继续；返回非 0 请求取消，在调用线程同步触发。 */
typedef int (OFDIUM_CALL *ofdium_progress_fn)(const ofdium_progress* progress, void* user_data);

/* 日志回调：message 仅在回调期间有效；level 为 DEBUG/INFO/WARNING/ERROR；同步触发。 */
typedef void (OFDIUM_CALL *ofdium_log_fn)(ofdium_log_level level, const char* utf8_message, void* user_data);

/* 回调集合：可为 NULL；非 NULL 时须由 ofdium_callbacks_init 初始化。大小 32 字节。 */
typedef struct ofdium_callbacks {
    uint32_t struct_size;
    ofdium_progress_fn on_progress; /* 可为 NULL */
    ofdium_log_fn on_log;           /* 可为 NULL */
    void* user_data;                /* 原样透传给回调 */
} ofdium_callbacks;

OFDIUM_API void OFDIUM_CALL ofdium_options_init(ofdium_options* options);
OFDIUM_API void OFDIUM_CALL ofdium_callbacks_init(ofdium_callbacks* callbacks);
OFDIUM_API uint32_t OFDIUM_CALL ofdium_abi_version(void);
OFDIUM_API const char* OFDIUM_CALL ofdium_version_string(void);
OFDIUM_API const char* OFDIUM_CALL ofdium_error_string(ofdium_error_code error_code);

/*
 * 文件转文件：
 *   pdf_path / ofd_path 为普通窄字符路径（Windows 系统 ANSI 代码页，不强制 UTF-8）；
 *   options/callbacks 可为 NULL（默认）。
 *   error_message 可为 NULL（error_message_size 视为 0）。
 *   输出先写到输出目录下的临时文件，成功后原子替换 ofd_path；
 *   失败或取消不产生/不修改目标文件。
 */
OFDIUM_API ofdium_error_code OFDIUM_CALL ofdium_convert_file(
    const char* pdf_path,
    const char* ofd_path,
    const ofdium_options* options,
    const ofdium_callbacks* callbacks,
    char* error_message,
    size_t error_message_size);

#ifdef __cplusplus
} /* extern "C" */
} /* namespace ofdium */
#endif

#endif /* OFDIUM_OFDIUM_H_ */
```

### 2.1 导出符号与 DLL 信息

- DLL 文件名 `OFDium.dll`，导入库 `OFDium.lib`；x64 下只有一种调用约定，`OFDIUM_CALL` 仍显式标注为 `__cdecl`。
- 仅导出上表 6 个函数；不导出 C++ 符号、STL 类型、异常或内部工具函数。建议同时提供 `.def` 或链接器导出列表，保证 Release/Debug 导出集合一致。
- **C++ 命名空间**：公开头文件在 `__cplusplus` 下用 `namespace ofdium` 包裹全部类型与函数声明，C++ 调用方使用 `ofdium::ofdium_options`、`ofdium::ofdium_convert_file`、`ofdium::OFDIUM_OK` 等限定名；声明保持 `extern "C"`，因此 DLL 导出符号与 C 调用方看到的全局符号仍是 `ofdium_*`，不产生 C++ 修饰名，C 编译器不感知命名空间。`OFDIUM_API`、`OFDIUM_CALL`、`OFDIUM_ABI_VERSION` 等宏在命名空间外（预处理宏无命名空间）。
- v1 仅提供文件转文件接口，不提供内存缓冲接口（`ofdium_convert_memory` / `ofdium_free_buffer` 已按 D-25 移除）；后续如需内存或流式能力，通过追加新函数实现，不破坏现有 ABI。
- 公开头文件不包含 `<windows.h>`、`<stdbool.h>` 之外的平台头或任何 C++ 头；`<stddef.h>`、`<stdint.h>` 为唯一依赖。
- 版本策略：`OFDIUM_ABI_VERSION` 只在破坏性变更时递增；新增函数、追加枚举值、在结构体末尾追加字段不递增 ABI。`OFDIUM_VERSION_STRING` 与 CMake 工程版本、报告 `tool.version` 保持一致（当前 `1.0.0`，D-55/D-59）。

### 2.2 x64 结构体布局冻结表（实现须用 `static_assert` 校验）

`sizeof(enum) == 4`（MSVC/Clang-cl/MinGW 在 Windows x64 上一致；实现内静态断言）。

| 结构体 | 字段 | 偏移（字节） | 大小 |
|---|---|---:|---:|
| `ofdium_options` | `struct_size` | 0 | 4 |
|  | `mode` | 4 | 4 |
|  | `font_policy` | 8 | 4 |
|  | `first_page` | 12 | 4 |
|  | `last_page` | 16 | 4 |
|  | `fallback_dpi` | 20 | 4 |
|  | `fallback_format` | 24 | 4 |
|  | `jpeg_quality` | 28 | 4 |
|  | `max_ops_per_page` | 32 | 4 |
|  | `flags` | 36 | 4 |
|  | `max_raster_pixels` | 40 | 8 |
|  | `password` | 48 | 8 |
|  | **合计** |  | **56** |
| `ofdium_callbacks` | `struct_size` | 0 | 4 |
|  | （填充） | 4 | 4 |
|  | `on_progress` | 8 | 8 |
|  | `on_log` | 16 | 8 |
|  | `user_data` | 24 | 8 |
|  | **合计** |  | **32** |
| `ofdium_progress` | `stage` | 0 | 4 |
|  | `page_index` | 4 | 4 |
|  | `page_count` | 8 | 4 |
|  | **合计** |  | **12** |

> 说明：v1 评审稿把 `ofdium_options` 从 80 字节化为 64 字节；随后按 D-36 移除 `report_path`，总大小为 56 字节（未发布前冻结基线修订）。

## 3. 接口语义约定

### 3.1 `struct_size` 与版本兼容规则

- 调用方必须先用 `ofdium_options_init` / `ofdium_callbacks_init` 初始化，函数会清零结构体、填写 `struct_size = sizeof(...)` 与默认值。
- **当前 v1 库**：`options` 的 `struct_size` 必须等于 `sizeof(ofdium_options)`（56）；`callbacks` 的 `struct_size` 必须等于 `sizeof(ofdium_callbacks)`（32）。不等返回 `OFDIUM_ERR_INVALID_ARGUMENT`，错误信息说明库期望大小与调用方提供大小。
- **未来兼容**：库接受的最小大小是其已认识的 v1 前缀大小；对调用方结构体小于库内结构体的情况，库按调用方给出的 `struct_size` 只读取已提供字段，未提供的新增字段取默认值；调用方结构体大于库内已知大小时拒绝（`INVALID_ARGUMENT`），避免旧 DLL 静默忽略新调用方的字段。
- 结构体字段只能追加在末尾，不能删除、重排或改变已有字段类型/语义；回调结构体与 options 结构体同理。

### 3.2 选项默认值、范围与校验

| 字段 | 默认值（`init`/零值） | 有效范围/约束 | 出错处理 |
|---|---|---|---|
| `mode` | `AUTO` | `AUTO`/`VECTOR_ONLY`/`RASTER` | 未知值 → `INVALID_ARGUMENT` |
| `font_policy` | `AUTO` | `AUTO`/`PREFER_TEXT`/`PREFER_VISUAL` | 未知值 → `INVALID_ARGUMENT`；P1 实现见 3.4 |
| `first_page` | 0 | 0 或 1..PDF 页数；与 `last_page` 解析后须 `first_page <= last_page` | 语法非法 → `INVALID_ARGUMENT`（打开前）；超页数 → `INVALID_ARGUMENT`（打开后，写报告） |
| `last_page` | 0 | 0 或 1..PDF 页数；0 表示最后一页 | 同上 |
| `fallback_dpi` | 0 → 有效默认 300 | 72..1200；0 表示默认；其余越界 → `INVALID_ARGUMENT` | 同左 |
| `fallback_format` | `PNG` | `PNG`/`JPEG` | 未知值 → `INVALID_ARGUMENT` |
| `jpeg_quality` | 0 → 有效默认 90 | 1..100；0 表示默认；其余越界 → `INVALID_ARGUMENT` | 仅 JPEG 编码生效 |
| `max_raster_pixels` | 0 → 有效默认 64,000,000 | 0 表示默认；非 0 最小 1,000,000（小预算测试可显式设小；低于 1,000,000 视为非法） | 超限自动降 DPI（见 3.5） |
| `max_ops_per_page` | 0 → 有效默认 2,000,000 | 0 表示默认；非 0 至少 1 | 超限按 3.4/3.5 处理 |
| `flags` | 0 | 必须为 0 | 非 0 → `INVALID_ARGUMENT` |
| `password` | `NULL` | 普通窄字符（CP_ACP）；`NULL` 表示未提供；非 `NULL`（含空串）表示已提供口令 | 非法 CP_ACP 字节 → `INVALID_ARGUMENT`；口令缺失/错误见错误码表 |

- `options == NULL` 等价于所有字段取默认值；`callbacks == NULL` 等价于无回调。
- 所有指针字段只在调用期间被库读取，函数返回后不保留。
- 参数校验失败时不写报告；无法写 `error_message` 的情况（NULL 缓冲且 size>0）直接返回 `INVALID_ARGUMENT`。

### 3.3 错误码与错误信息

- 返回值为总错误码；`OFDIUM_OK`（0）表示无错误、输出已成功提交（文件原子替换完成）；非 0 表示失败或取消。报告写失败不改变返回值。
- `ofdium_error_string(error_code)` 返回静态字符串，非法枚举值返回 `"UNKNOWN"`。

| 数值 | 枚举 | `error_string` / 报告 `error` | 触发条件 |
|---:|---|---|---|
| 0 | `OFDIUM_OK` | `OK` | 成功提交输出 |
| 1 | `OFDIUM_ERR_INVALID_ARGUMENT` | `INVALID_ARGUMENT` | 空指针、`struct_size` 不符、非法枚举、`flags != 0`、页码范围/DPI/质量非法、输入=输出路径、路径为空、口令非法 CP_ACP 字节、路径转码失败等 |
| 2 | `OFDIUM_ERR_IO` | `IO` | 输入不存在/不可读、输出或报告路径无法创建/写入、磁盘不足、原子替换失败等 I/O 失败 |
| 3 | `OFDIUM_ERR_OPEN_PDF` | `OPEN_PDF` | 输入不是 PDF、PDF 损坏且 MuPDF 无法修复、无法打开等 |
| 4 | `OFDIUM_ERR_PASSWORD_REQUIRED` | `PASSWORD_REQUIRED` | 加密 PDF 需要口令而未提供（`password == NULL`） |
| 5 | `OFDIUM_ERR_WRONG_PASSWORD` | `WRONG_PASSWORD` | 提供了口令但认证失败 |
| 6 | `OFDIUM_ERR_UNSUPPORTED_INPUT` | `UNSUPPORTED_INPUT` | 可打开但不支持的输入形态（如 XFA-only；P1 实测后固化边界） |
| 7 | `OFDIUM_ERR_UNSUPPORTED_FEATURE` | `UNSUPPORTED_FEATURE` | `VECTOR_ONLY` 命中需回退的特性时含页号与原因码；ZIP32 格式容量超限时指出超限字段（D-49） |
| 8 | `OFDIUM_ERR_CANCELLED` | `CANCELLED` | 进度回调返回非 0；输出不提交 |
| 9 | `OFDIUM_ERR_BUDGET_EXCEEDED` | `BUDGET_EXCEEDED` | 像素/图元预算无法满足（例如回退 DPI 降到 72 仍超 `max_raster_pixels`，或 `VECTOR_ONLY` 超 `max_ops_per_page`） |
| 10 | `OFDIUM_ERR_OUT_OF_MEMORY` | `OUT_OF_MEMORY` | 内存分配失败 |
| 11 | `OFDIUM_ERR_INTERNAL` | `INTERNAL` | 未归类的内部错误（必须附错误信息；视为缺陷） |

- `error_message` 语义：
  - 当 `error_message == NULL` 时，`error_message_size` 必须为 0；否则返回 `INVALID_ARGUMENT`。
  - 当 `error_message != NULL` 且 `error_message_size > 0` 时：成功写入空串；失败/取消写入以 `\0` 结尾的 UTF-8 英文可读信息（超长截断，保证 NUL 结尾）；`error_message_size == 0` 时不写入。
  - 错误信息不作为稳定契约；稳定判断依据为错误码与报告原因码。错误信息开头建议包含错误码名（如 `[OPEN_PDF] cannot open ...`），便于日志定位。
- 校验顺序（同时存在多个问题时返回第一个命中）：`error_message` 参数一致性 → `options` 结构/枚举/范围 → `callbacks` 结构 → 口令 ACP 转码 → 调用输入/输出路径与指针约束 → 路径按系统代码页转 UTF-16 → 打开 PDF。同一 `INVALID_ARGUMENT` 下具体信息可能随实现调整，但错误码一致。

### 3.4 模式、字体策略与回退

- `AUTO`：优先矢量；命中尚未支持/风险过高的特性、或超出图元预算是整页回退，整页回退按 D-23 选择有效 DPI（扫描件优先 `max(源图有效 DPI, fallback_dpi)`，无有效源图 DPI 时用 `fallback_dpi`），再受 `max_raster_pixels` 约束（见 3.5）。
- `VECTOR_ONLY`：不执行回退；命中回退特性返回 `UNSUPPORTED_FEATURE`，超出图元预算返回 `BUDGET_EXCEEDED`；错误信息与报告包含首个触发页号与原因码（如 `CLIP_PATH` 等）。`VECTOR_ONLY` 下扫描件图像若可原样写出仍算矢量模式（不视作回退）。
- `RASTER`：跳过矢量捕获，逐页直接按 `fallback_dpi` 渲染为整页图片；**不应用 D-23 的扫描件自动提高 DPI 规则**；仍受 `max_raster_pixels` 约束（可自动降 DPI，见 3.5）。页面报告 `mode` 为 `raster_forced`，`raster_dpi` 为实际值。
- `font_policy`（P3 已实现）：
  - `AUTO`（D-17）：源有可复用嵌入字体（TrueType `FontFile2`，或 OpenType/CFF `FontFile3 /OpenType`）则整字体嵌入；无嵌入字体则写逻辑字体引用系统字体（报告 `system_reference` + `FONT_SYSTEM_REFERENCE` 告警）；嵌入字体程序存在但不可用（如裸 CFF/Type1）记 `FONT_PROGRAM_UNUSABLE` 并按系统引用处理；Type3 或无法可靠映射 Unicode 时优先字形轮廓化并记 `FONT_OUTLINED`/`UNICODE_UNMAPPED`，无法轮廓化才整页回退。
  - `PREFER_TEXT`：可嵌入字体仍直接嵌入；无可用嵌入字体时替换为随库/运行时的开源替换字体并嵌入（拉丁文本用 MuPDF 内置 Noto Serif，CJK 文本用 MuPDF 内置 Source Han Serif SC，均 SIL OFL 1.1），报告 `substituted` + `FONT_SUBSTITUTED`；替换字库缺字时改为字形轮廓化，禁止输出错误字符。
  - `PREFER_VISUAL`：可嵌入字体仍直接嵌入；无法嵌入的字体用字形轮廓路径表达，报告 `outlined` + `FONT_OUTLINED`，保留视觉矢量但失去文本层。

### 3.5 光栅预算与 DPI 钳制

- 对给定页面（宽 `w_pt`、高 `h_pt`）与候选 DPI `d`：预测像素数 `W(d) × H(d)`，其中 `W/H` 按 MuPDF/渲染器实际取整规则向上取整。若超过 `max_raster_pixels`，库将 `d` 向下调整（整数 DPI，最小 72）直到满足预算或达到 72。
- 若首次调整后 `d < 原始有效 DPI`，在页面与全局告警中记录 `RASTER_DPI_CLAMPED`（`raster_dpi` 为最终值）；若 72 DPI 仍超预算，该页无法回退：`AUTO`/`RASTER` 返回 `OFDIUM_ERR_BUDGET_EXCEEDED`（`VECTOR_ONLY` 不受光栅预算影响）。
- 自动降 DPI 只发生在需要整页光栅化时；纯矢量页不受 `max_raster_pixels` 影响（但图片资源解码仍受预算/内存约束，超限按 04 文档回退规则处理并在 P4 细化）。

### 3.6 回调约定

- 回调均在调用线程同步触发；库不创建内部线程调用回调。调用方在回调中做耗时操作会拖慢转换。
- 进度回调 `on_progress`：
  - 调用时机：OPENING、ANALYZING、每页开始/结束的 CONVERTING、FINALIZING、WRITING_REPORT。具体次数允许实现微调，但阶段顺序必须为 0→1→2→3→4 单调递增。
  - `CONVERTING` 时 `page_index` 为 0 起始输出页序号，`page_count` 为本次选中总页数；其他阶段 `page_index == UINT32_MAX`；ANALYZING 完成前 `page_count` 可能为 0（OPENING/初始阶段）。
  - 返回非 0 表示请求取消：库尽快停止，清理临时文件，返回 `OFDIUM_ERR_CANCELLED`；取消后不再触发进度回调（仍可触发日志与写报告）。
- 日志回调 `on_log`：仅传递诊断信息，`utf8_message` 保证在回调期间有效；一般只在 WARNING/ERROR 时触发（DEBUG 默认不产生）；日志内容不作为稳定契约。
- 回调内不得递归调用任何 `ofdium_convert_*`；不得让 C++ 异常逃逸到 C 边界（未定义行为）。回调内访问已释放的 `user_data` 由调用方负责。
- `error_message` 与回调缓冲所有权：回调参数指向的字符串只在回调期间有效，库返回后调用方不得持有。

### 3.7 报告 JSON 契约 v1

报告使用 UTF-8、无 BOM、合法 JSON；顶层 schema 标识为 `"ofdium.report/1"`，字段只追加不删除，语义变化升级 schema。报告固定写到输出路径后追加 `.report.json`（如 `out.ofd` → `out.ofd.report.json`），同样先写同目录临时文件再原子替换；写失败仅通过日志回调告警（若存在），不改变转换状态码。参数校验阶段就失败的调用不写报告；打开/分析/转换/取消/内部错误只要 `ofd_path` 合法且已确定报告路径，均尽力写出。

```json
{
  "schema": "ofdium.report/1",
  "tool": { "name": "OFDium", "version": "1.0.0", "mupdf_version": "1.28.7" },
  "result": { "error": "OK", "error_code": 0, "message": "" },
  "input": { "page_count": 12, "selected_pages": 12, "first_page": 1, "last_page": 12, "encrypted": false },
  "output": { "pages_written": 12, "byte_size": 345678 },
  "options": {
    "mode": "auto",
    "font_policy": "auto",
    "fallback_dpi": 300,
    "fallback_format": "png",
    "jpeg_quality": 90,
    "max_raster_pixels": 64000000,
    "max_ops_per_page": 2000000
  },
  "summary": {
    "pages_total": 12,
    "pages_vector": 11,
    "pages_raster_fallback": 1,
    "pages_raster_forced": 0,
    "scan_pages": 3,
    "warning_count": 4,
    "fallback_reason_counts": { "BLEND_MODE": 1 },
    "grade_counts": { "A": 10, "B": 1, "C": 1, "D": 0 }
  },
  "pages": [
    {
      "index": 0,
      "source_page": 1,
      "mode": "vector",
      "grade": "A",
      "scan_page": false,
      "fallback_reasons": [],
      "raster_dpi": 0,
      "objects": { "text": 12, "paths": 34, "images": 2, "shadings": 0, "clips": 1 },
      "fonts": [
        { "name": "SimSun", "strategy": "system_reference", "subset": false }
      ],
      "warnings": [
        { "code": "FONT_SYSTEM_REFERENCE", "message": "font is referenced from system fonts" }
      ]
    }
  ],
  "warnings": [
    { "code": "FONT_SYSTEM_REFERENCE", "page": 1, "message": "font is referenced from system fonts" }
  ]
}
```

（上例 `pages`/`warnings` 为节选示意；完整报告包含全部已处理页与全部告警。）

字段约定：

| 字段 | 说明 |
|---|---|
| `schema` | 固定 `"ofdium.report/1"` |
| `tool.name/version/mupdf_version` | 固定 `"OFDium"`、`ofdium_version_string()`、MuPDF 版本 `"1.28.7"` |
| `result.error` / `error_code` / `message` | 与 C API 返回值及错误信息一致（`error` 为错误码稳定的英文名，如 `"OK"`/`"OPEN_PDF"`；`error_code` 为数值）；成功时 `message` 为空串；失败/取消时尽量保留已生成的摘要信息 |
| `input.page_count` / `selected_pages` / `first_page` / `last_page` | 源 PDF 总页数、选中页数、解析后的 1 起始首尾页；打开失败时页数字段为 0 |
| `input.encrypted` | 源 PDF 带加密字典（即使无口令或 owner 口令无密码打开）为 true |
| `output.pages_written` / `byte_size` | 成功时为已提交页数与最终 OFD 字节数；失败/取消时为已写出页数（0）与 0 |
| `options.*` | 解析默认值后的有效请求值（如 `fallback_dpi` 写 300 而非 0）；字符串小写：`mode` = `auto`/`vector_only`/`raster`，`font_policy` = `auto`/`prefer_text`/`prefer_visual`，`fallback_format` = `png`/`jpeg` |
| `summary.pages_total` | 实际记录在 `pages` 中的页数；成功时等于 `selected_pages` |
| `summary.pages_vector` / `pages_raster_fallback` / `pages_raster_forced` | 按 `pages[].mode` 统计已完成页，排除 D 级触发页（D-52） |
| `summary.scan_pages` | 判定为扫描件的页数（源页特征统计；`RASTER` 模式不做捕获时可用低成本判定或恒为 0，P1 基线时固化；同一判定在报告中保持一致） |
| `summary.warning_count` | 顶层 `warnings[]` 条目数 |
| `summary.fallback_reason_counts` | 原因码 → 含该原因码的页数；每页同一原因只计 1 次；键按字母升序输出 |
| `summary.grade_counts` | 转换器侧结构预判等级页数分布 `{ "A", "B", "C", "D" }`；规则与 `pages[].grade` 一致；外部视觉/XSD 度量可在基线工具中追加最终等级 |
| `pages[].index` / `source_page` | 输出页 0 起始序号（对应 `Page_0` 起）/ 源 PDF 1 起始页号 |
| `pages[].mode` | `vector` / `raster_fallback` / `raster_forced` |
| `pages[].grade` | 转换器侧结构预判等级：`A` = 矢量页且仅含信息级记录（允许 `FONT_SYSTEM_REFERENCE`、`IMAGE_REENCODED`、`RASTER_DPI_CLAMPED`）；`B` = 矢量页含降级告警（如 `COLOR_CONVERTED` 等）；`C` = `raster_fallback` 或 `raster_forced`；`D` = 未产出页或 `VECTOR_ONLY` 失败页（`mode=vector` 且 `fallback_reasons` 非空）。最终验收等级以 06 文档的视觉/文本/合规度量门禁为准 |
| `pages[].scan_page` | 是否判定为扫描件页；回退/矢量模式用捕获分析，RASTER 模式按上条约定 |
| `pages[].fallback_reasons` | 稳定原因码列表（04 文档 7.2 节），仅 `raster_fallback` 页非空；按原因码字母升序去重；`VECTOR_ONLY` 失败时报告记录触发页与原因 |
| `pages[].raster_dpi` | 整页光栅化（含 AUTO 回退与 RASTER 模式）实际使用的整数 DPI；矢量页为 0 |
| `pages[].objects` | 矢量页为实际写出对象计数（`text`/`paths`/`images`/`shadings`/`clips`）；光栅页固定 `{ "text": 0, "paths": 0, "images": 1, "shadings": 0, "clips": 0 }` |
| `pages[].fonts[]` | 实际使用字体：`name` 为写入 OFD 的逻辑/嵌入字体名；`strategy` 为 `embedded` / `system_reference` / `substituted` / `outlined`；`subset` 布尔（`system_reference` 恒 false）；按首次使用顺序去重 |
| `pages[].fonts[].subset` | 按实际写出资源判定，合并条目仅在关联的字体资源全部子集化时为 true。子集失败后保留整字体应产生全局 `FONT_SUBSET_FAILED` 告警；单纯未缩小不算失败（D-51）。 |
| `pages[].warnings[]` | 该页告警事件（含 `code`/`message`；页内对象的 `page` 字段可省略） |
| `warnings[]` | 全局告警列表，每事件一条：`code`（稳定）、`page`（源 PDF 1 起始页号；文档级为 null）、`message`（英文可读，不稳定） |
| 失败/取消时 | `result` 反映真实状态；`pages` 包含已完成页及 `VECTOR_ONLY` 的 D 级触发页；后者保留原因并计入总记录和等级分布，不计入成功模式页数（D-52）；`output` 为 0/0（或已提交文件字节数仅在成功时） |

- 报告 JSON 输出必须做合法 JSON 字符串转义（控制字符、引号、反斜杠、非 ASCII UTF-8 原样输出或 `\u` 转义均可，但必须合法且 UTF-8）。
- 稳定性：`code`、枚举字符串、字段名、字段语义稳定；`message` 不稳定。原因码完整表见 04 文档 7.2 节。

### 3.8 内存所有权

| 对象 | 所有者 | 释放方式 |
|---|---|---|
| `options`/`callbacks` 内的指针（`password`、`user_data`） | 调用方 | 调用期间有效，库不保留（`password` 按 CP_ACP 读取并转 UTF-8 内部使用；`user_data` 仅原样透传给回调） |
| `error_message` 缓冲 | 调用方 | 库写入，调用方分配/释放 |

- 库不向调用方分配或返回任何需要释放的内存；所有输出通过文件路径提交（v1 仅文件接口，见 D-25）。
- 库内部使用 `RAII` 管理所有临时缓冲；任何失败/取消路径不得泄漏或留下临时文件。

### 3.9 文件原子性、路径与临时文件

- 文件输入：路径必须是可读文件；不存在/不可读/打开失败按错误码区分（路径不存在/无法访问 → `IO`；文件内容不是合法 PDF → `OPEN_PDF`）。
- 文件输出：
  - 先在输出目标所在目录创建临时文件（命名由库生成，含 PID/序号/随机或单调后缀，不位于用户可控子路径），完整写出并关闭/刷新后再原子替换目标文件（Windows `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)` 或等价实现）。
  - 成功前目标文件保持原状（若存在）；失败/取消删除临时文件；不创建空目标文件。
  - 输出目录不存在不自动创建，返回 `IO`。
  - 输入路径与输出路径指向同一文件 → `INVALID_ARGUMENT`；报告路径固定为 `<ofd_path>.report.json`，不覆盖输入/输出（仍做词法冲突检查）。
- 路径与口令编码：`pdf_path`/`ofd_path` 与 `password` 为普通窄字符 C 字符串，按 Windows 当前系统 ANSI 代码页（`CP_ACP`）解释并转换为 UTF-16/UTF-8；不要求 UTF-8，也不依赖调用方设置 UTF-8 代码页。空路径或转码失败 → `INVALID_ARGUMENT`。库不修改当前工作目录、不写除输出/报告/同目录临时文件外的文件。

### 3.10 线程、并发与可重入

- 库内无可变全局状态（仅只读版本常量及 MuPDF 一次性只读初始化）；不同线程可用不同参数并发调用 `ofdium_convert_file`。
- 同一次转换不可重入：不要在回调中递归调用转换函数（未定义行为）；回调为同步调用。
- 同一输出路径的并发写由调用方互斥；即使并发，临时文件+原子替换也保证目标文件不会是半截内容（最后成功提交者生效；临时文件名不得碰撞）。
- 全局只读初始化不得在 `DllMain` 中执行重活；首次调用时通过 C++ `std::once_flag` 或等价机制完成。

### 3.11 调用时序

```
调用方                                     OFDium.dll
  │ ofdium_options_init / 填字段              │
  │ ofdium_callbacks_init / 填回调（可选）      │
  │ ofdium_convert_file(pdf, ofd, &opt, ...)   │
  │ ─────────────────────────────────────────> │ 校验参数（失败立即返回）
  │ <── on_progress { OPENING } ────────────── │ 打开 PDF（必要时口令）
  │ <── on_progress { ANALYZING } ──────────── │ 页数/几何/元数据/页范围
  │   for each page:                           │
  │ <── on_progress { CONVERTING, i, N } ───── │ 捕获/规划/光栅化/写出
  │ <── on_progress { CONVERTING, i+1, N } ─── │ （或结束回调）
  │ <── on_progress { FINALIZING } ─────────── │ 收尾写资源/文档 XML，提交原子输出
  │ <── on_progress { WRITING_REPORT } ─────── │ 写报告（失败不影响状态）
  │ <── 返回值 + error_message ─────────────── │
```

## 4. 错误处理与取消的补充规则

- 打开 PDF：
  - 输入不存在/无法读取 → `IO`；非 PDF/严重损坏 → `OPEN_PDF`。
  - 需要口令且 `password == NULL` → `PASSWORD_REQUIRED`；提供口令但认证失败 → `WRONG_PASSWORD`；`password` 非 `NULL` 且为空串视为已提供空口令尝试，非空值先按 CP_ACP 转 UTF-8 再交给 MuPDF。
  - 无用户口令（仅 owner 口令）可无密码打开，`input.encrypted = true`。
- 分析/转换页数范围：打开后若 `first_page`/`last_page` 超出实际页数或解析后不合法 → `INVALID_ARGUMENT`（写报告，`input.page_count` 已知）。
- 页面级可恢复失败（AUTO）：产出回退页并继续；若回退也失败则整次返回相应致命错误码（`BUDGET_EXCEEDED` 等），保留已完成页的报告摘要但输出不提交。
- 取消：
  - 在任一进度回调返回非 0 后进入取消流程；不得再调用进度回调；允许触发 ERROR 日志和写报告；清理全部临时文件；返回 `OFDIUM_ERR_CANCELLED`。
  - 在 `FINALIZING` 或 `WRITING_REPORT` 阶段取消：若输出已提交（原子替换完成）则不再可取消，按成功返回；因此最终提交前的最后一个取消检查点必须在提交前。提交后 `on_progress(WRITING_REPORT)` 即使返回非 0 也只是忽略或按约定不再影响 `OK`（实现须固定并测试，建议：提交后不再接受取消，进度回调仅在 `FINALIZING` 之前检查返回值）。
- 输出写入失败：`IO`；不得留下半成品目标文件；若目标原本存在必须保持原内容。
- 所有 MuPDF 调用必须包在 `fz_try/fz_catch` 中并映射到内部错误，不允许异常/崩溃逃逸；截断/畸形 PDF 属重点回归样本。

## 5. 测试与验收要点（P1 ABI 冻结后）

1. **纯 C 与 C++ 编译测试**：以 C99 编译器仅包含 `include/ofdium/ofdium.h` 编译测试（MSVC `/TC` 或独立 C 工程），确认无 C++ 依赖、无 Windows 头依赖；以 C++20 编译器包含同一头文件，确认 `ofdium::` 命名空间下类型/函数/枚举可用，且导出符号与 C 一致（无 C++ 名称修饰泄漏）。
2. **默认值与结构体大小测试**：`*_init` 后所有字段等于默认值，`struct_size` 正确；C++ 实现内 `static_assert(sizeof(...))` 与偏移断言；`struct_size` 不符/非法枚举/`flags!=0`/范围越界返回 `INVALID_ARGUMENT` 并正确写 `error_message`。
3. **错误信息缓冲**：NULL 缓冲+size=0 合法；NULL 缓冲+size>0 非法；小缓冲截断且 NUL 结尾；成功写空串。
4. **文件原子性**：成功替换已有文件；失败/取消时目标原有内容不变且无临时残留；输出目录不存在返回 `IO`；输入=输出返回 `INVALID_ARGUMENT`；中文/空格窄字符路径（按系统 ANSI 代码页编码）与 CP_ACP 口令可正常使用；空路径/转码失败返回 `INVALID_ARGUMENT`。
5. **回调与取消**：阶段顺序单调；CONVERTING 的 `page_index/page_count` 正确；在 OPENING/ANALYZING/CONVERTING/FINALIZING 不同阶段取消均返回 `CANCELLED` 且不提交；取消后不再有进度回调。
6. **报告契约**：成功/失败/取消场景的侧车报告（`<ofd_path>.report.json`）；JSON 合法性、字段一致性、`summary` 与 `pages` 一致、原因码/告警稳定；`ofdium.report/1` 样例 golden 测试；相同输入+选项两次运行报告与 OFD 字节一致（确定性，D-10）。
7. **线程并发**：多线程同时转换不同输入/输出无数据竞争、无崩溃、结果正确；同一输入可并发转换为不同输出。
8. **导出符号与 ABI**：DLL 仅导出 6 个规定函数；导入库可被纯 C 工程链接；Release 与 Debug 行为一致；无 C++ 名称修饰泄漏。
9. **多阅读器/校验**：生成 OFD 通过严格 XSD/校验器，OFDRW 与 zc310 渲染可打开；按用户确认不再要求商业阅读器抽检矩阵（D-36）。

## 6. 已确认项（v1.0 冻结，D-28）

以下 13 项均已按用户评审意见确认并冻结：

1. **命名**：`OFDium.dll` / `OFDium.lib` / `include/ofdium/ofdium.h`，C ABI 前缀 `ofdium_` / `OFDIUM_`，报告 `ofdium.report/1` 与 `tool.name="OFDium"`。（已按用户指定 DLL 名为 `OFDium` 推导，请确认 API 前缀同步更名。）
2. **options 布局**：相较 v0.1 草案重排字段；经 D-36 移除 `report_path` 后为 56 字节（见 2.2）。
3. **`struct_size` 策略**：v1 精确等于 `sizeof`；未来新版接受旧的小结构并按默认值补齐、拒绝大于库已知的结构。
4. **`PREFER_TEXT` / `PREFER_VISUAL`**：枚举值冻结；P3 起已实现（见 3.4），不再返回 `UNSUPPORTED_FEATURE`。
5. **`RASTER` 模式 DPI**：只使用 `fallback_dpi`，不套用 D-23 扫描件自动提高 DPI；`AUTO` 的回退页才按 D-23 自动取 `max(源图有效 DPI, fallback_dpi)`。
6. **无 `temp_dir` 选项**：文件输出临时文件放目标同目录，不设独立临时目录字段。
7. **每调用错误缓冲**：不增加线程局部 `ofdium_last_error`；错误信息通过每次调用的 `error_message` 返回，日志通过 `on_log` 回调。
8. **报告失败不改变状态**：报告固定写到 `<ofd_path>.report.json`，写失败只告警。
9. **版本**：产品版本 `1.0.0`、ABI v1；头文件、DLL、CLI、报告、OFD CreatorVersion 及交付包与当前发布版本一致（D-55）。
10. **`max_raster_pixels` 下限**：显式设置时最小 `1,000,000`（便于测试小预算），`0` 默认 64,000,000；`fallback_dpi` 自动钳制下限 72。
11. **仅文件接口**：按用户要求（D-25）不提供 `ofdium_convert_memory` 与 `ofdium_free_buffer`；v1 导出 6 个函数。
12. **路径与口令编码（D-26、D-36）**：路径参数 `pdf_path`/`ofd_path` 与 `options.password` 使用普通窄字符（Windows 系统 ANSI 代码页 `CP_ACP`），不限制为 UTF-8；错误信息、日志与报告内容仍为 UTF-8。
13. **C++ 命名空间（D-27）**：头文件在 C++ 编译时以 `namespace ofdium` 包裹声明（`ofdium::ofdium_*`），DLL 导出仍为 C 链接 `ofdium_*`；纯 C 调用方不受影响。

> v1.0 已冻结（D-28）。公开头文件 `include/ofdium/ofdium.h` 与 P1 工程骨架按本文件实现；后续新增渲染/文字搜索等能力只能通过追加新函数/枚举值/结构体末尾字段实现，不破坏现有 ABI。
