cmake_minimum_required(VERSION 3.24)
project(pdf2ofd_poc LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# MuPDF 1.28.7 SDK 预编译库使用动态 CRT（/MD），这里强制所有配置与其一致。
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")

set(PDF2OFD_MUPDF_ROOT "D:/Workspace/SDK/mupdf" CACHE PATH "MuPDF SDK root (contains include/ and release/)")
set(PDF2OFD_MUPDF_CONFIG "release" CACHE STRING "MuPDF lib directory: release or debug")

if(NOT EXISTS "${PDF2OFD_MUPDF_ROOT}/include/mupdf/fitz.h")
    message(FATAL_ERROR "MuPDF SDK not found at ${PDF2OFD_MUPDF_ROOT}")
endif()

set(MUPDF_LIB_DIR "${PDF2OFD_MUPDF_ROOT}/${PDF2OFD_MUPDF_CONFIG}")
if(NOT EXISTS "${MUPDF_LIB_DIR}/libmupdf.lib" AND
   EXISTS "${PDF2OFD_MUPDF_ROOT}/lib/${PDF2OFD_MUPDF_CONFIG}/libmupdf.lib")
    set(MUPDF_LIB_DIR "${PDF2OFD_MUPDF_ROOT}/lib/${PDF2OFD_MUPDF_CONFIG}")
endif()

add_executable(p0_probe
    src/main.cpp
    src/capture.cpp
    src/ofd_writer.cpp
)

target_include_directories(p0_probe PRIVATE
    "${PDF2OFD_MUPDF_ROOT}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_compile_definitions(p0_probe PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
target_compile_options(p0_probe PRIVATE /utf-8 /W3 /EHsc)
target_link_libraries(p0_probe PRIVATE
    "${MUPDF_LIB_DIR}/libmupdf.lib"
    "${MUPDF_LIB_DIR}/libthirdparty.lib"
    advapi32
)
