#pragma once
#include <string>

// 仅由独立诊断 HAP 链接。运行器使用同一轮次标识跨进程执行各阶段。
std::string runS3Verification(const std::string& directory, const std::string& run, const std::string& stage);

// 临时凭证仅由回环测试服务签发，禁止写入日志。
// 两个文件描述符在成功交给 ArkTS 前由此对象负责关闭。
struct SmallFixture {
    std::string id, secret, token, expiration;
    int source = -1, destination = -1;
    SmallFixture() = default;
    SmallFixture(const SmallFixture&) = delete;
    SmallFixture& operator=(const SmallFixture&) = delete;
    ~SmallFixture();
};
bool prepareTransferFixture(const std::string& directory, const std::string& run,
                            SmallFixture& fixture, bool multipart) noexcept;

// 手动传输仅从本机测试服务获取临时授权，文件始终由选择器或示例页提供。
bool requestTestGrant(SmallFixture& out) noexcept;
// 仅删除指定随机轮次的 data 对象，确认不可再读取后才返回成功。
bool deleteManualObject(const std::string& run) noexcept;
