#pragma once
#include "part_plan.h"
#include <map>
#include <vector>

namespace ft {

struct Receipt {
    uint64_t length;
    std::string etag;
};
using Receipts = std::map<uint32_t, Receipt>;

/// 只累计可复用的已确认字节。pending 按片号递增，供调度器重新派发。
struct Recovery {
    uint64_t confirmed = 0;
    std::vector<uint32_t> pending;
};

/**
 * @brief 取本地已提交回执与服务端列片结果的交集。
 * @pre 调用方已核实上传会话和源文件身份，且已获取所有分页。
 * @return 片长和 ETag 均匹配的片可复用。只有远端记录的片仍需重发。
 */
inline Recovery reconcileUpload(const PartPlan& plan, const Receipts& saved, const Receipts& remote) {
    Recovery result;
    for (uint64_t i = 1; i <= plan.count(); ++i) {
        const auto n = static_cast<uint32_t>(i);
        auto local = saved.find(n);
        auto server = remote.find(n);
        const auto length = plan.at(n).length;
        if (local != saved.end() && server != remote.end() &&
            local->second.length == length && server->second.length == length &&
            !local->second.etag.empty() && local->second.etag == server->second.etag) {
            result.confirmed += length;
        } else {
            result.pending.push_back(n);
        }
    }
    return result;
}

/**
 * @brief 用已同步的区间回执恢复下载。文件长度只能排除越界区间，不能证明中间没有空洞。
 * @param durable 已经可靠写入当前临时文件的区间记录。
 * @param version 本次恢复时重新确认的对象版本。版本相异时不复用历史区间。
 */
inline Recovery reconcileDownload(const PartPlan& plan, const Receipts& durable,
                                  std::string_view version, uint64_t fileLength) {
    Recovery result;
    for (uint64_t i = 1; i <= plan.count(); ++i) {
        const auto n = static_cast<uint32_t>(i);
        const auto part = plan.at(n);
        auto record = durable.find(n);
        if (record != durable.end() && !version.empty() && record->second.etag == version &&
            record->second.length == part.length && part.offset + part.length <= fileLength) {
            result.confirmed += part.length;
        } else {
            result.pending.push_back(n);
        }
    }
    return result;
}
} // namespace ft
