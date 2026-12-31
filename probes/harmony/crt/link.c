// 独立匿名健康检查，无需凭证或对象数据，调用结束后释放客户端。
#include <aws/auth/credentials.h>
#include <aws/common/allocator.h>
#include <aws/common/error.h>
#include <aws/http/request_response.h>
#include <aws/io/channel_bootstrap.h>
#include <aws/s3/s3.h>
#include <aws/s3/s3_client.h>
#include <aws/io/logging.h>
#include <aws/io/tls_channel_handler.h>
#include <stdarg.h>
#include <string.h>
#include <hilog/log.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>

// 此日志回调仅供固定地址的匿名健康检查使用，禁止记录请求头、响应头和正文。
static int report(struct aws_logger *logger, enum aws_log_level level,
                  aws_log_subject_t subject, const char *format, ...) {
    (void)logger;
    (void)level;
    if (subject == AWS_LS_IO_TLS && strcmp(format, "id=%p: negotiation failed with error %s (%s)") == 0) {
        va_list args;
        va_start(args, format);
        (void)va_arg(args, void *);
        const char *error = va_arg(args, const char *);
        OH_LOG_Print(LOG_APP, LOG_WARN, 0, "S3CrtTest", "TLS error: %{public}s", error);
        va_end(args);
        return 0;
    }
    // 此处仅记录静态格式串，避免展开可能包含 URL 或地址的动态参数。
    OH_LOG_Print(LOG_APP, LOG_INFO, 0, "S3CrtTest", "%{public}u %{public}.140s", subject, format);
    return 0;
}
static enum aws_log_level threshold(struct aws_logger *logger, aws_log_subject_t subject) {
    (void)logger;
    return subject == AWS_LS_IO_TLS || subject == AWS_LS_IO_DNS ||
           subject == AWS_LS_IO_SOCKET || subject == AWS_LS_IO_CHANNEL_BOOTSTRAP ?
           AWS_LL_DEBUG : AWS_LL_WARN;
}
static struct aws_logger_vtable methods = {.log = report, .get_log_level = threshold};
static struct aws_logger log_sink = {.vtable = &methods};

struct test_result {
    atomic_bool done;
    int status;
    int error;
};

static void on_finish(struct aws_s3_meta_request *request, const struct aws_s3_meta_request_result *result, void *data) {
    (void)request;
    struct test_result *test = data;
    test->error = result->error_code;
    test->status = result->response_status;
    atomic_store(&test->done, true);
}

__attribute__((visibility("default"))) void probe_crt_health(const char *ca_path, char *out, size_t capacity) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    struct aws_allocator *allocator = aws_default_allocator();
    aws_logger_set(&log_sink);
    aws_s3_library_init(allocator);
    struct aws_s3_client *client = NULL;
    struct aws_credentials_provider *provider = NULL;
    struct aws_http_message *message = NULL;
    struct aws_s3_meta_request *request = NULL;
    struct test_result result = {0};
    struct aws_tls_ctx_options context_options = {0};
    struct aws_tls_connection_options connection_options = {0};
    struct aws_tls_ctx *context = NULL;
    aws_tls_ctx_options_init_default_client(&context_options, allocator);
    const char *stage = "bootstrap";
    const struct aws_s3_client_bootstrap_options network = {.event_loop_count = 1};
    struct aws_client_bootstrap *bootstrap = aws_s3_client_bootstrap_default(allocator, &network);
    if (!bootstrap) goto failed;
    stage = "anonymous";
    provider = aws_credentials_provider_new_anonymous(allocator, NULL);
    if (!provider) goto failed;
    const struct aws_byte_cursor region = aws_byte_cursor_from_c_str("us-east-1");
    struct aws_signing_config_aws signing;
    aws_s3_init_default_signing_config(&signing, region, provider);
    stage = "CA";
    if (*ca_path && aws_tls_ctx_options_override_default_trust_store_from_path(
            &context_options, ca_path, NULL)) goto failed;
    context = aws_tls_client_ctx_new(allocator, &context_options);
    if (!context) goto failed;
    aws_tls_connection_options_init_from_ctx(&connection_options, context);
    struct aws_s3_client_config config = {
        .tls_connection_options = &connection_options,
        .region = region,
        .client_bootstrap = bootstrap,
        .tls_mode = AWS_MR_TLS_ENABLED,
        .signing_config = &signing,
        .memory_limit_in_bytes = 256ULL * 1024 * 1024,
        .throughput_target_gbps = 0.1,
        .max_active_connections_override = 1,
        .retry_config = { .retry_mode = AWS_S3_RETRY_MODE_NONE },
        .connect_timeout_ms = 8000
    };
    stage = "client";
    client = aws_s3_client_new(allocator, &config);
    if (!client) goto failed;
    stage = "request";
    message = aws_http_message_new_request(allocator);
    struct aws_http_header host = {
        .name = aws_byte_cursor_from_c_str("Host"),
        .value = aws_byte_cursor_from_c_str("play.min.io")
    };
    if (!message || aws_http_message_set_request_method(message, aws_byte_cursor_from_c_str("GET")) ||
        aws_http_message_set_request_path(message, aws_byte_cursor_from_c_str("/minio/health/live")) ||
        aws_http_message_add_header(message, host)) goto failed;
    struct aws_s3_meta_request_options options = {
        .type = AWS_S3_META_REQUEST_TYPE_DEFAULT,
        .operation_name = aws_byte_cursor_from_c_str("GetObject"),
        .message = message,
        .user_data = &result,
        .finish_callback = on_finish
    };
    request = aws_s3_client_make_meta_request(client, &options);
    if (!request) goto failed;
    for (int i = 0; i < 500 && !atomic_load(&result.done); ++i) usleep(50000);
    if (!atomic_load(&result.done)) {
        aws_s3_meta_request_cancel(request);
        snprintf(out, capacity, "CRT timeout");
    } else {
        snprintf(out, capacity, "CRT HTTP %d · %s", result.status, aws_error_name(result.error));
    }
    goto cleanup;
failed:
    snprintf(out, capacity, "CRT %s · %s", stage, aws_error_name(aws_last_error()));
cleanup:
    if (request) aws_s3_meta_request_release(request);
    if (message) aws_http_message_release(message);
    if (client) aws_s3_client_release(client);
    if (context) {
        aws_tls_connection_options_clean_up(&connection_options);
        aws_tls_ctx_release(context);
    }
    aws_tls_ctx_options_clean_up(&context_options);
    if (provider) aws_credentials_provider_release(provider);
    if (bootstrap) aws_client_bootstrap_release(bootstrap);
    // 在栈上的回调上下文失效前，等待 CRT 管理的线程退出。
    aws_s3_library_clean_up();
    aws_logger_set(NULL);
    pthread_mutex_unlock(&lock);
}
