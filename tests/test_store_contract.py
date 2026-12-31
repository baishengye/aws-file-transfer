"""在临时进程中用纯 C 调用方验证共享任务库。"""
from contextlib import closing
import os
from pathlib import Path
import sqlite3
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]

# 保留只支持上传的旧表结构，避免测试数据随当前适配器一同变化。
V1_DATABASE = """
PRAGMA application_id = 0x46545331;
PRAGMA user_version = 1;
CREATE TABLE transfer_tasks(
    task_id TEXT PRIMARY KEY NOT NULL,
    resource_id TEXT NOT NULL,
    upload_id TEXT NOT NULL DEFAULT '',
    result TEXT NOT NULL DEFAULT '',
    total_bytes INTEGER NOT NULL CHECK(total_bytes > 0),
    part_bytes INTEGER NOT NULL CHECK(part_bytes > 0),
    confirmed_bytes INTEGER NOT NULL DEFAULT 0 CHECK(confirmed_bytes BETWEEN 0 AND total_bytes),
    intent INTEGER NOT NULL DEFAULT 0 CHECK(intent IN (0,1,2)),
    run_epoch INTEGER NOT NULL DEFAULT 1 CHECK(run_epoch > 0),
    phase INTEGER NOT NULL DEFAULT 0 CHECK(phase IN (0,1,2)),
    pending_ack INTEGER NOT NULL DEFAULT 0 CHECK(pending_ack IN (0,1))
) STRICT;
CREATE TABLE transfer_parts(
    task_id TEXT NOT NULL REFERENCES transfer_tasks(task_id) ON DELETE CASCADE,
    part_no INTEGER NOT NULL CHECK(part_no BETWEEN 1 AND 4294967295),
    length INTEGER NOT NULL CHECK(length > 0),
    etag TEXT NOT NULL,
    PRIMARY KEY(task_id, part_no)
) STRICT;
INSERT INTO transfer_tasks VALUES
    ('legacy-active','active','upload-A','',5243003,5242880,5242880,0,7,0,0),
    ('task-01','object/测试''s file','','result/完成',5243003,5242880,5243003,0,2,2,1);
INSERT INTO transfer_parts VALUES
    ('legacy-active',1,5242880,'"etag-1"'),
    ('task-01',1,5242880,'"etag-1"'),
    ('task-01',2,123,'tail');
"""


class StoreContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        work = ROOT / ".work"
        work.mkdir(exist_ok=True)
        build = tempfile.TemporaryDirectory(prefix="store-contract-", dir=work)
        cls.addClassCleanup(build.cleanup)
        cls.root = Path(build.name).resolve()
        cls.exe = cls.root / "store-contract"
        opts = dict(cwd=cls.root, check=True, env=dict(os.environ, TMPDIR=str(cls.root)), timeout=90)
        includes = ["-I", str(ROOT / "include"), "-I", str(ROOT / "src")]
        subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", *includes,
                        "-c", str(ROOT / "tests/store_contract.c"), "-o", "contract.o"], **opts)
        subprocess.run(["clang++", "-std=c++17", *includes, "contract.o",
                        str(ROOT / "src/api/file_transfer.cpp"),
                        str(ROOT / "src/adapters/sqlite/task_store.cpp"),
                        "-lsqlite3", "-o", str(cls.exe)], **opts)

    def setUp(self):
        self.directory = self.root / self._testMethodName
        self.directory.mkdir(mode=0o700)

    def invoke(self, *actions, path=None):
        for action in actions:
            subprocess.run([str(self.exe), action, str(path or self.directory)],
                           cwd=self.root, timeout=15, check=True)

    def database(self):
        files = list(self.directory.glob("*/file-transfer.db"))
        self.assertEqual(len(files), 1)
        return files[0]

    def sql(self, query):
        # 两个 C 进程之间的全部句柄已关闭，只有此时才能向独立测试库注入故障。
        with closing(sqlite3.connect(str(self.database()))) as db:
            with db:
                return db.execute(query).fetchall()

    def test_durable_waiting_order_pause_and_removal(self):
        self.invoke("queue-save")
        self.assertEqual([r[1] for r in self.sql("PRAGMA table_info(transfer_queue)")],
                         ["seq", "task_id", "direction", "paused"])
        self.assertEqual(self.sql("SELECT * FROM transfer_tasks"), [])
        self.invoke("queue-reopen", "queue-clear")

    def test_legacy_checkpoints_survive_waiting_journal(self):
        self.seed_legacy_store()
        self.invoke("queue-save", "migrated", "queue-reopen", "queue-clear")
        self.assertEqual(self.sql("SELECT count(*) FROM transfer_tasks"), [(2,)])

    def seed_legacy_store(self):
        # v1 样本沿用作用域 a 对应的十六进制目录。
        account = self.directory / "ft-61"
        account.mkdir(mode=0o700)
        with closing(sqlite3.connect(str(account / "file-transfer.db"))) as db:
            db.executescript(V1_DATABASE)

    def assert_rejected_without_changes(self):
        queries = ("PRAGMA application_id", "PRAGMA user_version", "PRAGMA table_info(transfer_tasks)",
                   "SELECT * FROM transfer_tasks ORDER BY task_id",
                   "SELECT * FROM transfer_parts ORDER BY task_id, part_no")
        before = [self.sql(query) for query in queries]
        self.invoke("reject")
        self.assertEqual([self.sql(query) for query in queries], before)

    def test_abi_version_arguments_and_64bit_metadata(self):
        self.invoke("boundaries")
        self.assertEqual(self.sql("PRAGMA user_version"), [(2,)])

    def test_v1_migration_preserves_receipts_and_pending_upload(self):
        self.seed_legacy_store()
        self.invoke("migrated", "recheck")
        self.assertEqual(self.sql("PRAGMA user_version"), [(2,)])
        self.assertEqual(self.sql("SELECT count(*) FROM transfer_parts"), [(3,)])

    def test_v1_receipt_can_be_discarded_without_affecting_other_tasks(self):
        self.seed_legacy_store()
        self.invoke("discard-migrated")
        self.assertEqual(self.sql("PRAGMA user_version"), [(2,)])
        self.assertEqual(self.sql("SELECT confirmed_bytes, run_epoch, upload_id FROM transfer_tasks "
                                  "WHERE task_id='legacy-active'"), [(0, 7, 'upload-A')])
        self.assertEqual(self.sql("SELECT task_id, part_no FROM transfer_parts ORDER BY part_no"),
                         [('task-01', 1), ('task-01', 2)])
        self.invoke("ack")

    def test_v1_migration_rolls_back_partial_schema_changes(self):
        self.seed_legacy_store()
        # 最后一条 ALTER 冲突时，前两列的新增操作也须回滚。
        self.sql("ALTER TABLE transfer_tasks ADD COLUMN temporary_id TEXT DEFAULT 'collision'")
        self.assert_rejected_without_changes()

    def test_foreign_v1_database_is_not_migrated(self):
        self.seed_legacy_store()
        self.sql("PRAGMA application_id = 12345")
        self.assert_rejected_without_changes()

    def test_cross_process_download_repairs_only_middle_range_and_acknowledges(self):
        self.invoke("download-save", "download-resume", "download-ack", "download-recheck")

    def test_publishing_freezes_intent_and_recovers_after_restart(self):
        self.invoke("download-save", "publishing", "published", "download-ack")

    def test_unpublished_download_can_roll_back_and_keep_all_ranges(self):
        self.invoke("download-save", "publishing", "unpublished", "download-ack")

    def test_publishing_requires_each_receipt_even_if_total_is_complete(self):
        self.invoke("download-save")
        self.sql("UPDATE transfer_tasks SET confirmed_bytes = total_bytes")
        self.invoke("publish-missing")

    def test_rollback_preserves_phase_and_epoch_on_write_failure(self):
        self.invoke("download-save", "publishing")
        self.sql("""CREATE TRIGGER reject_rollback AFTER UPDATE OF phase ON transfer_tasks
                    WHEN NEW.phase = 0
                    BEGIN SELECT RAISE(ABORT, 'injected rollback failure'); END""")
        self.invoke("rollback-failed")
        self.sql("DROP TRIGGER reject_rollback")
        self.invoke("unpublished", "download-ack")

    def test_unsent_complete_can_roll_back_without_losing_upload_session(self):
        self.invoke("create", "save", "resume", "rollback-upload", "ack")

    def test_replacing_download_temporary_file_invalidates_epoch_and_receipts(self):
        self.invoke("download-save", "download-reset", "download-empty")

    def test_cross_process_recovery_session_switch_scope_and_ack(self):
        self.invoke("create", "save", "resume", "finish", "ack", "recheck")

    def test_pause_and_terminal_cancel_survive_restarts(self):
        self.invoke("create", "save", "pause", "cancel", "canceled")

    def test_unfinished_is_sorted_scoped_and_disjoint_from_pending_results(self):
        self.invoke("download-save", "download-resume", "mixed", "list-mixed", "download-ack")

    def test_cancelled_upload_cleanup_preserves_history_and_receipts(self):
        self.invoke("create", "save", "pause", "cancel", "clean-upload", "cleaned-upload")
        self.assertEqual(self.sql("PRAGMA user_version"), [(2,)])

    def test_cancelled_download_cleanup_is_retryable_after_storage_failure(self):
        self.invoke("download-save", "cancel-download")
        self.sql("""CREATE TRIGGER reject_cleanup AFTER UPDATE OF temporary_id ON transfer_tasks
                    WHEN NEW.temporary_id = ''
                    BEGIN SELECT RAISE(ABORT, 'injected cleanup failure'); END""")
        self.invoke("cleanup-failed")
        self.sql("DROP TRIGGER reject_cleanup")
        self.invoke("clean-download", "cleaned-download")

    def test_tail_discard_is_idempotent_and_allows_replacement_after_reopen(self):
        self.invoke("create", "save", "discard-tail", "replace-tail")

    def test_discard_rolls_back_receipt_when_progress_update_fails(self):
        self.invoke("create", "save")
        self.sql("""CREATE TRIGGER reject_decrease BEFORE UPDATE OF confirmed_bytes ON transfer_tasks
                    WHEN NEW.confirmed_bytes < OLD.confirmed_bytes
                    BEGIN SELECT RAISE(ABORT, 'injected counter failure'); END""")
        self.invoke("discard-rollback")
        self.sql("DROP TRIGGER reject_decrease")
        self.invoke("discard-tail", "replace-tail")

    def test_receipt_and_total_rollback_together_on_storage_error(self):
        self.invoke("create")
        self.sql("""CREATE TRIGGER inject_failure BEFORE UPDATE OF confirmed_bytes ON transfer_tasks
                    BEGIN SELECT RAISE(ABORT, 'test write failure'); END""")
        self.invoke("rollback")
        self.sql("DROP TRIGGER inject_failure")
        self.assertEqual(self.sql("SELECT count(*) FROM transfer_parts"), [(0,)])
        self.assertEqual(self.sql("SELECT confirmed_bytes FROM transfer_tasks"), [(0,)])
        self.invoke("save")

    def test_finalizing_rejects_missing_receipt_even_if_total_looks_complete(self):
        self.invoke("create", "save")
        self.sql("UPDATE transfer_tasks SET confirmed_bytes = total_bytes")
        self.invoke("missing")

    def test_unknown_schema_is_rejected_without_changing_data(self):
        self.invoke("create", "save")
        self.sql("PRAGMA user_version = 999")
        self.invoke("reject")
        self.assertEqual(self.sql("PRAGMA user_version"), [(999,)])
        self.assertEqual(self.sql("SELECT confirmed_bytes FROM transfer_tasks"), [(5242880,)])

    def test_foreign_database_is_never_adopted(self):
        self.invoke("create")
        self.sql("PRAGMA application_id = 12345")
        self.invoke("reject")
        self.assertEqual(self.sql("PRAGMA application_id"), [(12345,)])

    def test_symlink_directory_and_database_are_rejected(self):
        self.invoke("create", "save")
        link = self.root / "directory-link"
        link.symlink_to(self.directory, target_is_directory=True)
        self.invoke("reject", path=link)
        db = self.database()
        real = db.rename(self.root / "real.db")
        db.symlink_to(real)
        self.invoke("reject")
        self.assertTrue(db.is_symlink())
        db.unlink()
        real.rename(db)
        self.invoke("resume")


if __name__ == "__main__":
    unittest.main()
