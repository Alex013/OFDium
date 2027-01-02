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

/* 版本来源（D-55）：三个数值宏是唯一版本源，VERSION_STRING 与它们保持一致。 */
#define OFDIUM_ABI_VERSION 1u
#define OFDIUM_VERSION_MAJOR 1u
#define OFDIUM_VERSION_MINOR 0u
#define OFDIUM_VERSION_PATCH 0u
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
