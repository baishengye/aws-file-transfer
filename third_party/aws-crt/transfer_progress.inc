/* 仅注入本 SDK 的私有 CRT 副本。DEFAULT 原本只在请求结束时通知一次。
 * 只给显式订阅的分片请求发增量。这里的 content_length 为 0，表示 HTTP 流中的新增字节，
 * 和 CRT 请求结束时携带完整长度的汇总区别开。回调只写原子计数，不能调用宿主。 */
#include <aws/io/stream.h>

static void s_awsft_count_body(struct aws_s3_meta_request *meta, size_t length) {
    if (length && meta->type == AWS_S3_META_REQUEST_TYPE_DEFAULT && meta->progress_callback) {
        const struct aws_s3_meta_request_progress event = {.bytes_transferred = length, .content_length = 0};
        meta->progress_callback(meta, &event, meta->user_data);
    }
}

/* 签名后才包装 HTTP 的请求正文流。保留原流、状态、定位与引用计数，不重复读文件，
 * 也不把摘要计算或 SDK 预读算成上传进度。读取完成表示交给发送层，不代表服务端已确认。 */
struct awsft_body_stream {
    struct aws_input_stream base;
    struct aws_input_stream *source;
    struct aws_s3_meta_request *meta;
    struct aws_allocator *allocator;
};

static int s_awsft_body_read(struct aws_input_stream *stream, struct aws_byte_buf *dest) {
    struct awsft_body_stream *self = stream->impl;
    const size_t before = dest->len;
    const int result = aws_input_stream_read(self->source, dest);
    if (result == AWS_OP_SUCCESS && dest->len > before) {
        s_awsft_count_body(self->meta, dest->len - before);
    }
    return result;
}

static int s_awsft_body_seek(struct aws_input_stream *stream, int64_t offset, enum aws_stream_seek_basis basis) {
    struct awsft_body_stream *self = stream->impl;
    return aws_input_stream_seek(self->source, offset, basis);
}

static int s_awsft_body_status(struct aws_input_stream *stream, struct aws_stream_status *status) {
    struct awsft_body_stream *self = stream->impl;
    return aws_input_stream_get_status(self->source, status);
}

static int s_awsft_body_length(struct aws_input_stream *stream, int64_t *length) {
    struct awsft_body_stream *self = stream->impl;
    return aws_input_stream_get_length(self->source, length);
}

static void s_awsft_body_destroy(void *data) {
    struct awsft_body_stream *self = data;
    aws_input_stream_release(self->source);
    aws_mem_release(self->allocator, self);
}

static void s_awsft_watch_upload(struct aws_s3_meta_request *meta, struct aws_s3_request *request) {
    if (meta->type != AWS_S3_META_REQUEST_TYPE_DEFAULT || !meta->progress_callback ||
        request->request_type != AWS_S3_REQUEST_TYPE_UPLOAD_PART) {
        return;
    }
    static const struct aws_input_stream_vtable vtable = {
        .seek = s_awsft_body_seek, .read = s_awsft_body_read,
        .get_status = s_awsft_body_status, .get_length = s_awsft_body_length,
    };
    struct aws_http_message *message = request->send_data.message;
    struct aws_input_stream *source = aws_http_message_get_body_stream(message);
    if (!source || source->vtable == &vtable) {
        return;
    }
    struct awsft_body_stream *self = aws_mem_calloc(meta->allocator, 1, sizeof(struct awsft_body_stream));
    if (!self) {
        return;
    }
    self->allocator = meta->allocator;
    self->meta = meta;
    self->source = aws_input_stream_acquire(source);
    self->base.impl = self;
    self->base.vtable = &vtable;
    aws_ref_count_init(&self->base.ref_count, self, s_awsft_body_destroy);
    aws_http_message_set_body_stream(message, &self->base);
    aws_input_stream_release(&self->base);
}
