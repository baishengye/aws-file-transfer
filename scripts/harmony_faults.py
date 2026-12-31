"""供 Harmony CLI 探针注入下载故障。仅监听 IPv4 回环，禁止传入真实凭据。"""
from contextlib import contextmanager
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import re
import threading


_TOTAL = 13 * 1024 * 1024
_BLOCK = 64 * 1024
_ROUTES = ("ignored", "expired", "denied", "drop")


class _Server(ThreadingHTTPServer):
    def __init__(self, run, port):
        self.paths = {f"/ft-harmony-test/{run}/{route}": route for route in _ROUTES}
        self.etag = f'"{run}"'
        self._lock = threading.Lock()
        self._counts = dict.fromkeys((*_ROUTES, "recovered", "renewed"), 0)
        self._expired_digest = None
        # 对应 verify.cpp 的 sample。前两项以 32*251 为周期，最后一项每 64 KiB 变化。
        seed = run.encode("ascii")
        self._period = bytes(seed[i % 32] ^ (i % 251) for i in range(32 * 251))
        super().__init__(("127.0.0.1", port), _Handler)

    def chunks(self, start, length):
        while length:
            high, offset = divmod(start, _BLOCK)
            size = min(length, _BLOCK - offset)
            at = start % len(self._period)
            copies = (at + size + len(self._period) - 1) // len(self._period)
            data = (self._period * copies)[at:at + size]
            yield data.translate(bytes(i ^ high for i in range(256)))
            start += size
            length -= size

    def counts(self):
        with self._lock:
            return self._counts.copy()

    def record(self, key):
        with self._lock:
            self._counts[key] += 1

    def expired(self, digest):
        # 并发请求只有首个令牌会成为过期令牌。旧令牌重试仍应失败。
        with self._lock:
            if self._expired_digest is None:
                self._expired_digest = digest
            if digest != self._expired_digest:
                return False
            self._counts["expired"] += 1
            return True

    def first_drop(self):
        with self._lock:
            if self._counts["drop"]:
                return False
            self._counts["drop"] += 1
            return True

    def handle_error(self, request, client_address):
        # 客户端拒收 200 整文件后可能主动断开。禁止默认处理器向终端打印请求异常。
        pass


class _Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    timeout = 10

    def log_message(self, *args):
        pass

    def send_error(self, code, message=None, explain=None):
        # 不回显请求行、未知方法或任何原始头字段。
        self._headers(code)

    def _headers(self, status, length=0, content_range=None):
        self.close_connection = True
        self.send_response_only(status)
        self.send_header("Connection", "close")
        self.send_header("Content-Length", str(length))
        if status in (200, 206):
            self.send_header("ETag", self.server.etag)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Accept-Ranges", "bytes")
        if status == 403:
            self.send_header("Content-Type", "application/xml")
        if content_range:
            self.send_header("Content-Range", content_range)
        self.end_headers()

    def _forbidden(self, code):
        body = f"<Error><Code>{code}</Code></Error>".encode("ascii")
        self._headers(403, len(body))
        if self.command == "GET":
            self.wfile.write(body)

    def _one(self, name):
        values = self.headers.get_all(name, [])
        return values[0].strip() if len(values) == 1 else ""

    def do_GET(self):
        route = self.server.paths.get(self.path)
        # 部分 Python 版本会合并开头的多个斜杠，原始路径也必须精确匹配。
        if not route or self.requestline.split()[1] != self.path:
            return self._headers(404)
        token = self._one("x-amz-security-token")
        if not self._one("Authorization") or not token:
            return self._forbidden("AccessDenied")
        if self.command == "HEAD":
            return self._headers(200, _TOTAL)
        if route == "denied":
            self.server.record("denied")
            return self._forbidden("AccessDenied")
        if route == "expired" and self.server.expired(hashlib.sha256(token.encode("latin1")).digest()):
            return self._forbidden("ExpiredToken")

        if self._one("If-Match") != self.server.etag:
            return self._headers(412)
        match = re.fullmatch(r"bytes=([0-9]{1,8})-([0-9]{1,8})", self._one("Range"))
        if not match or not 0 <= int(match[1]) <= int(match[2]) < _TOTAL:
            return self._headers(416, content_range=f"bytes */{_TOTAL}")
        start, end = map(int, match.groups())
        length = end - start + 1
        if route == "ignored":
            self.server.record("ignored")
            self._headers(200, _TOTAL)
            start, length = 0, _TOTAL
        else:
            self._headers(206, length, f"bytes {start}-{end}/{_TOTAL}")
        drop = route == "drop" and self.server.first_drop()
        if drop:
            # 保留完整 Content-Length，短区间也至少缺一字节，保证客户端识别截断。
            length = min(_BLOCK, length - 1)
        for chunk in self.server.chunks(start, length):
            self.wfile.write(chunk)
        if not drop and route in ("expired", "drop"):
            self.server.record("renewed" if route == "expired" else "recovered")

    do_HEAD = do_GET


@contextmanager
def serve(run, port=19641):
    """在单轮诊断期间运行服务。传入端口 0 可让系统分配本机测试端口。"""
    if not isinstance(run, str) or not re.fullmatch("[0-9a-f]{32}", run):
        raise ValueError("invalid diagnostic run")
    with _Server(run, port) as server:
        thread = threading.Thread(target=server.serve_forever, args=(0.05,), daemon=True)
        thread.start()
        try:
            yield server
        finally:
            server.shutdown()
            thread.join()
