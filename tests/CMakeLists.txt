add_executable(ofdium_test_unit test_unit.cpp)
target_sources(ofdium_test_unit PRIVATE "${CMAKE_SOURCE_DIR}/src/model.cpp" "${CMAKE_SOURCE_DIR}/src/ofd_writer.cpp"
                                    "${CMAKE_SOURCE_DIR}/src/report.cpp" "${CMAKE_SOURCE_DIR}/src/platform.cpp")
target_include_directories(ofdium_test_unit PRIVATE "${CMAKE_SOURCE_DIR}/include" "${CMAKE_SOURCE_DIR}/src")
target_compile_definitions(ofdium_test_unit PRIVATE NOMINMAX)
target_compile_options(ofdium_test_unit PRIVATE /W4 /WX /EHsc /permissive- /utf-8)
target_link_libraries(ofdium_test_unit PRIVATE ofdium_zlib)
add_test(NAME ofdium.unit COMMAND ofdium_test_unit)

add_executable(ofdium_test_abi test_abi.cpp)
target_include_directories(ofdium_test_abi PRIVATE "${CMAKE_SOURCE_DIR}/include")
target_compile_definitions(ofdium_test_abi PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS
    OFDIUM_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_compile_options(ofdium_test_abi PRIVATE /W4 /WX /EHsc /permissive- /utf-8)
target_link_libraries(ofdium_test_abi PRIVATE OFDium version)
add_test(NAME ofdium.abi COMMAND ofdium_test_abi WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")

add_executable(ofdium_test_robustness test_robustness.cpp)
target_include_directories(ofdium_test_robustness PRIVATE "${CMAKE_SOURCE_DIR}/include")
target_compile_definitions(ofdium_test_robustness PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS
    OFDIUM_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_compile_options(ofdium_test_robustness PRIVATE /W4 /WX /EHsc /permissive- /utf-8)
target_link_libraries(ofdium_test_robustness PRIVATE OFDium)
add_test(NAME ofdium.robustness COMMAND ofdium_test_robustness WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")

add_executable(ofdium_test_c_consumer c_consumer.c)
target_include_directories(ofdium_test_c_consumer PRIVATE "${CMAKE_SOURCE_DIR}/include")
target_compile_definitions(ofdium_test_c_consumer PRIVATE _CRT_SECURE_NO_WARNINGS
    OFDIUM_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_compile_options(ofdium_test_c_consumer PRIVATE /W4 /WX /utf-8)
target_link_libraries(ofdium_test_c_consumer PRIVATE OFDium)
add_test(NAME ofdium.c_consumer COMMAND ofdium_test_c_consumer WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")

# 缺依赖 fail closed（D-55）：登记必然失败且写明缺失项的测试，不能静默省略。
function(ofdium_register_missing_dep test_name missing_detail)
    add_test(NAME ${test_name}
        COMMAND "${CMAKE_COMMAND}" -E echo "DEPENDENCY MISSING: ${missing_detail}")
    set_tests_properties(${test_name} PROPERTIES FAIL_REGULAR_EXPRESSION "DEPENDENCY MISSING:")
endfunction()

# 仓库内 18 个 XSD 直接校验（Python + lxml 为必需依赖；缺任一即失败）。
find_program(OFDIUM_PYTHON NAMES python python3)
if(OFDIUM_PYTHON)
    execute_process(COMMAND "${OFDIUM_PYTHON}" -c "import lxml.etree" RESULT_VARIABLE OFDIUM_LXML_RC OUTPUT_QUIET ERROR_QUIET)
else()
    set(OFDIUM_LXML_RC 1)
endif()
if(OFDIUM_PYTHON AND OFDIUM_LXML_RC EQUAL 0)
    add_test(NAME ofdium.xsd
        COMMAND "${OFDIUM_PYTHON}" -B "${CMAKE_CURRENT_SOURCE_DIR}/test_xsd.py"
                "$<TARGET_FILE:ofdium-cli>" "${CMAKE_SOURCE_DIR}"
                "${CMAKE_CURRENT_BINARY_DIR}/ofdium_xsd_tmp")
else()
    set(_ofdium_missing_xsd "Python interpreter with lxml module not found (OFDIUM_PYTHON=${OFDIUM_PYTHON})")
    ofdium_register_missing_dep(ofdium.xsd "${_ofdium_missing_xsd}")
endif()

# 故障注入测试：独立编译 src 源副本（含 ABI 层），仅本目标启用故障点。
add_executable(ofdium_test_faults
    test_faults.cpp
    "${CMAKE_SOURCE_DIR}/src/abi.cpp"
    "${CMAKE_SOURCE_DIR}/src/model.cpp"
    "${CMAKE_SOURCE_DIR}/src/platform.cpp"
    "${CMAKE_SOURCE_DIR}/src/engine.cpp"
    "${CMAKE_SOURCE_DIR}/src/capture.cpp"
    "${CMAKE_SOURCE_DIR}/src/ofd_writer.cpp"
    "${CMAKE_SOURCE_DIR}/src/report.cpp"
    "${CMAKE_SOURCE_DIR}/src/pipeline.cpp"
)
target_include_directories(ofdium_test_faults PRIVATE "${CMAKE_SOURCE_DIR}/include" "${CMAKE_SOURCE_DIR}/src")
target_include_directories(ofdium_test_faults SYSTEM PRIVATE "${OFDIUM_MUPDF_ROOT}/include")
target_compile_definitions(ofdium_test_faults PRIVATE
    OFDIUM_ENABLE_FAULT_INJECTION=1
    OFDIUM_BUILD_DLL
    NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS
    OFDIUM_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data"
    OFDIUM_TEST_WORK_DIR="${CMAKE_CURRENT_BINARY_DIR}/fault_work"
)
target_compile_options(ofdium_test_faults PRIVATE /W4 /WX /EHsc /permissive- /utf-8 /wd4611)
target_link_libraries(ofdium_test_faults PRIVATE
    ofdium_zlib
    "${OFDIUM_MUPDF_LIB_DIR}/libmupdf.lib"
    "${OFDIUM_MUPDF_LIB_DIR}/libthirdparty.lib"
    advapi32
)
add_test(NAME ofdium.faults COMMAND ofdium_test_faults WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
ofdium_copy_asan_runtime(ofdium_test_faults)

# 引擎与捕获安全测试：独立 main，链接生产核心库。
foreach(_safety IN ITEMS engine_safety capture_safety)
    add_executable(ofdium_test_${_safety} test_${_safety}.cpp)
    target_include_directories(ofdium_test_${_safety} PRIVATE
        "${CMAKE_SOURCE_DIR}/include" "${CMAKE_SOURCE_DIR}/src")
    target_include_directories(ofdium_test_${_safety} SYSTEM PRIVATE "${OFDIUM_MUPDF_ROOT}/include")
    target_compile_definitions(ofdium_test_${_safety} PRIVATE
        NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS
        OFDIUM_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
    target_compile_options(ofdium_test_${_safety} PRIVATE /W4 /WX /EHsc /permissive- /utf-8 /wd4611)
    target_link_libraries(ofdium_test_${_safety} PRIVATE ofdium_core)
    add_test(NAME ofdium.${_safety} COMMAND ofdium_test_${_safety}
             WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
    ofdium_copy_asan_runtime(ofdium_test_${_safety})
endforeach()

# 内存测试：链接生产 DLL 与 psapi；默认短测，长测由用户显式运行 ofdium_test_memory.exe --full。
add_executable(ofdium_test_memory test_memory.cpp)
target_include_directories(ofdium_test_memory PRIVATE "${CMAKE_SOURCE_DIR}/include")
target_compile_definitions(ofdium_test_memory PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS
    OFDIUM_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_compile_options(ofdium_test_memory PRIVATE /W4 /WX /EHsc /permissive- /utf-8)
target_link_libraries(ofdium_test_memory PRIVATE OFDium psapi)
add_test(NAME ofdium.memory COMMAND ofdium_test_memory WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
ofdium_copy_asan_runtime(ofdium_test_memory)

# P1 黑盒契约回归：通过真实 DLL（ctypes）与 CLI 校验报告/结构/失败/取消/回退与自有特征样本。
# 仅依赖 Python 标准库；工作目录放在当前构建目录下的独立子目录，不改动仓库其他位置。
if(OFDIUM_PYTHON)
    add_test(NAME ofdium.p1_contract
        COMMAND "${OFDIUM_PYTHON}" -B "${CMAKE_CURRENT_SOURCE_DIR}/test_p1_contract.py"
                --dll "$<TARGET_FILE:OFDium>"
                --cli "$<TARGET_FILE:ofdium-cli>"
                --data-dir "${CMAKE_CURRENT_SOURCE_DIR}/data"
                --work-dir "${CMAKE_CURRENT_BINARY_DIR}/ofdium_p1_contract_tmp")
else()
    ofdium_register_missing_dep(ofdium.p1_contract "Python interpreter not found (OFDIUM_PYTHON)")
endif()

# P2 CLI 严格参数解析黑盒回归（其他责任方提供 tests/test_p2_cli.py，使用 Python -B 禁止写缓存）。
if(OFDIUM_PYTHON)
    add_test(NAME ofdium.p2_cli
        COMMAND "${OFDIUM_PYTHON}" -B "${CMAKE_CURRENT_SOURCE_DIR}/test_p2_cli.py"
                --cli "$<TARGET_FILE:ofdium-cli>"
                --data-dir "${CMAKE_CURRENT_SOURCE_DIR}/data"
                --work-dir "${CMAKE_CURRENT_BINARY_DIR}/p2_cli")
else()
    ofdium_register_missing_dep(ofdium.p2_cli "Python interpreter not found (OFDIUM_PYTHON)")
endif()

# 视觉度量门禁自测：Python -B 禁止写入 __pycache__。
# 缺历史基线/Java/外部渲染器等依赖时 unittest 会 skip：普通本地构建标记为 CTest Skipped（不算通过）；
# 完整验收设置 OFDIUM_REQUIRE_FULL_DEPS=ON 或环境变量 OFDIUM_REQUIRE_FULL_DEPS=1 时，出现 skip 即失败。
if(OFDIUM_PYTHON)
    add_test(NAME ofdium.metrics_gate
        COMMAND "${OFDIUM_PYTHON}" -B "${CMAKE_CURRENT_SOURCE_DIR}/test_metrics_gate.py")
    set(_ofdium_metrics_skip_pattern "skipped '[^']*'|OK \\(skipped=[1-9][0-9]*\\)")
    if(OFDIUM_FULL_DEPS_STRICT)
        set_tests_properties(ofdium.metrics_gate PROPERTIES FAIL_REGULAR_EXPRESSION "${_ofdium_metrics_skip_pattern}")
    else()
        set_tests_properties(ofdium.metrics_gate PROPERTIES SKIP_REGULAR_EXPRESSION "${_ofdium_metrics_skip_pattern}")
    endif()
else()
    ofdium_register_missing_dep(ofdium.metrics_gate "Python interpreter not found (OFDIUM_PYTHON)")
endif()

# 部署打包一致性：仅在非 ASan 的 Release 系 /MD 配置注册并执行（Debug /MDd 不适用交付包）。
# Release 缺 Python 时同样登记缺依赖失败占位，不能静默缺少部署验收。
if(NOT OFDIUM_ENABLE_ASAN)
    if(OFDIUM_PYTHON)
        add_test(NAME ofdium.deploy
            CONFIGURATIONS Release RelWithDebInfo MinSizeRel
            COMMAND "${OFDIUM_PYTHON}" -B "${CMAKE_CURRENT_SOURCE_DIR}/test_deploy.py"
                    --root "${CMAKE_SOURCE_DIR}"
                    --build-dir "${CMAKE_BINARY_DIR}"
                    --config "$<CONFIG>"
                    --work-dir "${CMAKE_CURRENT_BINARY_DIR}/ofdium_deploy_tmp")
    else()
        add_test(NAME ofdium.deploy
            CONFIGURATIONS Release RelWithDebInfo MinSizeRel
            COMMAND "${CMAKE_COMMAND}" -E echo "DEPENDENCY MISSING: Python interpreter not found (OFDIUM_PYTHON)")
        set_tests_properties(ofdium.deploy PROPERTIES FAIL_REGULAR_EXPRESSION "DEPENDENCY MISSING:")
    endif()
endif()
