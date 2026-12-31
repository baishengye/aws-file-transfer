cmake_minimum_required(VERSION 3.22)
project(AWSFTIOS LANGUAGES C CXX OBJCXX ASM)
if(NOT IOS OR NOT CMAKE_OSX_ARCHITECTURES STREQUAL "arm64")
    message(FATAL_ERROR "iOS arm64 required")
endif()
get_filename_component(ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
# 把工作目录映射到稳定的相对路径，避免随包暴露开发机路径。
add_compile_options("-ffile-prefix-map=${ROOT}=aws-file-transfer")
set(DEPS "${ROOT}/.work/ios/deps")
set(SQLITE_DIR "${ROOT}/.work/sqlite/sqlite-amalgamation-3500400")
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(IN_SOURCE_BUILD ON CACHE BOOL "" FORCE)
set(AWS_USE_SECITEM ON CACHE BOOL "" FORCE)
set(USE_S2N OFF CACHE BOOL "" FORCE)
# 部分 Xcode 工具链没有提供 CRT 引用的 __aarch64_ldadd8_* 外部实现。
# 设备切片在调用点生成 arm64 原子指令，保留原本的内存顺序。
if(CMAKE_OSX_SYSROOT MATCHES "[iI][pP]honeOS")
    set(HAS_MOUTLINE_ATOMICS OFF CACHE BOOL "" FORCE)
    add_compile_options(-mno-outline-atomics)
endif()
list(APPEND CMAKE_MODULE_PATH "${DEPS}/aws-c-common/cmake")
foreach(lib aws-c-common aws-c-cal aws-c-io aws-c-compression aws-c-http
        aws-c-sdkutils aws-c-auth aws-checksums aws-c-s3)
    add_subdirectory("${DEPS}/${lib}" "${lib}" EXCLUDE_FROM_ALL)
endforeach()
include("${ROOT}/third_party/aws-crt/limit.cmake")

# 每个平台只构建一份私有 SQLite，不向宿主暴露 sqlite3_* 或 AWS CRT 符号。
add_library(private_sqlite STATIC "${SQLITE_DIR}/sqlite3.c")
target_compile_definitions(private_sqlite PRIVATE SQLITE_OMIT_LOAD_EXTENSION SQLITE_THREADSAFE=1)
function(add_framework target probe)
    add_library(${target} SHARED AWSFTTransfer.mm
        "${ROOT}/src/api/file_transfer.cpp" "${ROOT}/src/adapters/sqlite/task_store.cpp"
        "${ROOT}/src/api/file_transfer_s3.cpp" "${ROOT}/src/api/file_transfer_multipart.cpp"
        "${ROOT}/src/runtime/multipart.cpp" "${ROOT}/src/adapters/aws_crt/request_client.cpp"
        "${ROOT}/src/adapters/aws_crt/object_request.cpp" "${ROOT}/src/adapters/aws_crt/multipart.cpp"
        "${ROOT}/src/adapters/aws_crt/multipart_xml.cpp" "${ROOT}/src/adapters/aws_crt/file_identity.cpp")
    target_include_directories(${target} PRIVATE "${ROOT}/include" "${ROOT}/src" "${SQLITE_DIR}")
    target_compile_definitions(${target} PRIVATE FT_S3_RESPONSE_LIMIT=${response_bytes} FT_S3_OWNS_CAL=1 FT_IOS_SYSTEM_TRUST=1)
    target_compile_options(${target} PRIVATE "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
    target_link_libraries(${target} PRIVATE private_sqlite aws-c-s3 "-framework Foundation" "-framework Network" "-framework Security")
    target_link_options(${target} PRIVATE "-Wl,-dead_strip" "-Wl,-exported_symbol,_ft_*"
        "-Wl,-exported_symbol,_OBJC_CLASS_*_AWSFT*" "-Wl,-exported_symbol,_OBJC_METACLASS_*_AWSFT*")
    set_target_properties(${target} PROPERTIES CXX_STANDARD 17 OBJCXX_STANDARD 17
        OUTPUT_NAME AWSFT PREFIX "" SUFFIX "" INSTALL_NAME_DIR "@rpath/AWSFT.framework"
        BUILD_WITH_INSTALL_NAME_DIR ON LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/${target}")
    if(probe)
        target_compile_definitions(${target} PRIVATE FT_PLAY_DIAGNOSTIC=1)
        target_include_directories(${target} PRIVATE "${ROOT}/probes")
        target_sources(${target} PRIVATE "${ROOT}/examples/ios-probe/AWSFTFixture.mm")
    endif()
endfunction()
add_framework(sdk FALSE)
if(CMAKE_OSX_SYSROOT MATCHES "[Ss]imulator")
    add_framework(probe TRUE)
endif()
