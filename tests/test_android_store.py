"""在临时 JVM 进程中调用 Android 任务库 JNI，检查桥接行为，不涉及设备。"""
from contextlib import closing
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "platforms/android/transfer"
PROBE = r"""
import java.util.Arrays;
import io.awsft.transfer.TransferStore;

public final class StoreCheck {
    private static void expect(String code, Runnable work) {
        try {
            work.run();
            throw new AssertionError("missing " + code);
        } catch (IllegalStateException e) {
            assert code.equals(e.getMessage());
        }
    }

    public static void main(String[] args) {
        String dir = args[0], account = "账号🌱", id = "任务😀";
        if (args.length == 1) {
            assert TransferStore.unfinished(dir, account).length == 0;
            return;
        }
        assert TransferStore.pending(dir, "other").length == 0;
        expect("FT_NOT_FOUND", () -> TransferStore.get(dir, "other", id));
        for (String bad : new String[]{null, "", "a\0b", "\ud800", "\udc00"}) {
            expect("FT_INVALID", () -> TransferStore.get(dir, account, bad));
        }
        expect("FT_INVALID", () -> TransferStore.pending(dir, String.join("", java.util.Collections.nCopies(26, "😀"))));
        assert TransferStore.unfinished(dir, account).length == 1025;
        TransferStore.pause(dir, account, id);
        TransferStore.Snapshot paused = TransferStore.get(dir, account, id);
        assert paused.taskId.equals(id) && paused.intent == 1 && paused.phase == 0 && paused.direction == 0;
        assert paused.totalBytes == 5368709120L && paused.confirmedBytes == 5242880L;
        assert !paused.pendingAck && paused.resultId.isEmpty();
        TransferStore.resume(dir, account, id);
        assert TransferStore.get(dir, account, id).intent == 0;
        TransferStore.cancel(dir, account, id);
        assert TransferStore.get(dir, account, id).intent == 2;
        expect("FT_CONFLICT", () -> TransferStore.resume(dir, account, id));
        assert Arrays.equals(TransferStore.pending(dir, account), new String[]{"下载✅"});
        TransferStore.Snapshot done = TransferStore.get(dir, account, "下载✅");
        assert done.resultId.equals("目标📄") && done.phase == 2 && done.pendingAck && done.direction == 1;
        expect("FT_CONFLICT", () -> TransferStore.cancel(dir, account, done.taskId));
        TransferStore.acknowledge(dir, account, done.taskId);
        TransferStore.acknowledge(dir, account, done.taskId);
        assert !TransferStore.get(dir, account, done.taskId).pendingAck;
        assert TransferStore.pending(dir, account).length == 0;
    }
}
"""


class AndroidStoreTests(unittest.TestCase):
    def test_jni(self):
        platform = {"darwin": "darwin", "linux": "linux"}.get(sys.platform)
        candidates = [Path(os.getenv("JAVA_HOME", "")), Path("/Applications/DevEco-Studio.app/Contents/jbr/Contents/Home")]
        if shutil.which("javac"):
            candidates.append(Path(shutil.which("javac")).resolve().parents[1])
        jdk = next((d for d in candidates if platform and (d / "include" / platform / "jni_md.h").exists()
                    and (d / "bin/javac").is_file()), None)
        if jdk is None or not shutil.which("clang++"):
            self.skipTest("此项离线测试需要 JDK 开发头文件和 clang++")
        work = ROOT / ".work"
        work.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=work) as temp:
            folder = Path(temp).resolve()
            (folder / "StoreCheck.java").write_text(PROBE, encoding="utf-8")
            library = "libawsft.dylib" if platform == "darwin" else "libawsft.so"
            opts = dict(cwd=folder, timeout=45, check=True)
            subprocess.run(["clang++", "-std=c++17", "-shared", "-fPIC", "-I", jdk / "include",
                            "-I", jdk / "include" / platform, "-I", ROOT / "include", "-I", ROOT / "src",
                            SOURCE / "src/main/cpp/store_jni.cpp", ROOT / "src/api/file_transfer.cpp",
                            ROOT / "src/adapters/sqlite/task_store.cpp", "-lsqlite3", "-o", library], **opts)
            subprocess.run([jdk / "bin/javac", "--release", "8", "-encoding", "UTF-8", "-d", ".",
                            SOURCE / "src/main/java/io/awsft/transfer/TransferStore.java", "StoreCheck.java"], **opts)
            java = [jdk / "bin/java", "-ea", "-Xcheck:jni", "-Djava.library.path=.", "-cp", ".", "StoreCheck", folder]
            subprocess.run(java, **opts)
            # 根据标准 UTF-8 构造预期目录，使用独立连接填充边界数据，再在新进程中读回。
            database = folder / ("ft-" + "账号🌱".encode().hex()) / "file-transfer.db"
            with closing(sqlite3.connect(database)) as db:
                db.execute("INSERT INTO transfer_tasks(task_id,resource_id,total_bytes,part_bytes,confirmed_bytes) "
                           "VALUES('任务😀','src',5368709120,5242880,5242880)")
                db.execute("INSERT INTO transfer_tasks(task_id,resource_id,total_bytes,part_bytes,confirmed_bytes,"
                           "direction,phase,pending_ack,result) VALUES('下载✅','obj',1,1,1,1,2,1,'目标📄')")
                db.executemany("INSERT INTO transfer_tasks(task_id,resource_id,total_bytes,part_bytes) "
                               "VALUES(?,'src',1,1)", ((str(i),) for i in range(1024)))
                db.commit()
            subprocess.run([*java, "check"], **opts)


if __name__ == "__main__":
    unittest.main()
