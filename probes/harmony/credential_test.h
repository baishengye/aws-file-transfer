#pragma once

#include "runtime/credential_refresh.h"
#include <atomic>
#include <future>
#include <string_view>

// 控制并发操作的先后顺序，使用模拟凭证，全程不访问网络。
inline void verifyCredentialRefresh() {
    using Broker = ft::CredentialRefresh<int>;
    auto check = [](bool ok) {
        if (!ok) throw std::runtime_error("step=refresh_check");
    };
    auto expect = [&](const char* code, auto&& action) {
        try {
            action();
        } catch (const std::runtime_error& error) {
            check(std::string_view(error.what()) == code);
            return;
        }
        throw std::runtime_error("step=refresh_expected_failure");
    };

    // 两个请求先取得同一代凭证快照，再分别报告过期。
    auto pair = [&](const char* failure, auto grant) {
        Broker broker("original", std::make_shared<int>(1));
        const auto before = broker.current();
        std::atomic<int> calls{0};
        auto provider = [&] {
            ++calls;
            return grant();
        };
        std::promise<void> go;
        auto signal = go.get_future().share();
        auto task = std::async(std::launch::async, [&] {
            signal.wait();
            return broker.onExpired(before.generation, 0, provider);
        });
        go.set_value();
        auto second = [&] { return broker.onExpired(before.generation, 0, provider); };
        if (failure) {
            expect(failure, second);
            expect(failure, [&] { task.get(); });
            expect(failure, [&] { broker.current(); });
        } else {
            const auto result = second();
            check(task.get().value == result.value && result.generation == 2 && *result.value == 2);
            check(second().value == result.value); // 第一代请求的迟到响应应复用刷新结果。
            expect("step=refresh_limit", [&] { broker.onExpired(2, 1, provider); });
            check(*before.value == 1); // 在途请求仍持有原始快照。
        }
        check(calls == 1);
    };

    pair(nullptr, [] { return Broker::Grant{"original", std::make_shared<int>(2)}; });
    pair("step=refresh_denied", [] { return Broker::Grant{"original", nullptr}; });
    pair("step=refresh_target", [] { return Broker::Grant{"other", std::make_shared<int>(2)}; });
    pair("step=refresh_provider", []() -> Broker::Grant { throw std::runtime_error("mock"); });

    // 停止前发起的刷新即使成功返回，也不能重新激活已停止的任务。
    Broker stopped("original", std::make_shared<int>(1));
    expect("step=refresh_stopped", [&] {
        stopped.onExpired(1, 0, [&] {
            std::async(std::launch::async, [&] { stopped.stop(); }).get();
            return Broker::Grant{"original", std::make_shared<int>(2)};
        });
    });
    expect("step=refresh_stopped", [&] { stopped.current(); });
}
