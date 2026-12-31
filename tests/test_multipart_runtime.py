"""用独立进程和隔离的本地对象目录验证分片传输 C 接口。"""
from contextlib import closing, ExitStack
import os
from pathlib import Path
import select
import sqlite3
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
MIB = 1024 * 1024


class MultipartRuntimeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        work = ROOT / ".work"
        work.mkdir(exist_ok=True)
        tmp = tempfile.TemporaryDirectory(prefix="multipart-contract-", dir=work)
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name).resolve()
        cls.exe = cls.root / "multipart-contract"
        sources = (
            "tests/multipart_runtime_contract.cpp", "src/api/file_transfer_multipart.cpp",
            "src/runtime/multipart.cpp", "src/api/file_transfer_s3.cpp",
            "src/api/file_transfer.cpp", "src/adapters/sqlite/task_store.cpp",
        )
        subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-O1", "-pthread",
                        "-I", str(ROOT / "include"), "-I", str(ROOT / "src"),
                        *(str(ROOT / source) for source in sources), "-lsqlite3", "-o", str(cls.exe)],
                       cwd=cls.root, check=True, timeout=120, env=dict(os.environ, TMPDIR=str(cls.root)))
        # 每个 MiB 的开头都不同，能够识别偏移错位、错误拼接和尾片截断。
        block = bytes(range(256)) * (MIB // 256)
        cls.data = b"".join(bytes([n]) + block[1:] for n in range(13))

    def setUp(self):
        self.folder = self.root / self._testMethodName
        self.tasks = self.folder / "tasks"
        self.remote = self.folder / "remote"
        self.tasks.mkdir(parents=True, mode=0o700)
        self.remote.mkdir(mode=0o700)
        self.source = self.folder / "source"
        self.source.write_bytes(self.data)
        self.source.chmod(0o600)
        self.object = self.remote / "object"
        self.destination = self.tasks / "finished.bin"

    def invoke(self, action):
        subprocess.run([str(self.exe), action, str(self.tasks)], cwd=self.folder,
                       timeout=25, check=True)

    @staticmethod
    def change_byte(path, offset):
        with path.open("r+b") as file:
            file.seek(offset)
            value = file.read(1)[0]
            file.seek(offset)
            file.write(bytes([value ^ 0xff]))

    def test_max_eight_files_and_independent_upload_download_limits(self):
        self.invoke("direction-limits")

    def test_four_way_range_download_checks_all_offsets(self):
        self.object.write_bytes(self.data)
        self.invoke("four-ranges")
        self.assertEqual(self.destination.read_bytes(), self.data)

    def test_scheduler_concurrent_admission_withdraw_and_release(self):
        self.invoke("scheduler-stress")

    def test_shared_scheduler_weighted_fifo_withdraw_and_target_exclusion(self):
        self.invoke("scheduler")
        self.assertEqual(self.object.read_bytes(), self.data)

    def test_previous_options_abi_automatically_scheduled(self):
        self.invoke("legacy-options")
        self.assertEqual(self.object.read_bytes(), self.data)

    def test_invalid_options_targets_names_and_expired_credentials(self):
        self.invoke("invalid")
        self.assertFalse(list(self.remote.iterdir()))

    def test_upload_progress_matches_committed_parts_and_completed_object(self):
        self.invoke("observe-upload-full")
        self.assertEqual(self.object.read_bytes(), self.data)

    def test_download_progress_matches_committed_ranges_and_published_file(self):
        self.object.write_bytes(self.data)
        self.invoke("observe-download-full")
        self.assertEqual(self.destination.read_bytes(), self.data)

    def test_upload_live_progress_counts_parallel_parts_and_resets_retry(self):
        self.invoke("observe-upload-live")
        self.assertEqual(self.object.read_bytes(), self.data)

    def test_download_live_progress_counts_parallel_ranges_and_resets_retry(self):
        self.object.write_bytes(self.data)
        self.invoke("observe-download-live")
        self.assertEqual(self.destination.read_bytes(), self.data)

    def test_legacy_upload_buffer_receives_only_confirmations(self):
        self.invoke("observe-upload-legacy")
        self.assertEqual(self.object.read_bytes(), self.data)

    def test_legacy_download_buffer_receives_only_confirmations(self):
        self.object.write_bytes(self.data)
        self.invoke("observe-download-legacy")
        self.assertEqual(self.destination.read_bytes(), self.data)

    def test_small_download_ranges_resume_without_repeating_first(self):
        self.object.write_bytes(self.data)
        self.invoke("short-range")
        self.assertFalse(self.destination.exists())
        self.invoke("short-resume")
        self.assertEqual(self.destination.read_bytes(), self.data)

    def test_pause_from_upload_callback_then_resume_with_one_confirmed_part(self):
        self.invoke("observe-upload-pause")
        self.assertEqual((self.remote / "1").read_bytes(), self.data[:5 * MIB])
        self.assertFalse(self.object.exists())
        self.invoke("observe-upload-resume")
        self.assertEqual(self.object.read_bytes(), self.data)

    def test_pause_from_download_callback_then_resume_with_one_confirmed_range(self):
        self.object.write_bytes(self.data)
        self.invoke("observe-download-pause")
        staging, = self.tasks.glob(".ft-*.part")
        self.assertEqual(staging.read_bytes(), self.data[:5 * MIB])
        self.assertFalse(self.destination.exists())
        self.invoke("observe-download-resume")
        self.assertEqual(self.destination.read_bytes(), self.data)

    def test_upload_progress_excludes_lost_remote_part_at_restart(self):
        self.invoke("observe-upload-budget")
        (self.remote / "1").unlink()
        # 启动进度应先扣除失效回执，从 0 开始，再依次报告三片和最终完成。
        self.invoke("observe-upload-full")
        self.assertEqual(self.object.read_bytes(), self.data)

    def test_download_progress_excludes_truncated_range_at_restart(self):
        self.object.write_bytes(self.data)
        self.invoke("observe-download-budget")
        staging, = self.tasks.glob(".ft-*.part")
        os.truncate(staging, 5 * MIB - 1)
        self.invoke("observe-download-full")
        self.assertEqual(self.destination.read_bytes(), self.data)

    def test_upload_progress_does_not_report_completion_when_merge_reply_is_lost(self):
        self.invoke("observe-upload-fail")
        self.assertEqual(self.object.read_bytes(), self.data)
        self.invoke("verify-success")

    def test_download_progress_does_not_report_completion_when_publish_fails(self):
        self.object.write_bytes(self.data)
        self.invoke("observe-download-fail")
        self.assertEqual(self.destination.read_bytes(), b"competing")
        staging, = self.tasks.glob(".ft-*.part")
        self.assertEqual(staging.read_bytes(), self.data)

    def test_upload_accepts_null_progress_callback(self):
        self.invoke("observe-upload-null")
        self.assertEqual(self.object.read_bytes(), self.data)

    def test_download_accepts_null_progress_callback(self):
        self.object.write_bytes(self.data)
        self.invoke("observe-download-null")
        self.assertEqual(self.destination.read_bytes(), self.data)

    def test_upload_resumes_with_fresh_credentials_and_uses_one_session(self):
        self.invoke("upload-first")
        self.assertEqual((self.remote / "1").read_bytes(), self.data[:5 * MIB])
        self.assertFalse(self.object.exists())
        self.invoke("upload-resume")
        self.assertEqual(self.object.read_bytes(), self.data)

    def parallel_uploads(self, fail_second):
        # 每个工作目录模拟一个独立的源文件和对象键。只有私有目录、scope 和 SQLite 库共享。
        other = self.folder / "other"
        (other / "remote").mkdir(parents=True)
        second = self.data[::-1]
        (other / "source").write_bytes(second)
        clients = [(self.folder, "pair-a"), (other, "pair-fail" if fail_second else "pair-b")]
        with ExitStack() as stack:
            procs = []
            for folder, action in clients:
                proc = stack.enter_context(subprocess.Popen(
                    [str(self.exe), action, str(self.tasks)], cwd=folder,
                    stdin=subprocess.PIPE, stdout=subprocess.PIPE))
                stack.callback(proc.kill)
                procs.append(proc)
            # 任一任务先结束或等不到另一个任务进入传输，均计为失败。
            for marker in (b"ready\n", b"sending\n"):
                for proc in procs:
                    self.assertTrue(select.select([proc.stdout], [], [], 15)[0])
                    self.assertEqual(proc.stdout.readline(), marker)
                if marker == b"sending\n":
                    self.assertEqual(len(list(self.tasks.glob(".ft-*.lock"))), 2)
                for proc in procs:
                    proc.stdin.write(b"x")
                    proc.stdin.flush()
            for proc in procs:
                self.assertEqual(proc.wait(timeout=25), 0)

        database, = self.tasks.glob("*/file-transfer.db")

        def rows():
            with closing(sqlite3.connect(str(database))) as db:
                self.assertEqual(db.execute("PRAGMA integrity_check").fetchone(), ("ok",))
                return db.execute("SELECT task_id, confirmed_bytes, pending_ack, upload_id "
                                  "FROM transfer_tasks ORDER BY task_id").fetchall()

        done_a = ("task-A", len(self.data), 1, "")
        done_b = ("task-B", len(second), 1, "")
        if fail_second:
            self.assertEqual(rows(), [done_a, ("task-B", 5 * MIB, 0, "upload-B")])
            self.assertFalse((other / "remote/object").exists())
            # B 仅补传第 2、3 片，A 的成功结果仍待业务方确认。
            subprocess.run([str(self.exe), "pair-retry", str(self.tasks)], cwd=other, timeout=25, check=True)
        self.assertEqual(rows(), [done_a, done_b])
        self.assertEqual(self.object.read_bytes(), self.data)
        self.assertEqual((other / "remote/object").read_bytes(), second)
        self.assertFalse(list(self.tasks.glob(".ft-*.lock")))

    def test_parallel_uploads_share_fresh_scope_and_keep_files_separate(self):
        self.parallel_uploads(False)

    def test_parallel_uploads_one_failure_only_restarts_affected_file(self):
        self.parallel_uploads(True)

    def test_second_process_cannot_take_over_a_running_task(self):
        with subprocess.Popen([str(self.exe), "upload-hold", str(self.tasks)], cwd=self.folder,
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE) as first:
            try:
                self.assertTrue(select.select([first.stdout], [], [], 10)[0])
                self.assertEqual(first.stdout.readline(), b"sending\n")
                self.invoke("upload-busy")
            finally:
                try:
                    first.communicate(input=b"x", timeout=10)
                except subprocess.TimeoutExpired:
                    first.kill()
                    first.wait()
                    raise
            self.assertEqual(first.returncode, 0)
        self.invoke("upload-resume")

    def test_upload_repairs_only_a_missing_remote_part_and_the_tail(self):
        self.invoke("upload-two")
        (self.remote / "1").unlink()
        self.invoke("upload-missing")
        self.assertEqual(self.object.read_bytes(), self.data)

    def test_upload_replaces_the_changed_receipt_without_recounting(self):
        self.invoke("upload-two")
        self.change_byte(self.remote / "2", 10)
        self.invoke("upload-altered")
        self.assertEqual(self.object.read_bytes(), self.data)

    def test_same_length_source_or_target_change_cannot_reuse_session(self):
        self.invoke("upload-first")
        self.change_byte(self.source, 12 * MIB + 31)
        self.invoke("source-changed")
        self.change_byte(self.source, 12 * MIB + 31)
        self.invoke("target-changed")
        self.invoke("plan-changed")
        self.invoke("upload-resume")
        self.assertEqual(self.object.read_bytes(), self.data)

    def test_lost_complete_response_never_replays_complete(self):
        self.invoke("lose-complete")
        self.assertEqual(self.object.read_bytes(), self.data)
        self.invoke("uncertain")
        self.invoke("verify-success")
        self.invoke("verify-completed")
        self.assertEqual(self.object.read_bytes(), self.data)

    def test_verify_checks_bound_target_plan_and_source_before_head(self):
        self.invoke("lose-complete")
        self.invoke("verify-target")
        self.invoke("verify-plan")
        self.change_byte(self.source, 7 * MIB + 23)
        self.invoke("verify-source")
        self.change_byte(self.source, 7 * MIB + 23)
        self.invoke("verify-success")
        self.assertEqual(self.object.read_bytes(), self.data)

    def test_verify_missing_truncated_or_different_object_stays_finalizing(self):
        self.invoke("lose-complete")
        original = self.object.rename(self.remote / "unavailable")
        self.invoke("verify-missing")
        self.object.write_bytes(self.data[:-1])
        self.invoke("verify-size")
        original.replace(self.object)
        # 不透明版本号和长度均保持不变，仅最后一个字节有差异，必须读完所有区间才能发现。
        self.change_byte(self.object, len(self.data) - 1)
        self.invoke("verify-content")
        self.invoke("uncertain")
        self.assertEqual(self.object.read_bytes(), self.data[:-1] + bytes([self.data[-1] ^ 0xff]))
        self.change_byte(self.object, len(self.data) - 1)
        self.invoke("verify-success")

    def test_verify_checks_each_if_match_and_rechecks_version_and_length_at_end(self):
        self.invoke("lose-complete")
        self.invoke("verify-range-version")
        self.invoke("verify-last-version")
        self.invoke("verify-last-size")
        self.invoke("verify-success")
        self.assertEqual(self.object.read_bytes(), self.data)

    def test_verify_checks_both_sides_of_the_64k_buffer_boundary_and_the_last_byte(self):
        self.invoke("lose-complete")
        for offset in (10 * MIB + 65535, 10 * MIB + 65536, len(self.data) - 1):
            with self.subTest(offset=offset):
                self.change_byte(self.object, offset)
                self.invoke("verify-content")
                self.change_byte(self.object, offset)
        self.invoke("verify-success")

    def test_verify_rejects_source_change_during_final_head(self):
        self.invoke("lose-complete")
        self.invoke("verify-last-source")
        self.assertEqual(self.source.stat().st_size, len(self.data) - 1)
        self.assertEqual(self.object.read_bytes(), self.data)
        self.source.write_bytes(self.data)
        self.invoke("verify-success")

    def test_expired_before_complete_renews_without_resending_any_part(self):
        self.invoke("expire-before-complete")
        # 分片已齐，但请求在发出前过期。此时仍处于 ACTIVE，不能把同名对象认作上传成功。
        self.invoke("verify-active")
        self.assertFalse(self.object.exists())
        for part in (1, 2, 3):
            offset = (part - 1) * 5 * MIB
            self.assertEqual((self.remote / str(part)).read_bytes(), self.data[offset:offset + 5 * MIB])
        self.invoke("renew-complete")
        self.assertEqual(self.object.read_bytes(), self.data)
        self.assertFalse((self.remote / "session").exists())

    def test_cancelled_upload_cleanup_aborts_only_once_without_source(self):
        self.invoke("upload-first")
        self.invoke("cleanup-refused")
        self.invoke("upload-cancel")
        self.invoke("cleanup-wrong-target")
        self.invoke("cleanup-wrong-plan")
        self.assertEqual((self.remote / "session").read_bytes(), b"upload-A")
        self.assertEqual((self.remote / "1").read_bytes(), self.data[:5 * MIB])
        # 取消后宿主可能已失去源文件访问权，远端同名的既有对象仍须保留。
        hidden = self.source.rename(self.folder / "inaccessible")
        self.object.write_bytes(b"existing")
        self.invoke("cleanup-upload")
        self.assertFalse((self.remote / "session").exists())
        self.assertFalse((self.remote / "1").exists())
        self.invoke("cleanup-upload-again")
        hidden.rename(self.source)
        self.invoke("upload-stopped")
        self.assertEqual(self.object.read_bytes(), b"existing")

    def test_first_cleanup_after_remote_abort_404_hides_cancelled_upload(self):
        self.invoke("upload-first")
        self.invoke("upload-cancel")
        # 模拟远端已中止、但本地尚未来得及标记清理成功，首次请求返回 404。
        (self.remote / "session").unlink()
        (self.remote / "1").unlink()
        self.invoke("cleanup-upload-gone")
        self.invoke("cleanup-upload-again")
        self.invoke("upload-stopped")
        self.assertFalse(list(self.remote.iterdir()))

    def test_cleanup_refuses_missing_and_completed_upload(self):
        self.invoke("cleanup-missing")
        self.invoke("upload-first")
        self.invoke("upload-resume")
        self.invoke("cleanup-refused")
        self.assertEqual(self.object.read_bytes(), self.data)

    def start_download(self):
        self.object.write_bytes(self.data)
        self.invoke("download-first")
        self.assertFalse(self.destination.exists())

    def test_conditional_range_download_resumes_and_publishes(self):
        self.start_download()
        self.invoke("download-resume")
        self.assertEqual(self.destination.read_bytes(), self.data)

    def prepare_publication(self):
        self.start_download()
        staging, = self.tasks.glob(".ft-*.part")
        # 保持临时文件身份不变，按先写入、同步，再提交区间回执的顺序模拟最后一次调度。
        with staging.open("r+b") as file:
            file.seek(5 * MIB)
            file.write(self.data[5 * MIB:])
            file.flush()
            os.fsync(file.fileno())
        self.invoke("download-publishing")
        # 远端对象已不存在，恢复发布只能依赖本地文件与回执。
        self.object.unlink()
        return staging

    def test_download_crash_before_rename_only_publishes_bound_target(self):
        staging = self.prepare_publication()
        original = staging.stat()
        self.invoke("verify-download")
        self.invoke("download-different-name")
        self.assertFalse((self.tasks / "other.bin").exists())
        self.assertFalse(self.destination.exists())
        self.invoke("download-publish-local")
        self.assertFalse(staging.exists())
        self.assertTrue(os.path.samestat(original, self.destination.stat()))
        self.assertEqual(self.destination.read_bytes(), self.data)

    def test_download_crash_after_rename_finishes_without_remote_or_second_publish(self):
        staging = self.prepare_publication()
        staging.rename(self.destination)
        original = self.destination.stat()
        self.invoke("download-publish-local")
        self.assertFalse(staging.exists())
        self.assertTrue(os.path.samestat(original, self.destination.stat()))
        self.assertEqual(self.destination.read_bytes(), self.data)

    def test_download_rejects_same_size_foreign_file_after_rename(self):
        staging = self.prepare_publication()
        staging.rename(self.destination)
        # 保留原文件，防止文件系统将刚释放的 inode 赋给同名替代文件。
        self.destination.rename(self.folder / "original")
        other = b"x" * len(self.data)
        self.destination.write_bytes(other)
        self.destination.chmod(0o600)
        self.invoke("download-replaced")
        self.assertEqual(self.destination.read_bytes(), other)
        self.assertEqual((self.folder / "original").read_bytes(), self.data)
        self.assertFalse(staging.exists())

    def check_stopped_download(self, action):
        self.start_download()
        staging, = self.tasks.glob(".ft-*.part")
        self.invoke(action)
        self.object.unlink()
        self.invoke("download-stopped")
        self.assertFalse(self.destination.exists())
        self.assertEqual(staging.read_bytes(), self.data[:5 * MIB])

    def test_paused_download_does_not_head(self):
        self.check_stopped_download("download-pause")

    def test_canceled_download_does_not_head(self):
        self.check_stopped_download("download-cancel")

    def test_cancelled_download_cleanup_only_removes_its_stage_and_cannot_resume(self):
        self.start_download()
        staging, = self.tasks.glob(".ft-*.part")
        self.invoke("cleanup-refused")
        self.invoke("download-cancel")
        self.invoke("cleanup-wrong-target")
        self.invoke("cleanup-wrong-plan")
        self.assertEqual(staging.read_bytes(), self.data[:5 * MIB])
        self.destination.write_bytes(b"unrelated")
        self.invoke("cleanup-download")
        self.assertFalse(staging.exists())
        self.invoke("cleanup-download")
        self.assertEqual(self.destination.read_bytes(), b"unrelated")
        self.destination.rename(self.folder / "unrelated")
        self.invoke("download-cleaned")
        self.assertFalse(staging.exists())
        self.assertFalse(self.destination.exists())
        self.assertEqual(self.object.read_bytes(), self.data)

    def test_cancelled_download_cleanup_preserves_same_name_replacement(self):
        self.start_download()
        self.invoke("download-cancel")
        staging, = self.tasks.glob(".ft-*.part")
        original = staging.rename(self.folder / "original")
        staging.write_bytes(b"x" * (5 * MIB))
        staging.chmod(0o600)
        self.invoke("cleanup-replaced")
        self.assertEqual(staging.read_bytes(), b"x" * (5 * MIB))
        self.assertEqual(original.read_bytes(), self.data[:5 * MIB])
        staging.unlink()
        staging.symlink_to(original)
        self.invoke("cleanup-replaced")
        self.assertTrue(staging.is_symlink())
        self.assertEqual(original.read_bytes(), self.data[:5 * MIB])

    def test_cleanup_refuses_publishing_and_completed_download(self):
        staging = self.prepare_publication()
        self.invoke("cleanup-refused")
        self.assertEqual(staging.read_bytes(), self.data)
        self.invoke("download-publish-local")
        self.invoke("cleanup-refused")
        self.assertEqual(self.destination.read_bytes(), self.data)

    def test_truncated_download_cannot_reuse_an_incomplete_range(self):
        self.start_download()
        staging, = self.tasks.glob(".ft-*.part")
        os.truncate(staging, 5 * MIB - 1)
        self.invoke("download-lost")
        self.assertEqual(self.destination.read_bytes(), self.data)

    def test_missing_download_receipt_resets_stale_confirmed_bytes(self):
        self.start_download()
        staging, = self.tasks.glob(".ft-*.part")
        database, = self.tasks.glob("*/file-transfer.db")
        # 只删回执，保留已下载的内容和旧汇总进度，检验恢复时能否消除重复计数。
        with closing(sqlite3.connect(str(database))) as db, db:
            removed = db.execute("DELETE FROM transfer_parts WHERE task_id='task-A' AND part_no=1")
            self.assertEqual(removed.rowcount, 1)
            row = db.execute("SELECT confirmed_bytes FROM transfer_tasks WHERE task_id='task-A'").fetchone()
            self.assertEqual(row, (5 * MIB,))
        self.assertEqual(staging.read_bytes(), self.data[:5 * MIB])
        self.invoke("download-lost")
        self.assertEqual(self.destination.read_bytes(), self.data)

    def test_existing_download_destination_survives_restart(self):
        self.start_download()
        self.destination.write_bytes(b"existing")
        self.invoke("download-occupied")
        self.assertEqual(self.destination.read_bytes(), b"existing")

    def test_lost_temporary_file_forces_fresh_download(self):
        self.start_download()
        (staging,) = self.tasks.glob(".ft-*.part")
        staging.unlink()
        self.invoke("download-lost")
        self.assertEqual(self.destination.read_bytes(), self.data)

    def test_file_created_during_last_range_is_never_overwritten(self):
        self.start_download()
        self.invoke("download-race")
        self.assertEqual(self.destination.read_bytes(), b"competing")

    def test_download_never_splices_two_versions(self):
        self.start_download()
        self.change_byte(self.object, 0)
        self.invoke("download-changed")
        self.assertFalse(self.destination.exists())


if __name__ == "__main__":
    unittest.main()
