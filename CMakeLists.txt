cmake_minimum_required(VERSION 3.28)

# D-55：公开头文件的三个数值宏是唯一版本来源，工程版本、版本字符串与 RC 资源在配置阶段联动校验。
set(OFDIUM_PUBLIC_HEADER "${CMAKE_CURRENT_SOURCE_DIR}/include/ofdium/ofdium.h")
file(READ "${OFDIUM_PUBLIC_HEADER}" _ofdium_header_text)
foreach(_ofdium_part IN ITEMS MAJOR MINOR PATCH)
    string(REGEX MATCH "#define[ \t]+OFDIUM_VERSION_${_ofdium_part}[ \t]+([0-9]+)u?" _ofdium_match "${_ofdium_header_text}")
    if(NOT _ofdium_match)
        message(FATAL_ERROR "OFDIUM_VERSION_${_ofdium_part} macro not found in ${OFDIUM_PUBLIC_HEADER}")
    endif()
    string(REGEX REPLACE "^.*[ \t]+([0-9]+)u?$" "\\1" OFDIUM_VERSION_${_ofdium_part} "${_ofdium_match}")
endforeach()
set(OFDIUM_VERSION "${OFDIUM_VERSION_MAJOR}.${OFDIUM_VERSION_MINOR}.${OFDIUM_VERSION_PATCH}")
string(REGEX MATCH "#define[ \t]+OFDIUM_VERSION_STRING[ \t]+\"([^\"]*)\"" _ofdium_string_match "${_ofdium_header_text}")
if(NOT _ofdium_string_match)
    message(FATAL_ERROR "OFDIUM_VERSION_STRING macro not found in ${OFDIUM_PUBLIC_HEADER}")
endif()
string(REGEX REPLACE "^.*\"([^\"]*)\"$" "\\1" OFDIUM_VERSION_STRING "${_ofdium_string_match}")
if(NOT OFDIUM_VERSION_STRING STREQUAL OFDIUM_VERSION)
    message(FATAL_ERROR "OFDIUM_VERSION_STRING (${OFDIUM_VERSION_STRING}) must equal numeric macros (${OFDIUM_VERSION})")
endif()

# 版本资源（src/ofdium.rc）必须与公开头一致，避免 DLL 文件属性与 ABI 版本字符串漂移。
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/src/ofdium.rc" _ofdium_rc_text)
set(_ofdium_rc_comma "${OFDIUM_VERSION_MAJOR},${OFDIUM_VERSION_MINOR},${OFDIUM_VERSION_PATCH},0")
set(_ofdium_rc_quad "${OFDIUM_VERSION}.0")
if(NOT _ofdium_rc_text MATCHES "FILEVERSION[ \t]+${_ofdium_rc_comma}"
   OR NOT _ofdium_rc_text MATCHES "PRODUCTVERSION[ \t]+${_ofdium_rc_comma}"
   OR NOT _ofdium_rc_text MATCHES "VALUE[ \t]+\"FileVersion\",[ \t]+\"${_ofdium_rc_quad}\""
   OR NOT _ofdium_rc_text MATCHES "VALUE[ \t]+\"ProductVersion\",[ \t]+\"${_ofdium_rc_quad}\"")
    message(FATAL_ERROR "src/ofdium.rc version resource must match ${OFDIUM_PUBLIC_HEADER} (${_ofdium_rc_quad})")
endif()

project(OFDium VERSION ${OFDIUM_VERSION} LANGUAGES C CXX)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${OFDIUM_PUBLIC_HEADER}" "${CMAKE_CURRENT_SOURCE_DIR}/src/ofdium.rc")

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
# D-55：完整验收模式下，依赖不全导致的跳过要失败而不是标绿。
option(OFDIUM_REQUIRE_FULL_DEPS "Require optional verification dependencies so CTest skips fail (D-55)" OFF)
set(OFDIUM_FULL_DEPS_STRICT ${OFDIUM_REQUIRE_FULL_DEPS})
if(DEFINED ENV{OFDIUM_REQUIRE_FULL_DEPS} AND "$ENV{OFDIUM_REQUIRE_FULL_DEPS}" MATCHES "^(1|ON|TRUE|true|YES|yes)$")
    set(OFDIUM_FULL_DEPS_STRICT ON)
endif()
option(OFDIUM_ENABLE_ASAN "Build with MSVC AddressSanitizer (Release /MD; runtime DLL copied next to binaries)" OFF)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# MSVC AddressSanitizer：要求 /MD 动态运行库（上面已设置），保持 /W4 /WX。
if(OFDIUM_ENABLE_ASAN)
    if(NOT MSVC)
        message(FATAL_ERROR "OFDIUM_ENABLE_ASAN requires MSVC")
    endif()
    add_compile_options(/fsanitize=address)
    # 预编译 MuPDF 静态库未启用 ASan 的 STL 字符串/容器注解；仅关闭这两类注解以消除 LNK2038，
    # 保留地址插桩，不改变 STL 容器的逻辑与边界语义。
    add_compile_definitions(_DISABLE_STRING_ANNOTATION _DISABLE_VECTOR_ANNOTATION)
    # link.exe 不识别 /fsanitize=address；由编译选项生成 ASan 库引用，链接阶段用 /INFERASANLIBS。
    add_link_options(/INFERASANLIBS /INCREMENTAL:NO)
    add_compile_options($<$<CONFIG:Release>:/Zi>)
    add_link_options($<$<CONFIG:Release>:/DEBUG>)
endif()

# ASan 运行库随目标输出目录复制，使 ctest 与直接运行都无需额外 PATH。
if(OFDIUM_ENABLE_ASAN AND MSVC)
    get_filename_component(_ofdium_msvc_bin_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
    set(_ofdium_asan_release_dll "${_ofdium_msvc_bin_dir}/clang_rt.asan_dynamic-x86_64.dll")
    set(_ofdium_asan_debug_dll "${_ofdium_msvc_bin_dir}/clang_rt.asan_dbg_dynamic-x86_64.dll")
    if(NOT EXISTS "${_ofdium_asan_release_dll}" AND NOT EXISTS "${_ofdium_asan_debug_dll}")
        message(FATAL_ERROR "MSVC ASan runtime DLL not found in ${_ofdium_msvc_bin_dir}")
    endif()
    # 所有目标共享一个复制步骤，避免多目标并行 POST_BUILD 写同一 DLL 的竞争。
    if(NOT EXISTS "${_ofdium_asan_debug_dll}")
        set(_ofdium_asan_debug_dll "${_ofdium_asan_release_dll}")
    endif()
    add_custom_target(ofdium_asan_runtime
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/$<CONFIG>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<$<CONFIG:Debug>:${_ofdium_asan_debug_dll}>$<$<NOT:$<CONFIG:Debug>>:${_ofdium_asan_release_dll}>"
                "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/$<CONFIG>/"
        VERBATIM)
    function(ofdium_copy_asan_runtime target)
        add_dependencies(${target} ofdium_asan_runtime)
    endfunction()
else()
    function(ofdium_copy_asan_runtime target)
    endfunction()
endif()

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
ofdium_copy_asan_runtime(OFDium)

# 调试 CLI（不进入 DLL 运行时）。
add_executable(ofdium-cli tools/ofdium_cli.cpp)
target_include_directories(ofdium-cli PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_definitions(ofdium-cli PRIVATE NOMINMAX)
target_compile_options(ofdium-cli PRIVATE /W4 /WX /EHsc /permissive- /utf-8)
target_link_libraries(ofdium-cli PRIVATE OFDium)
ofdium_copy_asan_runtime(ofdium-cli)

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

