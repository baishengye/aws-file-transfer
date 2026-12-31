cmake_minimum_required(VERSION 3.16)
project(harmony_crt LANGUAGES C CXX ASM)
option(FT_BUILD_PROBE "Build diagnostic-only code" OFF)
if(NOT CMAKE_SYSTEM_NAME STREQUAL "OHOS" OR NOT OHOS_ARCH STREQUAL "arm64-v8a")
    message(FATAL_ERROR "Only HarmonyOS arm64 is enabled")
endif()
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(AWSLC_PREBUILT ON CACHE BOOL "" FORCE)
set(S2N_ENFORCE_PROPER_LIBCRYPTO_FEATURE_PROBE ON CACHE BOOL "" FORCE)
set(IN_SOURCE_BUILD ON CACHE BOOL "" FORCE)
list(APPEND CMAKE_MODULE_PATH "${DEPS}/aws-c-common/cmake")
foreach(lib s2n aws-c-common aws-c-cal aws-c-io aws-c-compression aws-c-http
        aws-c-sdkutils aws-c-auth aws-checksums aws-c-s3)
    add_subdirectory("${DEPS}/${lib}" "${lib}" EXCLUDE_FROM_ALL)
endforeach()
get_filename_component(ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)
set(client "${ROOT}/src/adapters/aws_crt/request_client.cpp")
include("${ROOT}/third_party/aws-crt/limit.cmake")

function(ft_add_s3 target)
    set(native "${ROOT}/platforms/harmony/native")
    add_library(${target} SHARED "${native}/s3_napi.cpp" "${ROOT}/src/api/file_transfer_s3.cpp"
                "${ROOT}/src/adapters/aws_crt/object_request.cpp" "${client}"
                "${ROOT}/src/api/file_transfer_multipart.cpp" "${ROOT}/src/runtime/multipart.cpp"
                "${ROOT}/src/adapters/aws_crt/multipart.cpp" "${ROOT}/src/adapters/aws_crt/multipart_xml.cpp"
                "${ROOT}/src/adapters/aws_crt/file_identity.cpp")
    target_include_directories(${target} PRIVATE "${ROOT}/src" "${ROOT}/include")
    target_compile_features(${target} PRIVATE cxx_std_17)
    target_compile_definitions(${target} PRIVATE FT_S3_RESPONSE_LIMIT=${response_bytes} FT_S3_OWNS_CAL=1)
    target_compile_options(${target} PRIVATE -fexceptions -Wno-unused-command-line-argument)
    # 任务存储只通过公开 C 接口共享，SQLite 仍仅编译在 libftcore.so 中。
    target_link_directories(${target} PRIVATE "${ROOT}/.work/ohos-core")
    target_link_libraries(${target} PRIVATE ftcore aws-c-s3 libace_napi.z.so)
    target_link_options(${target} PRIVATE -static-libstdc++ -Wl,--no-undefined -Wl,--exclude-libs,ALL
                        "-Wl,--version-script=${native}/s3_exports.map")
    set_target_properties(${target} PROPERTIES OUTPUT_NAME fts3
        SKIP_BUILD_RPATH ON
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/${target}"
        CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
    set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${native}/s3_exports.map")
endfunction()
# SDK 与诊断包使用互斥的构建目标。额外的回环 HTTP 支持仅编译进测试产物。
if(FT_BUILD_PROBE)
    ft_add_s3(fts3_test)
    target_compile_definitions(fts3_test PRIVATE FT_PROBE_LOOPBACK=1)
    add_subdirectory("${ROOT}/probes/harmony/crt" crtprobe)
else()
    ft_add_s3(fts3_sdk)
endif()
