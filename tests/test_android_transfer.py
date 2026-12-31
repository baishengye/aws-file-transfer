"""在临时 JVM 中核对 Android 传输 JNI 和 Java 契约。使用 C ABI 替身，不发起网络请求。"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "platforms/android/transfer"

# 以合成值检查参数顺序、字符串编码、64 位计数、回调引用寿命及失败码映射。
STUB = r"""
#include "file_transfer_multipart.h"
#include <cassert>
#include <cstring>
#include <fcntl.h>

template<class T> void valid(const T* value) {
    assert(value->struct_size == sizeof(T) && value->abi_version == FT_ABI_VERSION);
}

void check(const ft_s3_target* t, int fd) {
    valid(t);
    assert(!strcmp(t->endpoint, "https://example.invalid") && !strcmp(t->region, "region"));
    assert(!strcmp(t->bucket, "bucket") && !strcmp(t->object_key, "文件/📄.bin"));
    assert(!strcmp(t->access_key_id, "access") && !strcmp(t->secret_access_key, "secret"));
    assert(!strcmp(t->session_token, "token") && t->expiration_unix_seconds == 5000000000LL);
    if (fd >= 0) assert(fd != 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
}

ft_status ft_s3_put_fd(const ft_s3_target* t, int fd, ft_s3_result* out) {
    check(t, fd);
    valid(out);
    out->bytes = 65536;
    out->http_status = 200;
    strcpy(out->etag, "\"test\"");
    return FT_OK;
}

ft_status ft_s3_get_fd(const ft_s3_target* t, int fd, const char* expected, ft_s3_result* out) {
    if (strcmp(expected, "\"test\"")) return FT_CHANGED;
    return ft_s3_put_fd(t, fd, out);
}

void config(const ft_transfer_options* options) {
    valid(options);
    assert(!strcmp(options->directory, "/sandbox") && !strcmp(options->scope, "账号🌱"));
    assert(!strcmp(options->task_id, "任务🆔"));
    assert(options->part_bytes == 5242880 && options->concurrency == 2 && !options->max_parts);
}

ft_status ft_s3_upload_fd_observed(const ft_s3_target* t, int fd, const ft_transfer_options* options,
                                  ft_progress_callback cb, void* data, ft_transfer_progress* out) {
    config(options);
    check(t, fd);
    valid(out);
    out->total_bytes = 10000ULL * options->part_bytes;
    out->reused_parts = 1;
    for (unsigned i = 0; i < 10000; ++i) {
        out->transferred_parts = i;
        out->confirmed_bytes = out->transferred_bytes = (i + 1ULL) * options->part_bytes;
        if (cb) cb(out, data);
        if (i == 9998) {
            // 在第 10000 片内注入一次未确认回调，覆盖 JNI 的 64 位计数及字段顺序。
            out->transferred_bytes += 65536;
            if (cb) cb(out, data);
        }
    }
    out->completed = 1;
    out->peak_in_flight = 2;
    strcpy(out->etag, "\"版本🔖\"");
    if (cb) cb(out, data);
    return FT_OK;
}

ft_status ft_s3_download_file_observed(const ft_s3_target* t, const char* file, const ft_transfer_options* options,
                                      ft_progress_callback cb, void* data, ft_transfer_progress* out) {
    assert(!strcmp(file, "目标📄"));
    return ft_s3_upload_fd_observed(t, -1, options, cb, data, out);
}

ft_status ft_s3_verify_upload_fd(const ft_s3_target* t, int fd, const ft_transfer_options* options,
                                ft_transfer_progress* out) {
    config(options);
    check(t, fd);
    valid(out);
    return FT_UNCERTAIN;
}

ft_status ft_s3_cleanup_cancelled(const ft_s3_target* t, const ft_transfer_options* options) {
    config(options);
    check(t, -1);
    return FT_OK;
}
"""

PROBE = r"""
import io.awsft.transfer.S3Transfer;
import io.awsft.transfer.S3Transfer.*;

public class TransferCheck {
    static void expect(String code, Runnable work) {
        try {
            work.run();
            throw new AssertionError("missing " + code);
        } catch (IllegalStateException error) {
            assert code.equals(error.getMessage()) && error.getCause() == null;
        }
    }

    static Target target(String key) {
        return new Target("https://example.invalid", "region", "bucket", key, "access", "secret", "token", 5000000000L);
    }

    public static void main(String[] args) {
        Target t = target("文件/📄.bin");
        Options op = new Options("/sandbox", "账号🌱", "任务🆔", 5242880L, 2, 0);
        for (String bad : new String[]{null, "", "a\0b", "\ud800", "\udc00"}) {
            expect("FT_INVALID", () -> target(bad));
            expect("FT_INVALID", () -> S3Transfer.download(t, bad, op, null));
        }
        expect("FT_INVALID", () -> target(String.join("", java.util.Collections.nCopies(257, "😀"))));
        expect("FT_INVALID", () -> S3Transfer.cleanup(t, null));
        expect("FT_INVALID", () -> S3Transfer.put(null, 0));
        expect("FT_FILE_ERROR", () -> S3Transfer.upload(t, -1, op, null));
        expect("FT_CHANGED", () -> S3Transfer.get(t, 0, "\"wrong\""));
        Result put = S3Transfer.put(t, 0);
        assert put.bytes == 65536 && put.httpStatus == 200 && put.etag.equals("\"test\"");
        assert S3Transfer.get(t, 0, put.etag).bytes == put.bytes;
        Thread owner = Thread.currentThread();
        for (boolean upload : new boolean[]{true, false}) {
            java.util.ArrayList<Progress> entries = new java.util.ArrayList<>();
            Listener listener = p -> {
                if (Thread.currentThread() == owner) entries.add(p);
                if (entries.size() == 1) throw new RuntimeException("host-secret");
            };
            Progress last = upload ? S3Transfer.upload(t, 0, op, listener)
                                   : S3Transfer.download(t, "目标📄", op, listener);
            assert entries.size() == 10002 && entries.get(0).confirmedBytes == 5242880;
            Progress live = entries.get(9999);
            assert live.confirmedBytes == 9999L * 5242880 && live.transferredBytes == live.confirmedBytes + 65536;
            assert live.transferredParts == 9998 && !live.completed;
            Progress full = entries.get(10000);
            assert full.confirmedBytes == 52428800000L && !full.completed && full.etag.isEmpty();
            assert last.totalBytes == full.confirmedBytes && last.confirmedBytes == last.totalBytes;
            assert last.completed && last.transferredParts == 9999 && last.reusedParts == 1;
            assert last.peakInFlight == 2 && last.etag.equals("\"版本🔖\"");
            assert last.transferredBytes == last.totalBytes && full.transferredBytes == last.totalBytes;
            assert entries.get(10001).completed && entries.get(10001).etag.equals(last.etag);
        }
        assert S3Transfer.upload(t, 0, op, null).completed;
        expect("FT_UNCERTAIN", () -> S3Transfer.verifyUpload(t, 0, op));
        S3Transfer.cleanup(t, op);
    }
}
"""


class AndroidTransferTests(unittest.TestCase):
    def test_jni(self):
        platform = {"darwin": "darwin", "linux": "linux"}.get(sys.platform)
        paths = [Path(os.getenv("JAVA_HOME", "")), Path("/Applications/DevEco-Studio.app/Contents/jbr/Contents/Home")]
        if shutil.which("javac"):
            paths.append(Path(shutil.which("javac")).resolve().parents[1])
        jdk = next((d for d in paths if platform and (d / "include" / platform / "jni_md.h").exists()
                    and (d / "bin/javac").is_file()), None)
        if jdk is None or not shutil.which("clang++"):
            self.skipTest("此项离线测试需要 JDK 开发头文件和 clang++")
        work = ROOT / ".work"
        work.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=work) as temp:
            folder = Path(temp).resolve()
            (folder / "TransferCheck.java").write_text(PROBE, encoding="utf-8")
            (folder / "stub.cpp").write_text(STUB, encoding="utf-8")
            library = "libawsft.dylib" if platform == "darwin" else "libawsft.so"
            opts = dict(cwd=folder, timeout=45, check=True)
            subprocess.run(["clang++", "-std=c++17", "-shared", "-fPIC", "-I", jdk / "include",
                            "-I", jdk / "include" / platform, "-I", ROOT / "include",
                            SOURCE / "src/main/cpp/transfer_jni.cpp", "stub.cpp", "-o", library], **opts)
            subprocess.run([jdk / "bin/javac", "--release", "8", "-Xlint:-options", "-encoding", "UTF-8", "-d", ".",
                            SOURCE / "src/main/java/io/awsft/transfer/S3Transfer.java", "TransferCheck.java"], **opts)
            test = subprocess.run([jdk / "bin/java", "-ea", "-Xcheck:jni", "-Djava.library.path=.", "-cp", ".",
                                   "TransferCheck"], **opts, stdin=subprocess.DEVNULL, capture_output=True)
            output = test.stdout + test.stderr
            self.assertNotIn(b"WARNING in native method", output)
            self.assertNotIn(b"JNI local refs", output)
            self.assertNotIn(b"host-secret", output)


if __name__ == "__main__":
    unittest.main()
