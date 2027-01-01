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
target_link_libraries(ofdium_test_abi PRIVATE OFDium)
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

# 仓库内 18 个 XSD 直接校验（Python + lxml；选择 PATH 上具备 lxml 的解释器）。
find_program(OFDIUM_PYTHON NAMES python python3)
if(OFDIUM_PYTHON)
    execute_process(COMMAND "${OFDIUM_PYTHON}" -c "import lxml" RESULT_VARIABLE OFDIUM_LXML_RC OUTPUT_QUIET ERROR_QUIET)
    if(OFDIUM_LXML_RC EQUAL 0)
        add_test(NAME ofdium.xsd
            COMMAND "${OFDIUM_PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/test_xsd.py"
                    "$<TARGET_FILE:ofdium-cli>" "${CMAKE_SOURCE_DIR}"
                    "${CMAKE_CURRENT_BINARY_DIR}/ofdium_xsd_tmp")
    else()
        message(WARNING "Python at ${OFDIUM_PYTHON} cannot import lxml; register ofdium.xsd skipped")
    endif()
endif()
