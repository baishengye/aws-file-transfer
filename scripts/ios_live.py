"""iOS 模拟器限定的进度测试。只中继本地合成数据，禁止记录请求内容。"""
from contextlib import contextmanager
from select import select
import socket
from socketserver import BaseRequestHandler, ThreadingTCPServer
import threading
import time

LOOPBACK = '127.0.0.1'
PORT = 19642
RATE = 1024 * 1024


class _Relay(BaseRequestHandler):
    """保留签名、Host 和正文。仅限制 TCP 流量，不接触 SDK 的进度状态。"""

    def handle(self):
        client = self.request
        client.settimeout(15)
        try:
            with socket.create_connection((LOOPBACK, 19640), timeout=15) as rustfs:
                peers = {client: rustfs, rustfs: client}
                while True:
                    readable, _, _ = select(tuple(peers), (), (), 15)
                    if not readable:
                        return
                    for src in readable:
                        block = src.recv(32 * 1024)
                        if not block:
                            return
                        time.sleep(len(block) / RATE)
                        peers[src].sendall(block)
        except OSError:
            # 客户端取消或服务结束会关闭套接字。传输正确性由 SDK 和内容校验共同判断。
            return


@contextmanager
def throttle():
    """在连接建立前缩小接收窗口，避免 5 MiB 的上传被本机回环缓冲区一次性接收。"""
    with ThreadingTCPServer((LOOPBACK, PORT), _Relay, bind_and_activate=False) as server:
        server.socket.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 32 * 1024)
        server.allow_reuse_address = True
        server.server_bind()
        server.server_activate()
        worker = threading.Thread(target=server.serve_forever, args=(0.05,), daemon=True)
        worker.start()
        try:
            yield
        finally:
            server.shutdown()
            worker.join()
