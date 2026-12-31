# 仅诊断 HAP 需要申请测试凭证并执行匿名健康检查。
add_library(crtprobe SHARED link.c transport.cpp "${client}" "${ROOT}/src/adapters/aws_crt/file_identity.cpp")
target_include_directories(crtprobe PRIVATE "${ROOT}/src" "${ROOT}/include")
target_compile_definitions(crtprobe PRIVATE FT_PROBE_LOOPBACK=1 FT_S3_RESPONSE_LIMIT=${response_bytes})
target_compile_features(crtprobe PRIVATE cxx_std_17)
target_link_libraries(crtprobe PRIVATE aws-c-s3 libhilog_ndk.z.so)
target_link_options(crtprobe PRIVATE -Wl,--no-undefined -Wl,--exclude-libs,ALL)
target_compile_options(crtprobe PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fexceptions;-Wno-unused-command-line-argument>)
