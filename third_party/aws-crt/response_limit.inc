    /* DEFAULT 请求可能在用户回调前缓存完整响应，必须在动态追加数据前校验范围和长度。 */
    if (meta_request->type == AWS_S3_META_REQUEST_TYPE_DEFAULT) {
        const size_t limit = FT_S3_RESPONSE_LIMIT;
        struct aws_byte_buf *received = &request->send_data.response_body;
        if (received->len == 0 && request->send_data.response_status == 200 &&
            aws_http_headers_has(aws_http_message_get_headers(request->send_data.message),
                                 aws_byte_cursor_from_c_str("Range"))) {
            return aws_raise_error(AWS_ERROR_S3_INVALID_CONTENT_RANGE_HEADER);
        }
        if (received->len > limit || data->len > limit - received->len) {
            return aws_raise_error(AWS_ERROR_SHORT_BUFFER);
        }
        /* 快到上限时按剩余预算扩容，避免几何增长使缓冲区容量超过限制。 */
        if (received->allocator && received->capacity > limit / 2 &&
            received->len + data->len > received->capacity &&
            aws_byte_buf_reserve(received, limit)) {
            return AWS_OP_ERR;
        }
    }
