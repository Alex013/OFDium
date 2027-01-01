cmake_minimum_required(VERSION 3.28)
project(ofdium_visual_tools VERSION 0.1.0 LANGUAGES CXX)

# 独立的视觉度量工具构建（不参与根工程，也不进入 DLL 交付）。
# 仅构建度量所需的 PDF 渲染器；OFD 渲染与像素比较源码位于 java/ 目录，由 Python 度量门禁按需调用 JDK 编译。

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "ofdium visual tools support Windows x64 only")
endif()

set(OFDIUM_MUPDF_ROOT "" CACHE PATH "MuPDF 1.28.7 SDK root (contains include/ and lib/release/)")
if(NOT OFDIUM_MUPDF_ROOT AND DEFINED ENV{OFDIUM_MUPDF_ROOT})
    set(OFDIUM_MUPDF_ROOT "$ENV{OFDIUM_MUPDF_ROOT}")
endif()
if(NOT OFDIUM_MUPDF_ROOT AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/mupdf/include/mupdf/fitz.h")
    get_filename_component(OFDIUM_MUPDF_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/mupdf" ABSOLUTE)
endif()
if(NOT OFDIUM_MUPDF_ROOT)
    message(FATAL_ERROR "Set OFDIUM_MUPDF_ROOT to the MuPDF SDK root (or define environment variable OFDIUM_MUPDF_ROOT)")
endif()
if(NOT EXISTS "${OFDIUM_MUPDF_ROOT}/include/mupdf/fitz.h")
    message(FATAL_ERROR "MuPDF SDK header not found under OFDIUM_MUPDF_ROOT=${OFDIUM_MUPDF_ROOT}")
endif()

set(OFDIUM_MUPDF_CONFIG "release" CACHE STRING "MuPDF library directory: release or debug")
set(OFDIUM_MUPDF_LIB_DIR "${OFDIUM_MUPDF_ROOT}/${OFDIUM_MUPDF_CONFIG}")
if(NOT EXISTS "${OFDIUM_MUPDF_LIB_DIR}/libmupdf.lib" AND
   EXISTS "${OFDIUM_MUPDF_ROOT}/lib/${OFDIUM_MUPDF_CONFIG}/libmupdf.lib")
    set(OFDIUM_MUPDF_LIB_DIR "${OFDIUM_MUPDF_ROOT}/lib/${OFDIUM_MUPDF_CONFIG}")
endif()
if(NOT EXISTS "${OFDIUM_MUPDF_LIB_DIR}/libmupdf.lib")
    message(FATAL_ERROR "libmupdf.lib not found under ${OFDIUM_MUPDF_LIB_DIR}")
endif()

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

add_executable(ofdium-pdf-render pdf_render.cpp)
target_include_directories(ofdium-pdf-render SYSTEM PRIVATE "${OFDIUM_MUPDF_ROOT}/include")
target_compile_definitions(ofdium-pdf-render PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
target_compile_options(ofdium-pdf-render PRIVATE /W4 /WX /EHsc /permissive- /utf-8 /wd4611)
target_link_libraries(ofdium-pdf-render PRIVATE
    "${OFDIUM_MUPDF_LIB_DIR}/libmupdf.lib"
    "${OFDIUM_MUPDF_LIB_DIR}/libthirdparty.lib"
    advapi32
)
