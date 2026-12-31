#pragma once

// 只供诊断应用使用。正式 HAR / AAR / XCFramework 不包含 Play 端点、演示账号和建桶权限。
#ifndef FT_PLAY_DIAGNOSTIC
#error MinIO Play is only available in the diagnostic applications
#endif
#include "adapters/aws_crt/request_client.h"
#include <array>
#include <stdexcept>
#include <string>

namespace probe::play {
using Grant = std::array<std::string, 4>;
using Client = ft::crt::RequestClient;
constexpr char endpoint[] = "https://play.min.io";
constexpr char region[] = "us-east-1";

// 固定公开测试站，不能将演示账号用于自定义服务。只允许本轮 128 位随机标识。
inline bool validRun(const std::string& run) {
    return run.size() == 32 && run.find_first_not_of("0123456789abcdef") == std::string::npos;
}

inline std::string field(const std::string& xml, const std::string& name) {
    const auto tag = "<" + name + ">";
    const auto start = xml.find(tag);
    if (start == std::string::npos || xml.find(tag, start + tag.size()) != std::string::npos)
        throw std::runtime_error("invalid grant");
    const auto offset = start + tag.size();
    const auto end = xml.find("</" + name + ">", offset);
    if (end == std::string::npos || end == offset) throw std::runtime_error("invalid grant");
    return xml.substr(offset, end - offset);
}

inline Grant authorize(const std::string& ca, const std::string& run, bool create) {
    if (!validRun(run) || ca.empty() || ca.front() != '/') throw std::runtime_error("invalid target");
    // MinIO 官方文档公开的共享演示账号，只用于向 Play 申请 15 分钟的 STS。
    // https://docs.min.io/aistor/developers/sdk/javascript/
    Client issuer(endpoint, region, ca.c_str(), "Q3AM3UQ867SPQQA43P2F",
                  "zuf+tfteSlswRu7BJ86wekitnifILbZam1KYY3TG", "");
    const auto reply = issuer.request("AssumeRole", "POST", "/",
        "Action=AssumeRole&Version=2011-06-15&DurationSeconds=900", {}, {}, false, true);
    if (reply.error || reply.status != 200 || reply.body.size() > 128 * 1024)
        throw std::runtime_error("grant failed");
    const auto node = field(reply.body, "Credentials");
    Grant auth{field(node, "AccessKeyId"), field(node, "SecretAccessKey"),
               field(node, "SessionToken"), field(node, "Expiration")};
    // 仅将经过检查的 ASCII 字段交给 N-API/JNI，禁止传递 XML、原始错误和控制字符。
    for (const auto& value : auth)
        for (unsigned char c : value)
            if (c < 33 || c > 126 || c == '<' || c == '>') throw std::runtime_error("invalid grant");
    if (create) {
        Client session(endpoint, region, ca.c_str(), auth[0].c_str(), auth[1].c_str(), auth[2].c_str());
        const auto created = session.request("CreateBucket", "PUT", "/ft-" + run);
        if (created.error || created.status != 200) throw std::runtime_error("create bucket failed");
    }
    return auth;
}

// 不列举公共桶。只允许删除本轮对象并尝试删除已空的同一桶，无其他删除或清空操作。
inline bool cleanup(const std::string& ca, const std::string& run, const std::string& encodedUpload = {}) {
    const auto auth = authorize(ca, run, false);
    Client session(endpoint, region, ca.c_str(), auth[0].c_str(), auth[1].c_str(), auth[2].c_str());
    const auto bucket = "/ft-" + run;
    const auto path = bucket + "/" + run + "/data";
    if (!encodedUpload.empty()) {
        const auto aborted = session.request("AbortMultipartUpload", "DELETE", path + "?uploadId=" + encodedUpload);
        if (aborted.status != 404 && (aborted.error || aborted.status != 204)) return false;
    }
    const auto removed = session.request("DeleteObject", "DELETE", path);
    if (removed.status != 404 && (removed.error || removed.status != 204)) return false;
    const auto empty = session.request("DeleteBucket", "DELETE", bucket);
    if (empty.status != 404 && (empty.error || empty.status != 204)) return false;
    return session.request("HeadBucket", "HEAD", bucket).status == 404;
}
} // namespace probe::play
