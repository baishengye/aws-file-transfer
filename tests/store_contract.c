/* 按 C 语言编译。每次启动均模拟一个全新的工作进程。 */
#include "file_transfer.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(FT_ABI_VERSION == 1, "update the C contract for a new ABI");
_Static_assert(sizeof(ft_status) == 4, "status width");
_Static_assert(FT_UPLOAD == 0 && FT_DOWNLOAD == 1, "stable direction values");

/* 首版结构布局保留到末尾的对齐填充，用来验证旧调用方兼容性。 */
typedef struct {
    uint32_t struct_size, abi_version;
    const char *resource_id, *upload_id, *result_id;
    uint64_t size_bytes, part_bytes, confirmed_bytes, epoch;
    uint32_t intent, phase, pending_ack;
} upload_only_view;

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #expr); \
        exit(EXIT_FAILURE); \
    } \
} while (0)
#define EXPECT(expr, expected) do { \
    ft_status actual = (expr); \
    if (actual != (expected)) { \
        fprintf(stderr, "%s:%d: %s returned %d, expected %s\n", \
                __FILE__, __LINE__, #expr, (int)actual, #expected); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

static const char TASK[] = "task-01";
static const char RESOURCE[] = "object/测试's file";
static const char SESSION[] = "upload-A";
static const char NEW_SESSION[] = "upload-B";
static const char TAG[] = "\"etag-1\"";
static const char RESULT[] = "result/完成";
static const char VERSION[] = "\"source-v1\"";
static const char TEMP[] = "temporary-A";
static const char REPLACEMENT[] = "temporary-B";
enum { PART = 5 * 1024 * 1024, TAIL = 123, TOTAL = PART + TAIL,
       RANGE_TAIL = 3 * 1024 * 1024, DOWNLOAD_BYTES = 2 * PART + RANGE_TAIL };

static ft_task_view view(ft_store *db) {
    ft_task_view v = {.struct_size = sizeof(v), .abi_version = FT_ABI_VERSION};
    EXPECT(ft_store_get(db, TASK, &v), FT_OK);
    CHECK(v.struct_size == sizeof(v) && v.abi_version == FT_ABI_VERSION);
    return v;
}

static void check_pending(ft_store *db, uint32_t expected) {
    const char *const *tasks = NULL;
    uint32_t count = UINT32_MAX;
    EXPECT(ft_store_pending(db, &tasks, &count), FT_OK);
    CHECK(count == expected);
    if (expected) CHECK(tasks && tasks[0] && !strcmp(tasks[0], TASK));
}

static void check_unfinished(ft_store *db, const char *const *expected, uint32_t size) {
    const char *sentinel = "invalid";
    const char *const *tasks = &sentinel;
    uint32_t count = UINT32_MAX;
    EXPECT(ft_store_unfinished(db, &tasks, &count), FT_OK);
    CHECK(count == size && (size ? tasks != NULL : tasks == NULL));
    for (uint32_t i = 0; i < size; ++i) CHECK(tasks[i] && !strcmp(tasks[i], expected[i]));
}

static void check_first_part(ft_store *db, int present) {
    uint64_t length = UINT64_MAX;
    const char *etag = "sentinel";
    EXPECT(ft_store_get_part(db, TASK, 1, &length, &etag), present ? FT_OK : FT_NOT_FOUND);
    if (present) CHECK(length == PART && etag && !strcmp(etag, TAG));
    else CHECK(length == 0 && etag == NULL);
}

static void boundaries(ft_store *db, const char *path) {
    ft_store *bad = db;
    EXPECT(ft_store_open(NULL, "a", &bad), FT_INVALID);
    CHECK(bad == NULL);
    EXPECT(ft_store_open(path, NULL, &bad), FT_INVALID);
    EXPECT(ft_store_open(path, "", &bad), FT_INVALID);
    EXPECT(ft_store_open(".", "a", &bad), FT_INVALID);
    EXPECT(ft_store_open(path, "a", NULL), FT_INVALID);
    ft_store_close(NULL);

    ft_task_view v = {.struct_size = sizeof(v), .abi_version = FT_ABI_VERSION};
    CHECK(ft_abi_version() == FT_ABI_VERSION);
    EXPECT(ft_store_get(NULL, TASK, &v), FT_INVALID);
    EXPECT(ft_store_get(db, NULL, &v), FT_INVALID);
    EXPECT(ft_store_get(db, TASK, NULL), FT_INVALID);
    EXPECT(ft_store_get(db, TASK, &v), FT_NOT_FOUND);
    EXPECT(ft_store_create_upload(NULL, TASK, RESOURCE, TOTAL, PART), FT_INVALID);
    EXPECT(ft_store_create_upload(db, NULL, RESOURCE, TOTAL, PART), FT_INVALID);
    EXPECT(ft_store_create_upload(db, "", RESOURCE, TOTAL, PART), FT_INVALID);
    EXPECT(ft_store_create_upload(db, TASK, NULL, TOTAL, PART), FT_INVALID);
    EXPECT(ft_store_create_upload(db, TASK, "", TOTAL, PART), FT_INVALID);
    EXPECT(ft_store_create_upload(db, TASK, RESOURCE, 0, PART), FT_INVALID);
    EXPECT(ft_store_create_upload(db, TASK, RESOURCE, TOTAL, 0), FT_INVALID);
    EXPECT(ft_store_create_upload(db, TASK, RESOURCE, UINT64_MAX, PART), FT_INVALID);
    EXPECT(ft_store_create_upload(db, TASK, RESOURCE, 1ULL << 33, PART), FT_OK);
    v.struct_size = sizeof(v) - 1;
    EXPECT(ft_store_get(db, TASK, &v), FT_INVALID);
    v.struct_size = offsetof(ft_task_view, direction) - 1;
    EXPECT(ft_store_get(db, TASK, &v), FT_INVALID);
    memset(&v, 0xa5, sizeof(v));
    v.struct_size = sizeof(upload_only_view);
    v.abi_version = FT_ABI_VERSION;
    EXPECT(ft_store_get(db, TASK, &v), FT_OK);
    CHECK(v.struct_size == sizeof(upload_only_view));
    CHECK(v.size_bytes == (1ULL << 33) && v.epoch == 1 && !v.pending_ack);
    for (size_t i = sizeof(upload_only_view); i < sizeof(v); i++)
        CHECK(((const unsigned char *)&v)[i] == 0xa5);
    v.struct_size = sizeof(v);
    v.abi_version++;
    EXPECT(ft_store_get(db, TASK, &v), FT_INVALID);
    CHECK(view(db).size_bytes == (1ULL << 33));
    EXPECT(ft_store_change(db, TASK, 1, UINT32_MAX), FT_INVALID);
    EXPECT(ft_store_reopen(NULL, TASK, 1), FT_INVALID);
    EXPECT(ft_store_bind_upload(db, TASK, 1, NULL), FT_INVALID);
    EXPECT(ft_store_commit_part(db, TASK, 1, NULL, 1, PART, TAG), FT_INVALID);
    EXPECT(ft_store_commit_part(db, TASK, 1, SESSION, 1, PART, NULL), FT_INVALID);
    EXPECT(ft_store_discard_part(NULL, TASK, 1, SESSION, 1), FT_INVALID);
    EXPECT(ft_store_discard_part(db, NULL, 1, SESSION, 1), FT_INVALID);
    EXPECT(ft_store_discard_part(db, TASK, 1, NULL, 1), FT_INVALID);
    EXPECT(ft_store_discard_part(db, TASK, 1, "", 1), FT_INVALID);
    EXPECT(ft_store_finalizing(db, TASK, 1, NULL), FT_INVALID);
    EXPECT(ft_store_publishing(db, TASK, 1, NULL, TEMP), FT_INVALID);
    EXPECT(ft_store_publishing(db, TASK, 1, VERSION, NULL), FT_INVALID);
    EXPECT(ft_store_rollback_finalizing(db, TASK, 1, NULL), FT_INVALID);
    EXPECT(ft_store_rollback_finalizing(db, TASK, 1, ""), FT_INVALID);
    EXPECT(ft_store_finish(db, TASK, 1, SESSION, NULL), FT_INVALID);
    EXPECT(ft_store_finish(db, TASK, 1, NULL, RESULT), FT_INVALID);
    EXPECT(ft_store_acknowledge(db, NULL), FT_INVALID);
    uint64_t length;
    const char *tag;
    EXPECT(ft_store_get_part(db, TASK, 0, &length, &tag), FT_INVALID);
    EXPECT(ft_store_get_part(db, TASK, 1, NULL, &tag), FT_INVALID);
    EXPECT(ft_store_get_part(db, TASK, 1, &length, NULL), FT_INVALID);
    const char *const *tasks;
    uint32_t count;
    EXPECT(ft_store_pending(db, NULL, &count), FT_INVALID);
    EXPECT(ft_store_pending(db, &tasks, NULL), FT_INVALID);
    EXPECT(ft_store_unfinished(NULL, &tasks, &count), FT_INVALID);
    EXPECT(ft_store_unfinished(db, NULL, &count), FT_INVALID);
    EXPECT(ft_store_unfinished(db, &tasks, NULL), FT_INVALID);
    EXPECT(ft_store_mark_cleaned(NULL, TASK, 1), FT_INVALID);
    EXPECT(ft_store_mark_cleaned(db, NULL, 1), FT_INVALID);
    EXPECT(ft_store_mark_cleaned(db, "", 1), FT_INVALID);
    EXPECT(ft_store_mark_cleaned(db, "missing", 1), FT_CONFLICT);
    EXPECT(ft_store_create_download(db, TASK, RESOURCE, TOTAL, PART, NULL, TEMP), FT_INVALID);
    EXPECT(ft_store_create_download(db, TASK, RESOURCE, TOTAL, PART, VERSION, NULL), FT_INVALID);
    EXPECT(ft_store_reset_download(db, TASK, 1, NULL), FT_INVALID);
    EXPECT(ft_store_commit_range(db, TASK, 1, NULL, TEMP, 1, PART), FT_INVALID);
    EXPECT(ft_store_commit_range(db, TASK, 1, VERSION, NULL, 1, PART), FT_INVALID);
    EXPECT(ft_store_finish_download(db, TASK, 1, NULL, TEMP, RESULT), FT_INVALID);
    EXPECT(ft_store_finish_download(db, TASK, 1, VERSION, NULL, RESULT), FT_INVALID);
    EXPECT(ft_store_finish_download(db, TASK, 1, VERSION, TEMP, NULL), FT_INVALID);
}

static void create(ft_store *db) {
    EXPECT(ft_store_create_upload(db, TASK, RESOURCE, TOTAL, PART), FT_OK);
    EXPECT(ft_store_create_upload(db, TASK, "other", PART, PART), FT_CONFLICT);
    ft_task_view v = view(db);
    CHECK(v.direction == FT_UPLOAD);
    CHECK(v.intent == FT_RUN && v.epoch == 1 && v.phase == FT_ACTIVE);
    CHECK(!v.pending_ack && !v.confirmed_bytes && !strcmp(v.resource_id, RESOURCE));
    EXPECT(ft_store_bind_upload(db, TASK, 1, SESSION), FT_OK);
    EXPECT(ft_store_create_download(db, TASK, RESOURCE, TOTAL, PART, VERSION, TEMP), FT_CONFLICT);
    EXPECT(ft_store_reset_download(db, TASK, 1, TEMP), FT_CONFLICT);
    EXPECT(ft_store_commit_range(db, TASK, 1, VERSION, TEMP, 1, PART), FT_CONFLICT);
    EXPECT(ft_store_publishing(db, TASK, 1, VERSION, TEMP), FT_CONFLICT);
    EXPECT(ft_store_rollback_finalizing(db, TASK, 1, SESSION), FT_CONFLICT);
    EXPECT(ft_store_finish_download(db, TASK, 1, VERSION, TEMP, RESULT), FT_CONFLICT);
}

static void save_first(ft_store *db) {
    EXPECT(ft_store_commit_part(db, TASK, 1, SESSION, 0, PART, TAG), FT_CONFLICT);
    EXPECT(ft_store_commit_part(db, TASK, 1, SESSION, 3, PART, TAG), FT_CONFLICT);
    EXPECT(ft_store_commit_part(db, TASK, 1, SESSION, 2, PART, TAG), FT_CONFLICT);
    EXPECT(ft_store_commit_part(db, TASK, 1, SESSION, 1, PART, TAG), FT_OK);
    EXPECT(ft_store_commit_part(db, TASK, 1, SESSION, 1, PART, TAG), FT_OK);
    EXPECT(ft_store_commit_part(db, TASK, 1, SESSION, 1, PART, "different"), FT_CONFLICT);
    EXPECT(ft_store_bind_upload(db, TASK, 1, SESSION), FT_OK);
    CHECK(view(db).confirmed_bytes == PART);
    check_first_part(db, 1);
    EXPECT(ft_store_finalizing(db, TASK, 1, SESSION), FT_CONFLICT);
    EXPECT(ft_store_finish(db, TASK, 1, SESSION, RESULT), FT_CONFLICT);
    EXPECT(ft_store_acknowledge(db, TASK), FT_CONFLICT);
    check_pending(db, 0);
}

static void discard_tail(ft_store *db) {
    EXPECT(ft_store_commit_part(db, TASK, 1, SESSION, 2, TAIL, "old"), FT_OK);
    EXPECT(ft_store_discard_part(db, "missing", 1, SESSION, 1), FT_CONFLICT);
    EXPECT(ft_store_discard_part(db, TASK, 1, SESSION, 0), FT_CONFLICT);
    EXPECT(ft_store_discard_part(db, TASK, 1, SESSION, 3), FT_CONFLICT);
    EXPECT(ft_store_discard_part(db, TASK, 1, NEW_SESSION, 2), FT_CONFLICT);
    EXPECT(ft_store_discard_part(db, TASK, 2, SESSION, 2), FT_CONFLICT);
    CHECK(view(db).confirmed_bytes == TOTAL);
    EXPECT(ft_store_discard_part(db, TASK, 1, SESSION, 2), FT_OK);
    EXPECT(ft_store_discard_part(db, TASK, 1, SESSION, 2), FT_OK);
    CHECK(view(db).confirmed_bytes == PART);
    check_first_part(db, 1);
    EXPECT(ft_store_finalizing(db, TASK, 1, SESSION), FT_CONFLICT);
}

static void replace_tail(ft_store *db) {
    uint64_t length = 0;
    const char *etag = NULL;
    EXPECT(ft_store_get_part(db, TASK, 2, &length, &etag), FT_NOT_FOUND);
    CHECK(view(db).confirmed_bytes == PART);
    EXPECT(ft_store_commit_part(db, TASK, 1, SESSION, 2, TAIL, "new"), FT_OK);
    EXPECT(ft_store_get_part(db, TASK, 2, &length, &etag), FT_OK);
    CHECK(length == TAIL && !strcmp(etag, "new"));
    CHECK(view(db).confirmed_bytes == TOTAL);
    EXPECT(ft_store_finalizing(db, TASK, 1, SESSION), FT_OK);
}

static void resume(ft_store *db) {
    ft_task_view v = view(db);
    CHECK(!strcmp(v.resource_id, RESOURCE) && !strcmp(v.upload_id, SESSION));
    CHECK(v.size_bytes == TOTAL && v.part_bytes == PART && v.confirmed_bytes == PART);
    CHECK(v.epoch == 1 && v.phase == FT_ACTIVE && v.intent == FT_RUN);
    check_first_part(db, 1);
    EXPECT(ft_store_reopen(db, TASK, 1), FT_OK);
    CHECK(view(db).epoch == 2);
    EXPECT(ft_store_reopen(db, TASK, 1), FT_CONFLICT);
    EXPECT(ft_store_change(db, TASK, 1, FT_PAUSE), FT_CONFLICT);
    EXPECT(ft_store_bind_upload(db, TASK, 1, NEW_SESSION), FT_CONFLICT);
    EXPECT(ft_store_commit_part(db, TASK, 1, SESSION, 2, TAIL, "tail"), FT_CONFLICT);
    EXPECT(ft_store_discard_part(db, TASK, 1, SESSION, 1), FT_CONFLICT);
    CHECK(view(db).confirmed_bytes == PART);
    EXPECT(ft_store_bind_upload(db, TASK, 2, NEW_SESSION), FT_OK);
    CHECK(view(db).confirmed_bytes == 0);
    check_first_part(db, 0);
    EXPECT(ft_store_commit_part(db, TASK, 2, SESSION, 1, PART, TAG), FT_CONFLICT);
    EXPECT(ft_store_commit_part(db, TASK, 2, NEW_SESSION, 2, TAIL, "tail"), FT_OK);
    CHECK(view(db).confirmed_bytes == TAIL);
    EXPECT(ft_store_finalizing(db, TASK, 2, NEW_SESSION), FT_CONFLICT);
    EXPECT(ft_store_commit_part(db, TASK, 2, NEW_SESSION, 1, PART, TAG), FT_OK);
    CHECK(view(db).confirmed_bytes == TOTAL);
    EXPECT(ft_store_finalizing(db, TASK, 1, NEW_SESSION), FT_CONFLICT);
    EXPECT(ft_store_finalizing(db, TASK, 2, SESSION), FT_CONFLICT);
    EXPECT(ft_store_finalizing(db, TASK, 2, NEW_SESSION), FT_OK);
    EXPECT(ft_store_discard_part(db, TASK, 2, NEW_SESSION, 1), FT_CONFLICT);
    check_first_part(db, 1);
    EXPECT(ft_store_change(db, TASK, 2, FT_CANCEL), FT_CONFLICT);
    check_pending(db, 0);
}

static void finish(ft_store *db) {
    ft_task_view v = view(db);
    CHECK(v.phase == FT_FINALIZING && !v.pending_ack && !strcmp(v.upload_id, NEW_SESSION));
    check_unfinished(db, (const char *[]){TASK}, 1);
    EXPECT(ft_store_mark_cleaned(db, TASK, 2), FT_CONFLICT);
    EXPECT(ft_store_finish(db, TASK, 1, NEW_SESSION, RESULT), FT_CONFLICT);
    EXPECT(ft_store_finish(db, TASK, 2, SESSION, RESULT), FT_CONFLICT);
    EXPECT(ft_store_finish(db, TASK, 2, NEW_SESSION, RESULT), FT_OK);
    EXPECT(ft_store_discard_part(db, TASK, 2, NEW_SESSION, 1), FT_CONFLICT);
    EXPECT(ft_store_finish(db, TASK, 2, NEW_SESSION, "other"), FT_CONFLICT);
    check_pending(db, 1);
}

/* 合并请求确定尚未发出。重试沿用原会话和全部回执，旧代次无法误报合并成功。 */
static void rollback_upload(ft_store *db) {
    EXPECT(ft_store_rollback_finalizing(db, TASK, 1, NEW_SESSION), FT_CONFLICT);
    EXPECT(ft_store_rollback_finalizing(db, TASK, 2, SESSION), FT_CONFLICT);
    EXPECT(ft_store_rollback_finalizing(db, TASK, 2, NEW_SESSION), FT_OK);
    ft_task_view v = view(db);
    CHECK(v.phase == FT_ACTIVE && v.epoch == 3 && v.confirmed_bytes == TOTAL);
    CHECK(!strcmp(v.upload_id, NEW_SESSION) && !v.pending_ack);
    EXPECT(ft_store_rollback_finalizing(db, TASK, 3, NEW_SESSION), FT_CONFLICT);
    EXPECT(ft_store_finalizing(db, TASK, 3, NEW_SESSION), FT_OK);
    EXPECT(ft_store_finish(db, TASK, 2, NEW_SESSION, RESULT), FT_CONFLICT);
    EXPECT(ft_store_finish(db, TASK, 3, NEW_SESSION, RESULT), FT_OK);
    EXPECT(ft_store_rollback_finalizing(db, TASK, 3, NEW_SESSION), FT_CONFLICT);
    check_pending(db, 1);
}

static void completed(ft_store *db, uint32_t direction, uint32_t pending) {
    ft_task_view v = view(db);
    CHECK(v.phase == FT_SUCCEEDED && v.direction == direction && v.pending_ack == pending);
    CHECK(v.confirmed_bytes == (direction == FT_UPLOAD ? TOTAL : DOWNLOAD_BYTES));
    CHECK(!strcmp(v.result_id, RESULT) && !strcmp(v.resource_id, RESOURCE) && !*v.upload_id);
    EXPECT(ft_store_mark_cleaned(db, TASK, v.epoch), FT_CONFLICT);
    check_pending(db, pending);
    EXPECT(ft_store_acknowledge(db, TASK), FT_OK);
    EXPECT(ft_store_acknowledge(db, TASK), FT_OK);
    check_pending(db, 0);
    CHECK(!view(db).pending_ack);
}

static void isolated(const char *path) {
    ft_store *other = NULL;
    EXPECT(ft_store_open(path, "b", &other), FT_OK);
    ft_task_view v = {.struct_size = sizeof(v), .abi_version = FT_ABI_VERSION};
    EXPECT(ft_store_get(other, TASK, &v), FT_NOT_FOUND);
    check_first_part(other, 0);
    check_pending(other, 0);
    check_unfinished(other, NULL, 0);
    EXPECT(ft_store_create_upload(other, TASK, "separate", TOTAL, PART), FT_OK);
    check_unfinished(other, (const char *[]){TASK}, 1);
    CHECK(!strcmp(view(other).resource_id, "separate"));
    EXPECT(ft_store_acknowledge(other, TASK), FT_CONFLICT);
    ft_store_close(other);
}

static void resume_then_cancel(ft_store *db) {
    ft_task_view v = view(db);
    CHECK(v.intent == FT_PAUSE && v.epoch == 2 && v.confirmed_bytes == PART);
    EXPECT(ft_store_reopen(db, TASK, 2), FT_CONFLICT);
    EXPECT(ft_store_discard_part(db, TASK, 2, SESSION, 1), FT_CONFLICT);
    EXPECT(ft_store_commit_part(db, TASK, 1, SESSION, 2, TAIL, "tail"), FT_CONFLICT);
    EXPECT(ft_store_commit_part(db, TASK, 2, SESSION, 2, TAIL, "tail"), FT_CONFLICT);
    EXPECT(ft_store_change(db, TASK, 2, FT_RUN), FT_OK);
    v = view(db);
    CHECK(v.intent == FT_RUN && v.epoch == 3 && v.confirmed_bytes == PART);
    EXPECT(ft_store_change(db, TASK, 3, FT_CANCEL), FT_OK);
}

static void canceled(ft_store *db) {
    ft_task_view v = view(db);
    CHECK(v.intent == FT_CANCEL && v.epoch == 4 && v.confirmed_bytes == PART);
    EXPECT(ft_store_reopen(db, TASK, 4), FT_CONFLICT);
    EXPECT(ft_store_discard_part(db, TASK, 4, SESSION, 1), FT_CONFLICT);
    check_first_part(db, 1);
    EXPECT(ft_store_change(db, TASK, 4, FT_RUN), FT_CONFLICT);
    EXPECT(ft_store_commit_part(db, TASK, 3, SESSION, 2, TAIL, "tail"), FT_CONFLICT);
    EXPECT(ft_store_commit_part(db, TASK, 4, SESSION, 2, TAIL, "tail"), FT_CONFLICT);
    check_pending(db, 0);
}

static void migrated(ft_store *db) {
    ft_task_view v = {.struct_size = sizeof(v), .abi_version = FT_ABI_VERSION};
    EXPECT(ft_store_get(db, "legacy-active", &v), FT_OK);
    CHECK(v.direction == FT_UPLOAD && !*v.object_version && !*v.temporary_id);
    CHECK(v.epoch == 7 && v.intent == FT_RUN && v.phase == FT_ACTIVE);
    CHECK(v.confirmed_bytes == PART && !strcmp(v.upload_id, SESSION));
    uint64_t length;
    const char *etag;
    EXPECT(ft_store_get_part(db, "legacy-active", 1, &length, &etag), FT_OK);
    CHECK(length == PART && !strcmp(etag, TAG));
    check_unfinished(db, (const char *[]){"legacy-active"}, 1);
    completed(db, FT_UPLOAD, 1);
}

static void check_ranges(ft_store *db, uint64_t epoch, const char *temporary, int has_outer) {
    ft_task_view v = view(db);
    CHECK(v.direction == FT_DOWNLOAD && v.phase == FT_ACTIVE && v.epoch == epoch);
    CHECK(!strcmp(v.object_version, VERSION) && !strcmp(v.temporary_id, temporary));
    CHECK(v.size_bytes == DOWNLOAD_BYTES && v.part_bytes == PART && !*v.upload_id);
    CHECK(v.confirmed_bytes == (has_outer ? PART + RANGE_TAIL : 0));
    for (uint32_t n = 1; n <= 3; n++) {
        uint64_t length = UINT64_MAX;
        const char *etag = "sentinel";
        int present = has_outer && n != 2;
        EXPECT(ft_store_get_part(db, TASK, n, &length, &etag), present ? FT_OK : FT_NOT_FOUND);
        if (present) {
            CHECK(length == (n == 3 ? RANGE_TAIL : PART));
            CHECK(etag && !strcmp(etag, VERSION));
        } else CHECK(!length && !etag);
    }
}

static void download_save(ft_store *db) {
    EXPECT(ft_store_create_download(db, TASK, RESOURCE, DOWNLOAD_BYTES, PART, VERSION, TEMP), FT_OK);
    EXPECT(ft_store_create_upload(db, TASK, RESOURCE, DOWNLOAD_BYTES, PART), FT_CONFLICT);
    EXPECT(ft_store_bind_upload(db, TASK, 1, SESSION), FT_CONFLICT);
    EXPECT(ft_store_commit_part(db, TASK, 1, SESSION, 1, PART, TAG), FT_CONFLICT);
    EXPECT(ft_store_finalizing(db, TASK, 1, SESSION), FT_CONFLICT);
    EXPECT(ft_store_finish(db, TASK, 1, SESSION, RESULT), FT_CONFLICT);
    EXPECT(ft_store_commit_range(db, TASK, 1, VERSION, TEMP, 4, PART), FT_CONFLICT);
    EXPECT(ft_store_commit_range(db, TASK, 1, VERSION, TEMP, 3, PART), FT_CONFLICT);
    EXPECT(ft_store_commit_range(db, TASK, 1, VERSION, TEMP, 3, RANGE_TAIL), FT_OK);
    EXPECT(ft_store_commit_range(db, TASK, 1, VERSION, TEMP, 1, PART), FT_OK);
    EXPECT(ft_store_discard_part(db, TASK, 1, VERSION, 1), FT_CONFLICT);
    EXPECT(ft_store_commit_range(db, TASK, 1, VERSION, TEMP, 3, RANGE_TAIL), FT_OK);
    check_ranges(db, 1, TEMP, 1);
    EXPECT(ft_store_publishing(db, TASK, 1, VERSION, TEMP), FT_CONFLICT);
    EXPECT(ft_store_finish_download(db, TASK, 1, VERSION, TEMP, RESULT), FT_CONFLICT);
    check_pending(db, 0);
}

static void download_resume(ft_store *db) {
    check_ranges(db, 1, TEMP, 1);
    EXPECT(ft_store_reopen(db, TASK, 1), FT_OK);
    EXPECT(ft_store_commit_range(db, TASK, 1, VERSION, TEMP, 2, PART), FT_CONFLICT);
    EXPECT(ft_store_commit_range(db, TASK, 2, "changed", TEMP, 2, PART), FT_CONFLICT);
    EXPECT(ft_store_commit_range(db, TASK, 2, VERSION, REPLACEMENT, 2, PART), FT_CONFLICT);
    check_ranges(db, 2, TEMP, 1);
    EXPECT(ft_store_commit_range(db, TASK, 2, VERSION, TEMP, 2, PART), FT_OK);
    EXPECT(ft_store_commit_range(db, TASK, 2, VERSION, TEMP, 2, PART), FT_OK);
    CHECK(view(db).confirmed_bytes == DOWNLOAD_BYTES);
    EXPECT(ft_store_finish_download(db, TASK, 1, VERSION, TEMP, RESULT), FT_CONFLICT);
    EXPECT(ft_store_finish_download(db, TASK, 2, "changed", TEMP, RESULT), FT_CONFLICT);
    EXPECT(ft_store_finish_download(db, TASK, 2, VERSION, REPLACEMENT, RESULT), FT_CONFLICT);
    check_pending(db, 0);
    EXPECT(ft_store_finish_download(db, TASK, 2, VERSION, TEMP, RESULT), FT_OK);
    EXPECT(ft_store_reset_download(db, TASK, 2, REPLACEMENT), FT_CONFLICT);
    check_pending(db, 1);
}

static void prepare_publication(ft_store *db) {
    EXPECT(ft_store_commit_range(db, TASK, 1, VERSION, TEMP, 2, PART), FT_OK);
    EXPECT(ft_store_publishing(db, TASK, 2, VERSION, TEMP), FT_CONFLICT);
    EXPECT(ft_store_publishing(db, TASK, 1, "other", TEMP), FT_CONFLICT);
    EXPECT(ft_store_publishing(db, TASK, 1, VERSION, REPLACEMENT), FT_CONFLICT);
    EXPECT(ft_store_change(db, TASK, 1, FT_PAUSE), FT_OK);
    EXPECT(ft_store_publishing(db, TASK, 2, VERSION, TEMP), FT_CONFLICT);
    EXPECT(ft_store_change(db, TASK, 2, FT_RUN), FT_OK);
    EXPECT(ft_store_publishing(db, TASK, 3, VERSION, TEMP), FT_OK);
    EXPECT(ft_store_publishing(db, TASK, 3, VERSION, TEMP), FT_CONFLICT);
    EXPECT(ft_store_reopen(db, TASK, 3), FT_CONFLICT);
    EXPECT(ft_store_change(db, TASK, 3, FT_PAUSE), FT_CONFLICT);
    EXPECT(ft_store_change(db, TASK, 3, FT_CANCEL), FT_CONFLICT);
    EXPECT(ft_store_reset_download(db, TASK, 3, REPLACEMENT), FT_CONFLICT);
    EXPECT(ft_store_commit_range(db, TASK, 3, VERSION, TEMP, 1, PART), FT_CONFLICT);
    check_pending(db, 0);
}

/* 发布意图跨进程保留。只有核实文件尚未发布，才能选择回退分支。 */
static void complete_publication(ft_store *db, int rollback) {
    ft_task_view v = view(db);
    CHECK(v.phase == FT_FINALIZING && v.intent == FT_RUN && v.epoch == 3);
    CHECK(v.confirmed_bytes == DOWNLOAD_BYTES && !v.pending_ack);
    check_unfinished(db, (const char *[]){TASK}, 1);
    EXPECT(ft_store_mark_cleaned(db, TASK, 3), FT_CONFLICT);
    EXPECT(ft_store_rollback_finalizing(db, TASK, 2, TEMP), FT_CONFLICT);
    EXPECT(ft_store_rollback_finalizing(db, TASK, 3, VERSION), FT_CONFLICT);
    EXPECT(ft_store_finish_download(db, TASK, 3, VERSION, REPLACEMENT, RESULT), FT_CONFLICT);
    EXPECT(ft_store_finish_download(db, TASK, 3, "changed", TEMP, RESULT), FT_CONFLICT);
    uint64_t epoch = 3;
    if (rollback) {
        EXPECT(ft_store_rollback_finalizing(db, TASK, 3, TEMP), FT_OK);
        v = view(db);
        CHECK(v.phase == FT_ACTIVE && v.epoch == 4 && v.confirmed_bytes == DOWNLOAD_BYTES);
        CHECK(!strcmp(v.temporary_id, TEMP) && !strcmp(v.object_version, VERSION));
        EXPECT(ft_store_finish_download(db, TASK, 3, VERSION, TEMP, RESULT), FT_CONFLICT);
        epoch = v.epoch;
        EXPECT(ft_store_publishing(db, TASK, epoch, VERSION, TEMP), FT_OK);
    }
    EXPECT(ft_store_finish_download(db, TASK, epoch, VERSION, TEMP, RESULT), FT_OK);
    EXPECT(ft_store_rollback_finalizing(db, TASK, epoch, TEMP), FT_CONFLICT);
    check_pending(db, 1);
    check_unfinished(db, NULL, 0);
}

static void download_reset(ft_store *db) {
    EXPECT(ft_store_reset_download(db, TASK, 2, REPLACEMENT), FT_CONFLICT);
    EXPECT(ft_store_reset_download(db, TASK, 1, TEMP), FT_CONFLICT);
    check_ranges(db, 1, TEMP, 1);
    EXPECT(ft_store_reset_download(db, TASK, 1, REPLACEMENT), FT_OK);
    EXPECT(ft_store_commit_range(db, TASK, 1, VERSION, REPLACEMENT, 1, PART), FT_CONFLICT);
    EXPECT(ft_store_commit_range(db, TASK, 2, VERSION, TEMP, 1, PART), FT_CONFLICT);
    check_ranges(db, 2, REPLACEMENT, 0);
}

/* 混合任务的创建顺序故意与标识顺序不同。TASK 已成功，尚未由宿主确认。 */
static void mixed_tasks(ft_store *db) {
    EXPECT(ft_store_create_upload(db, "running", RESOURCE, TOTAL, PART), FT_OK);
    EXPECT(ft_store_create_upload(db, "unbound", RESOURCE, TOTAL, PART), FT_OK);
    EXPECT(ft_store_change(db, "unbound", 1, FT_CANCEL), FT_OK);
    EXPECT(ft_store_create_download(db, "paused", RESOURCE, TOTAL, PART, VERSION, TEMP), FT_OK);
    EXPECT(ft_store_change(db, "paused", 1, FT_PAUSE), FT_OK);
    EXPECT(ft_store_create_upload(db, "finalizing", RESOURCE, PART, PART), FT_OK);
    EXPECT(ft_store_bind_upload(db, "finalizing", 1, SESSION), FT_OK);
    EXPECT(ft_store_commit_part(db, "finalizing", 1, SESSION, 1, PART, TAG), FT_OK);
    EXPECT(ft_store_finalizing(db, "finalizing", 1, SESSION), FT_OK);
    EXPECT(ft_store_create_upload(db, "cancel", RESOURCE, TOTAL, PART), FT_OK);
    EXPECT(ft_store_bind_upload(db, "cancel", 1, NEW_SESSION), FT_OK);
    EXPECT(ft_store_change(db, "cancel", 1, FT_CANCEL), FT_OK);
}

static void list_mixed_tasks(ft_store *db, const char *path) {
    isolated(path);
    EXPECT(ft_store_mark_cleaned(db, "running", 1), FT_CONFLICT);
    EXPECT(ft_store_mark_cleaned(db, "paused", 2), FT_CONFLICT);
    EXPECT(ft_store_mark_cleaned(db, "finalizing", 1), FT_CONFLICT);
    check_unfinished(db, (const char *[]){"cancel", "finalizing", "paused", "running"}, 4);
    check_pending(db, 1);
    EXPECT(ft_store_mark_cleaned(db, "unbound", 2), FT_OK);
    EXPECT(ft_store_mark_cleaned(db, "cancel", 2), FT_OK);
    check_unfinished(db, (const char *[]){"finalizing", "paused", "running"}, 3);
    check_pending(db, 1);
}

/* 仅清空已取消的外部资源绑定。清理前后均可核实历史分片及其确认进度。 */
static void check_cleanup(ft_store *db, uint32_t direction, int cleaned) {
    const uint64_t epoch = direction == FT_UPLOAD ? 4 : 2;
    ft_task_view v = view(db);
    CHECK(v.direction == direction && v.phase == FT_ACTIVE && v.intent == FT_CANCEL && v.epoch == epoch);
    CHECK(!v.pending_ack && !strcmp(v.resource_id, RESOURCE));
    CHECK(!strcmp(v.upload_id, !cleaned && direction == FT_UPLOAD ? SESSION : ""));
    CHECK(!strcmp(v.temporary_id, !cleaned && direction == FT_DOWNLOAD ? TEMP : ""));
    if (direction == FT_UPLOAD) {
        CHECK(v.confirmed_bytes == PART);
        check_first_part(db, 1);
    } else {
        check_ranges(db, epoch, cleaned ? "" : TEMP, 1);
    }
    check_unfinished(db, (const char *[]){TASK}, cleaned ? 0 : 1);
    check_pending(db, 0);
}

static void clean_task(ft_store *db, uint32_t direction) {
    const uint64_t epoch = direction == FT_UPLOAD ? 4 : 2;
    EXPECT(ft_store_mark_cleaned(db, TASK, epoch - 1), FT_CONFLICT);
    EXPECT(ft_store_mark_cleaned(db, TASK, UINT64_MAX), FT_CONFLICT);
    check_cleanup(db, direction, 0);
    EXPECT(ft_store_mark_cleaned(db, TASK, epoch), FT_OK);
    EXPECT(ft_store_mark_cleaned(db, TASK, epoch), FT_OK);
    EXPECT(ft_store_mark_cleaned(db, TASK, epoch - 1), FT_CONFLICT);
    EXPECT(ft_store_change(db, TASK, epoch, FT_RUN), FT_CONFLICT);
    check_cleanup(db, direction, 1);
}

int main(int argc, char **argv) {
    CHECK(argc == 3);
    const char *action = argv[1], *path = argv[2];
    ft_store *db = NULL;
    if (!strcmp(action, "reject")) {
        EXPECT(ft_store_open(path, "a", &db), FT_STORAGE_ERROR);
        CHECK(db == NULL);
        return 0;
    }
    EXPECT(ft_store_open(path, "a", &db), FT_OK);
    CHECK(db != NULL);
    if (!strcmp(action, "queue-save")) {
        EXPECT(ft_store_queue_add(db, "z-等待", FT_UPLOAD, 0), FT_OK);
        EXPECT(ft_store_queue_add(db, "a-暂停", FT_DOWNLOAD, 0), FT_OK);
        EXPECT(ft_store_queue_pause(db, "a-暂停", 1), FT_OK);
        EXPECT(ft_store_queue_add(db, "a-暂停", FT_UPLOAD, 0), FT_BUSY);
        EXPECT(ft_store_queue_add(db, "bad", 2, 0), FT_INVALID);
        EXPECT(ft_store_queue_add(db, "", FT_UPLOAD, 0), FT_INVALID);
        EXPECT(ft_store_queue_pause(db, "missing", 0), FT_NOT_FOUND);
        EXPECT(ft_store_queue_pause(db, "z-等待", 2), FT_INVALID);
    } else if (!strcmp(action, "queue-reopen")) {
        const ft_queue_record *entries = NULL;
        uint32_t count = 0;
        EXPECT(ft_store_queue_list(db, &entries, &count), FT_OK);
        CHECK(count == 2 && entries && !strcmp(entries[0].task_id, "z-等待"));
        CHECK(entries[0].direction == FT_UPLOAD && !entries[0].paused);
        CHECK(!strcmp(entries[1].task_id, "a-暂停") && entries[1].direction == FT_DOWNLOAD && entries[1].paused);
        EXPECT(ft_store_queue_remove(db, "z-等待"), FT_OK);
        EXPECT(ft_store_queue_remove(db, "z-等待"), FT_OK);
        EXPECT(ft_store_queue_pause(db, "a-暂停", 0), FT_OK);
    } else if (!strcmp(action, "queue-clear")) {
        const ft_queue_record *entries = NULL;
        uint32_t count = 0;
        EXPECT(ft_store_queue_list(db, &entries, &count), FT_OK);
        CHECK(count == 1 && entries && !entries[0].paused && !strcmp(entries[0].task_id, "a-暂停"));
        EXPECT(ft_store_queue_remove(db, "a-暂停"), FT_OK);
        EXPECT(ft_store_queue_list(db, &entries, &count), FT_OK);
        CHECK(!count && !entries);
    } else if (!strcmp(action, "boundaries")) boundaries(db, path);
    else if (!strcmp(action, "mixed")) mixed_tasks(db);
    else if (!strcmp(action, "list-mixed")) list_mixed_tasks(db, path);
    else if (!strcmp(action, "cancel-download")) EXPECT(ft_store_change(db, TASK, 1, FT_CANCEL), FT_OK);
    else if (!strcmp(action, "clean-upload")) clean_task(db, FT_UPLOAD);
    else if (!strcmp(action, "clean-download")) clean_task(db, FT_DOWNLOAD);
    else if (!strcmp(action, "cleaned-upload")) check_cleanup(db, FT_UPLOAD, 1);
    else if (!strcmp(action, "cleaned-download")) check_cleanup(db, FT_DOWNLOAD, 1);
    else if (!strcmp(action, "cleanup-failed")) {
        EXPECT(ft_store_mark_cleaned(db, TASK, 2), FT_STORAGE_ERROR);
        check_cleanup(db, FT_DOWNLOAD, 0);
    }
    else if (!strcmp(action, "migrated")) migrated(db);
    else if (!strcmp(action, "discard-migrated")) {
        EXPECT(ft_store_discard_part(db, "legacy-active", 6, SESSION, 1), FT_CONFLICT);
        EXPECT(ft_store_discard_part(db, "legacy-active", 7, SESSION, 1), FT_OK);
        EXPECT(ft_store_discard_part(db, "legacy-active", 7, SESSION, 1), FT_OK);
        check_pending(db, 1);
    }
    else if (!strcmp(action, "discard-tail")) discard_tail(db);
    else if (!strcmp(action, "replace-tail")) replace_tail(db);
    else if (!strcmp(action, "discard-rollback")) {
        EXPECT(ft_store_discard_part(db, TASK, 1, SESSION, 1), FT_STORAGE_ERROR);
        CHECK(view(db).confirmed_bytes == PART);
        check_first_part(db, 1);
    }
    else if (!strcmp(action, "download-save")) download_save(db);
    else if (!strcmp(action, "download-resume")) download_resume(db);
    else if (!strcmp(action, "publishing")) prepare_publication(db);
    else if (!strcmp(action, "published")) complete_publication(db, 0);
    else if (!strcmp(action, "unpublished")) complete_publication(db, 1);
    else if (!strcmp(action, "publish-missing")) {
        EXPECT(ft_store_publishing(db, TASK, 1, VERSION, TEMP), FT_CONFLICT);
        CHECK(view(db).phase == FT_ACTIVE);
    }
    else if (!strcmp(action, "rollback-failed")) {
        EXPECT(ft_store_rollback_finalizing(db, TASK, 3, TEMP), FT_STORAGE_ERROR);
        ft_task_view v = view(db);
        CHECK(v.phase == FT_FINALIZING && v.epoch == 3 && v.confirmed_bytes == DOWNLOAD_BYTES);
    }
    else if (!strcmp(action, "download-reset")) download_reset(db);
    else if (!strcmp(action, "download-empty")) check_ranges(db, 2, REPLACEMENT, 0);
    else if (!strcmp(action, "download-ack")) completed(db, FT_DOWNLOAD, 1);
    else if (!strcmp(action, "download-recheck")) completed(db, FT_DOWNLOAD, 0);
    else if (!strcmp(action, "create")) create(db);
    else if (!strcmp(action, "save")) save_first(db);
    else if (!strcmp(action, "pause")) EXPECT(ft_store_change(db, TASK, 1, FT_PAUSE), FT_OK);
    else if (!strcmp(action, "cancel")) resume_then_cancel(db);
    else if (!strcmp(action, "canceled")) canceled(db);
    else if (!strcmp(action, "resume")) resume(db);
    else if (!strcmp(action, "finish")) finish(db);
    else if (!strcmp(action, "rollback-upload")) rollback_upload(db);
    else if (!strcmp(action, "ack")) {
        isolated(path);
        completed(db, FT_UPLOAD, 1);
    } else if (!strcmp(action, "recheck")) completed(db, FT_UPLOAD, 0);
    else if (!strcmp(action, "rollback")) {
        EXPECT(ft_store_commit_part(db, TASK, 1, SESSION, 1, PART, TAG), FT_STORAGE_ERROR);
        CHECK(view(db).confirmed_bytes == 0);
        check_first_part(db, 0);
    } else if (!strcmp(action, "missing")) {
        EXPECT(ft_store_finalizing(db, TASK, 1, SESSION), FT_CONFLICT);
        CHECK(view(db).phase == FT_ACTIVE);
    } else CHECK(0);
    ft_store_close(db);
    return 0;
}
