cmake_minimum_required(VERSION 3.28)
project(OFDium VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "OFDium v1 supports Windows x64 only")
endif()

set(OFDIUM_MUPDF_ROOT "" CACHE PATH "MuPDF 1.28.7 SDK root (contains include/ and release/)")
if(NOT OFDIUM_MUPDF_ROOT AND DEFINED ENV{OFDIUM_MUPDF_ROOT})
    set(OFDIUM_MUPDF_ROOT "$ENV{OFDIUM_MUPDF_ROOT}")
endif()
if(NOT OFDIUM_MUPDF_ROOT AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/mupdf/include/mupdf/fitz.h")
    set(OFDIUM_MUPDF_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/mupdf")
endif()
if(NOT OFDIUM_MUPDF_ROOT)
    message(FATAL_ERROR "Set OFDIUM_MUPDF_ROOT to the MuPDF SDK root (or define environment variable OFDIUM_MUPDF_ROOT)")
endif()
set(OFDIUM_MUPDF_CONFIG "release" CACHE STRING "MuPDF library directory: release or debug")
if(NOT EXISTS "${OFDIUM_MUPDF_ROOT}/include/mupdf/fitz.h")
    message(FATAL_ERROR "MuPDF SDK header not found under OFDIUM_MUPDF_ROOT=${OFDIUM_MUPDF_ROOT}")
endif()
set(OFDIUM_MUPDF_LIB_DIR "${OFDIUM_MUPDF_ROOT}/${OFDIUM_MUPDF_CONFIG}")
if(NOT EXISTS "${OFDIUM_MUPDF_LIB_DIR}/libmupdf.lib" AND
   EXISTS "${OFDIUM_MUPDF_ROOT}/lib/${OFDIUM_MUPDF_CONFIG}/libmupdf.lib")
    set(OFDIUM_MUPDF_LIB_DIR "${OFDIUM_MUPDF_ROOT}/lib/${OFDIUM_MUPDF_CONFIG}")
endif()
if(NOT EXISTS "${OFDIUM_MUPDF_LIB_DIR}/libmupdf.lib")
    message(FATAL_ERROR "libmupdf.lib not found under ${OFDIUM_MUPDF_LIB_DIR}")
endif()

option(OFDIUM_BUILD_TESTS "Build OFDium tests" ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# 第三方 zlib 1.3.2（源码内置，zlib License，见 third_party/zlib/LICENSE）。
add_library(ofdium_zlib STATIC
    third_party/zlib/adler32.c
    third_party/zlib/compress.c
    third_party/zlib/crc32.c
    third_party/zlib/deflate.c
    third_party/zlib/infback.c
    third_party/zlib/inffast.c
    third_party/zlib/inflate.c
    third_party/zlib/inftrees.c
    third_party/zlib/trees.c
    third_party/zlib/uncompr.c
    third_party/zlib/zutil.c
)
target_include_directories(ofdium_zlib PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zlib")
target_compile_definitions(ofdium_zlib PRIVATE _CRT_SECURE_NO_WARNINGS)
target_compile_options(ofdium_zlib PRIVATE /W0 /utf-8)

# 核心静态库：只有 engine 接触 MuPDF；对外不导出 MuPDF/C++ 符号。
add_library(ofdium_core STATIC
    src/model.cpp
    src/platform.cpp
    src/engine.cpp
    src/capture.cpp
    src/ofd_writer.cpp
    src/report.cpp
    src/pipeline.cpp
)
target_include_directories(ofdium_core
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
# MuPDF 头文件作为 SYSTEM include，避免第三方头警告触发 /WX。
target_include_directories(ofdium_core SYSTEM PRIVATE "${OFDIUM_MUPDF_ROOT}/include")
target_compile_definitions(ofdium_core PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
target_compile_options(ofdium_core PRIVATE /W4 /WX /EHsc /permissive- /utf-8 /wd4611)
target_link_libraries(ofdium_core
    PUBLIC ofdium_zlib
    PRIVATE
        "${OFDIUM_MUPDF_LIB_DIR}/libmupdf.lib"
        "${OFDIUM_MUPDF_LIB_DIR}/libthirdparty.lib"
        advapi32
)

# 对外 DLL：仅 ABI 导出层 + 静态核心。
add_library(OFDium SHARED src/abi.cpp src/ofdium.rc)
target_include_directories(OFDium
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_compile_definitions(OFDium PRIVATE OFDIUM_BUILD_DLL NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(OFDium PRIVATE /W4 /WX /EHsc /permissive- /utf-8)
target_link_libraries(OFDium PRIVATE ofdium_core)
set_target_properties(OFDium PROPERTIES OUTPUT_NAME "OFDium" PREFIX "")

# 调试 CLI（不进入 DLL 运行时）。
add_executable(ofdium-cli tools/ofdium_cli.cpp)
target_include_directories(ofdium-cli PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_definitions(ofdium-cli PRIVATE NOMINMAX)
target_compile_options(ofdium-cli PRIVATE /W4 /WX /EHsc /permissive- /utf-8)
target_link_libraries(ofdium-cli PRIVATE OFDium)

if(OFDIUM_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# 交付安装布局：DLL/导入库/CLI、公开头文件、许可与文档。
install(TARGETS OFDium ofdium-cli
    RUNTIME DESTINATION bin
    ARCHIVE DESTINATION lib)
install(FILES include/ofdium/ofdium.h DESTINATION include/ofdium)
install(FILES README.md docs/04-ofd-writer-design.md docs/05-dll-api-design.md
              docs/08-integration-guide.md docs/09-limitations-and-known-issues.md
              docs/10-performance-comparison-report.md
              docs/quality-baseline.md docs/decisions.md docs/third-party-notices.md
        DESTINATION share/doc/ofdium)
install(FILES third_party/zlib/LICENSE DESTINATION share/doc/ofdium RENAME zlib-LICENSE.txt)

