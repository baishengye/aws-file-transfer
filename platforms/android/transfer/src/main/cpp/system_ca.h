#pragma once
#include <initializer_list>
#include <unistd.h>

// SDK 与示例的凭证请求只信任系统 CA。优先选用可更新的 Conscrypt 根证书。
inline const char* systemCA() noexcept {
    for (const char* dir : {"/apex/com.android.conscrypt/cacerts", "/system/etc/security/cacerts"}) {
        if (access(dir, R_OK | X_OK) == 0) return dir;
    }
    return "";
}
