// 对共享规则进行确定性测试，不依赖平台库、服务或设备。
#include "domain/recovery.h"
#include "domain/task_control.h"
#include "credential_test.h"
#include <cassert>
#include <limits>

namespace {
template<typename Error, typename Call>
void rejects(Call call) {
    try {
        call();
        assert(false && "operation must fail");
    } catch (const Error&) {}
}

void boundaries() {
    using ft::PartPlan;
    rejects<std::invalid_argument>([] { PartPlan(0, 1); });
    rejects<std::invalid_argument>([] { PartPlan(1, 0); });
    rejects<std::invalid_argument>([] { PartPlan(uint64_t{UINT32_MAX} + 1, 1); });
    const PartPlan many(UINT32_MAX, 1);
    assert(many.count() == UINT32_MAX && many.at(UINT32_MAX).offset == UINT32_MAX - 1);
    const PartPlan high(UINT64_MAX, uint64_t{1} << 63);
    assert(high.count() == 2);
    assert(high.at(2).bounds() == "9223372036854775808-18446744073709551614");
    rejects<std::out_of_range>([&] { high.at(0); });
    rejects<std::out_of_range>([&] { high.at(3); });
    // 枚举尾片不足一个标准片及整除两类边界。
    for (unsigned size = 1; size <= 128; ++size) {
        for (unsigned width = 1; width <= 32; ++width) {
            PartPlan plan(size, width);
            uint64_t offset = 0;
            for (uint32_t n = 1; n <= plan.count(); ++n) {
                const auto part = plan.at(n);
                assert(part.number == n && part.offset == offset && part.length && part.length <= width);
                if (n < plan.count()) assert(part.length == width);
                offset += part.length;
            }
            assert(offset == size);
        }
    }
}

void ranges() {
    const ft::PartPlan plan(13, 5);
    assert(plan.accepts(3, 206, "bytes 10-12/13", 3, "v1", "v1"));
    assert(!plan.accepts(3, 200, "bytes 10-12/13", 3, "v1", "v1"));
    assert(!plan.accepts(3, 206, "bytes 10-12/13", 2, "v1", "v1"));
    assert(!plan.accepts(3, 206, "bytes 10-12/13", 3, "v1", "v2"));
    assert(!plan.accepts(3, 206, "bytes 10-12/13", 3, "", ""));
    for (auto header : {"bytes 10-12/14", "bytes 11-13/13", "bytes 10-12/*", "bytes 10-12/13\r\n", ""})
        assert(!plan.accepts(3, 206, header, 3, "v1", "v1"));
}

void upload() {
    const ft::PartPlan plan(13, 5);
    const ft::Receipts saved{{1, {5, "p1"}}, {2, {5, "p2"}}, {3, {3, "p3"}}};
    assert(ft::reconcileUpload(plan, saved, saved).confirmed == 13);
    const ft::Receipts changed{{1, {5, "p2"}}, {2, {3, "p2"}}, {3, {3, "p3"}}, {4, {5, "p4"}}};
    auto result = ft::reconcileUpload(plan, saved, changed);
    assert(result.confirmed == 3 && (result.pending == std::vector<uint32_t>{1, 2}));
    // 只有远端记录或回执为空时，不能复用该分片。
    const ft::Receipts partial{{1, {5, ""}}, {3, {3, "p3"}}};
    assert(ft::reconcileUpload(plan, partial, partial).confirmed == 3);
    assert(ft::reconcileUpload(plan, partial, saved).confirmed == 3);
    assert(ft::reconcileUpload(plan, saved, {}).confirmed == 0);
}

void download() {
    const ft::PartPlan plan(13, 5);
    const ft::Receipts saved{{1, {5, "v"}}, {3, {3, "v"}}};
    for (uint64_t length = 0; length <= 15; ++length) {
        const auto result = ft::reconcileDownload(plan, saved, "v", length);
        assert(result.confirmed == (length < 5 ? 0 : length < 13 ? 5 : 8));
        assert(std::find(result.pending.begin(), result.pending.end(), 2) != result.pending.end());
    }
    assert(ft::reconcileDownload(plan, saved, "new", 13).confirmed == 0);
    assert(ft::reconcileDownload(plan, {}, "v", 13).confirmed == 0);
    assert(ft::reconcileDownload(plan, {{1, {4, "v"}}}, "v", 13).confirmed == 0);
}

void intent() {
    using ft::Intent;
    using ft::TaskControl;
    TaskControl run;
    assert(run.accepts(1) && run.change(Intent::Run).epoch() == 1);
    auto paused = run.change(Intent::Pause);
    assert(!paused.canDispatch() && !paused.accepts(1) && !paused.accepts(2));
    assert(paused.reopen().epoch() == 2 && paused.change(Intent::Pause).epoch() == 2);
    auto resumed = paused.change(Intent::Run);
    assert(resumed.accepts(3) && !resumed.accepts(1));
    assert(resumed.reopen().accepts(4) && !resumed.reopen().accepts(3));
    auto canceled = resumed.change(Intent::Cancel);
    for (auto desired : {Intent::Run, Intent::Pause, Intent::Cancel}) {
        assert(!canceled.change(desired).canDispatch() && canceled.change(desired).epoch() == 4);
    }
    rejects<std::invalid_argument>([] { TaskControl(Intent::Run, 0); });
    rejects<std::invalid_argument>([] { TaskControl(Intent::Run, UINT64_MAX).reopen(); });
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const std::string_view which(argv[1]);
    if (which == "parts") boundaries();
    else if (which == "ranges") ranges();
    else if (which == "upload") upload();
    else if (which == "download") download();
    else if (which == "control") intent();
    else if (which == "credentials") verifyCredentialRefresh();
    else return 2;
}
