cmake_minimum_required(VERSION 3.22)
project(awsft_android LANGUAGES C CXX ASM)
if(NOT ANDROID OR NOT ANDROID_ABI MATCHES "^(arm64-v8a|armeabi-v7a)$" OR NOT ANDROID_PLATFORM STREQUAL "android-28")
    message(FATAL_ERROR "Android arm64-v8a or armeabi-v7a API 28 required")
endif()
get_filename_component(ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../.." ABSOLUTE)
# 同步、构建均从 Gradle 传入的 NDK 解析 SDK 目录，避免依赖终端环境或本地绝对路径。
set(work "${ROOT}/.work/android")
# 构建缓存中包含绝对路径和目标机器码，两个 ABI 及移动后的目录不能复用。
string(SHA256 location "${ROOT}|${ANDROID_NDK}")
string(SUBSTRING "${location}" 0 16 location)
set(native "${work}/native/${location}/${ANDROID_ABI}")
get_filename_component(sdk "${ANDROID_NDK}/../.." ABSOLUTE)
file(MAKE_DIRECTORY "${native}")
function(prepare_android_deps)
    file(LOCK "${work}/prepare.lock" GUARD FUNCTION TIMEOUT 1200)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env
        "ANDROID_SDK_ROOT=${sdk}" "ANDROID_NDK_HOME=${ANDROID_NDK}"
        bash "${ROOT}/scripts/prepare-android-native.sh" "${ANDROID_ABI}" "${location}"
        WORKING_DIRECTORY "${ROOT}" RESULT_VARIABLE prepared
        OUTPUT_FILE "${native}/prepare.log")
    if(NOT prepared EQUAL 0)
        message(FATAL_ERROR "Android dependency preparation failed, see ${native}/prepare.log")
    endif()
endfunction()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${ROOT}/scripts/prepare-android-native.sh" "${ROOT}/third_party/aws-crt/sources.lock"
    "${ROOT}/third_party/aws-crt/archive.sha256")
prepare_android_deps()
set(DEPS "${work}/deps")
set(crypto_DIR "${native}/prefix/lib/crypto/cmake")
set(CMAKE_FIND_PACKAGE_PREFER_CONFIG ON)
set(SQLITE_DIR "${ROOT}/.work/sqlite/sqlite-amalgamation-3500400")
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(AWSLC_PREBUILT ON CACHE BOOL "" FORCE)
set(S2N_ENFORCE_PROPER_LIBCRYPTO_FEATURE_PROBE ON CACHE BOOL "" FORCE)
set(IN_SOURCE_BUILD ON CACHE BOOL "" FORCE)
# ARMv7 上默认 off_t 为 32 位。NDK API 28 的大文件接口支持按 64 位偏移读写。
add_compile_definitions(_FILE_OFFSET_BITS=64)
add_compile_options("-ffile-prefix-map=${ROOT}=aws-file-transfer")
list(APPEND CMAKE_MODULE_PATH "${DEPS}/aws-c-common/cmake")
foreach(lib s2n aws-c-common aws-c-cal aws-c-io aws-c-compression aws-c-http
        aws-c-sdkutils aws-c-auth aws-checksums aws-c-s3)
    add_subdirectory("${DEPS}/${lib}" "${lib}" EXCLUDE_FROM_ALL)
endforeach()
include("${ROOT}/third_party/aws-crt/limit.cmake")

# 同一私有库承载 JNI、任务库和数据传输，链接时只公开本项目的 JNI 符号。
add_library(private_sqlite STATIC "${SQLITE_DIR}/sqlite3.c")
target_compile_definitions(private_sqlite PRIVATE SQLITE_OMIT_LOAD_EXTENSION SQLITE_THREADSAFE=1)
function(add_transfer target)
    add_library(${target} SHARED transfer_jni.cpp scheduler_jni.cpp store_jni.cpp
        "${ROOT}/src/api/file_transfer.cpp" "${ROOT}/src/adapters/sqlite/task_store.cpp"
        "${ROOT}/src/api/file_transfer_s3.cpp" "${ROOT}/src/api/file_transfer_multipart.cpp"
        "${ROOT}/src/runtime/multipart.cpp" "${ROOT}/src/adapters/aws_crt/request_client.cpp"
        "${ROOT}/src/adapters/aws_crt/object_request.cpp" "${ROOT}/src/adapters/aws_crt/multipart.cpp"
        "${ROOT}/src/adapters/aws_crt/multipart_xml.cpp" "${ROOT}/src/adapters/aws_crt/file_identity.cpp")
    target_include_directories(${target} PRIVATE "${ROOT}/include" "${ROOT}/src" "${SQLITE_DIR}")
    target_compile_features(${target} PRIVATE cxx_std_17)
    target_compile_definitions(${target} PRIVATE FT_S3_RESPONSE_LIMIT=${response_bytes} FT_S3_OWNS_CAL=1)
    target_compile_options(${target} PRIVATE -fexceptions)
    target_link_libraries(${target} PRIVATE private_sqlite aws-c-s3 android log dl)
    set(script "${CMAKE_CURRENT_SOURCE_DIR}/exports.map")
    target_link_options(${target} PRIVATE -Wl,--no-undefined -Wl,--exclude-libs,ALL "-Wl,--version-script=${script}")
    set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${script}")
    set_target_properties(${target} PROPERTIES OUTPUT_NAME awsft CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/${target}")
endfunction()
add_transfer(awsft)
option(FT_ANDROID_PROBE "Also compile the diagnostic application transport" OFF)
if(FT_ANDROID_PROBE)
    target_include_directories(awsft PRIVATE "${ROOT}/probes" "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_definitions(awsft PRIVATE FT_PROBE_LOOPBACK=1 FT_PLAY_DIAGNOSTIC=1)
    target_sources(awsft PRIVATE "${ROOT}/examples/android-probe/app/src/debug/cpp/fixture_jni.cpp")
endif()
