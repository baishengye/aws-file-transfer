"""仅在本机临时端口验证故障注入服务，不调用设备或外部服务。"""
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing, redirect_stderr, redirect_stdout
import http.client
import importlib.util
import io
from pathlib import Path
import unittest


SOURCE = Path(__file__).resolve().parents[1] / "scripts/harmony_faults.py"
spec = importlib.util.spec_from_file_location("harmony_faults", SOURCE)
faults = importlib.util.module_from_spec(spec)
spec.loader.exec_module(faults)

RUN = "0123456789abcdef" * 2
PATH = f"/ft-harmony-test/{RUN}/"
TOTAL = 13 * 1024 * 1024
BLOCK = 65536
TOKEN = "synthetic-token"
AUTH = "synthetic-authorization"
EMPTY = dict(ignored=0, expired=0, denied=0, drop=0, recovered=0, renewed=0)


def sample(start, length):
    # 使用与 C++ 探针相同的逐字节公式，独立检查服务端的分块实现。
    return bytes(ord(RUN[i % 32]) ^ (i % 251) ^ (i >> 16) for i in range(start, start + length))


class HarmonyFaultsTests(unittest.TestCase):
    def setUp(self):
        context = faults.serve(RUN, 0)
        self.server = context.__enter__()
        self.addCleanup(context.__exit__, None, None, None)

    def request(self, route, method="GET", token=TOKEN, authorization=AUTH,
                interval="bytes=0-5242879", etag=f'"{RUN}"', path=None):
        headers = {"Authorization": authorization, "x-amz-security-token": token}
        if method == "GET":
            headers.update({"Range": interval, "If-Match": etag})
        with closing(http.client.HTTPConnection("127.0.0.1", self.server.server_port, timeout=5)) as conn:
            conn.request(method, path or PATH + route,
                         headers={k: v for k, v in headers.items() if v is not None})
            with conn.getresponse() as response:
                return response.status, response.headers, response.read()

    def test_run_and_loopback_only(self):
        self.assertEqual(self.server.server_address, ("127.0.0.1", self.server.server_port))
        self.assertGreater(self.server.server_port, 0)
        for run in (RUN.upper(), RUN[:-1], RUN + "0", "g" * 32, RUN + "\n", None):
            with self.subTest(run=run), self.assertRaises(ValueError):
                with faults.serve(run, 0):
                    self.fail("invalid run accepted")
        for path in (PATH + "other", PATH + "drop?x", PATH + "drop/", "/" + PATH + "drop",
                     PATH.replace(RUN, "1" * 32) + "drop"):
            self.assertEqual(self.request("", path=path)[0], 404)
        for method in ("POST", "PUT", "DELETE", "OPTIONS"):
            self.assertGreaterEqual(self.request("drop", method)[0], 400)
        self.assertEqual(self.server.counts(), EMPTY)

    def test_head_has_no_fault_and_does_not_consume_first_get(self):
        for route in ("ignored", "expired", "denied", "drop"):
            status, headers, body = self.request(route, "HEAD", token="other")
            self.assertEqual((status, headers["Content-Length"], body), (200, str(TOTAL), b""))
            self.assertEqual(headers["ETag"], f'"{RUN}"')
            self.assertNotIn("Content-Range", headers)
        self.assertEqual(self.server.counts(), EMPTY)
        self.assertEqual(self.request("expired")[0], 403)

    def test_reject_missing_headers_and_suppress_logs(self):
        output = io.StringIO()
        with redirect_stderr(output), redirect_stdout(output):
            for method in ("GET", "HEAD"):
                for invalid in (None, "", " "):
                    self.assertEqual(self.request("drop", method, token=invalid)[0], 403)
                    self.assertEqual(self.request("expired", method, authorization=invalid)[0], 403)
            self.request("unknown")
            self.request("drop", "POST")
        self.assertEqual(output.getvalue(), "")
        self.assertEqual(self.server.counts(), EMPTY)

    def test_invalid_etag_or_range_never_consumes_drop(self):
        for tag in (None, "*", RUN, f'W/"{RUN}"', '"other"'):
            self.assertEqual(self.request("drop", etag=tag)[0], 412)
        for value in (None, "bytes=0-", "bytes=-100", "bytes=5-4", "bytes=0-1,2-3",
                      f"bytes=0-{TOTAL}", "bytes=0-" + "9" * 5000):
            status, headers, body = self.request("drop", interval=value)
            self.assertEqual((status, headers["Content-Range"], body), (416, f"bytes */{TOTAL}", b""))
        self.assertEqual(self.server.counts(), EMPTY)

    def test_ignored_returns_whole_object_instead_of_requested_interval(self):
        status, headers, body = self.request("ignored", interval="bytes=50-100")
        self.assertEqual((status, headers["Content-Length"], len(body)), (200, str(TOTAL), TOTAL))
        self.assertNotIn("Content-Range", headers)
        # 检查每个块的边界以及末尾，避免构造第二份 13 MiB 数据。
        for offset in range(0, TOTAL, BLOCK):
            self.assertEqual(body[offset:offset + 67], sample(offset, 67))
            end = offset + BLOCK
            self.assertEqual(body[end - 67:end], sample(end - 67, 67))
        self.assertEqual(self.server.counts(), dict(EMPTY, ignored=1))

    def test_expired_requires_replacement_and_old_token_stays_expired(self):
        for token in (TOKEN, TOKEN, "refreshed", TOKEN, "refreshed"):
            first, last = TOTAL - BLOCK - 11, TOTAL - 1
            status, headers, body = self.request("expired", token=token, interval=f"bytes={first}-{last}")
            if token == TOKEN:
                self.assertEqual((status, body), (403, b"<Error><Code>ExpiredToken</Code></Error>"))
                self.assertEqual(headers["Content-Type"], "application/xml")
            else:
                self.assertEqual((status, body), (206, sample(first, BLOCK + 11)))
                self.assertEqual(headers["Content-Range"], f"bytes {first}-{last}/{TOTAL}")
                self.assertEqual(headers["ETag"], f'"{RUN}"')
        self.assertEqual(self.server.counts(), dict(EMPTY, expired=3, renewed=2))
        self.assertNotIn(TOKEN, repr(vars(self.server)))
        self.assertNotIn(AUTH, repr(vars(self.server)))

    def test_denied_cannot_be_renewed_and_counts_are_isolated(self):
        for token in (TOKEN, "refreshed"):
            status, _, body = self.request("denied", token=token)
            self.assertEqual((status, body), (403, b"<Error><Code>AccessDenied</Code></Error>"))
        self.server.counts()["new"] = "not a count"
        self.assertEqual(self.server.counts(), dict(EMPTY, denied=2))
        self.assertTrue(all(type(n) is int for n in self.server.counts().values()))

    def test_concurrent_drop_once_then_recover(self):
        first, last = BLOCK - 9, 3 * BLOCK + 1
        interval = f"bytes={first}-{last}"

        def receive(_):
            try:
                status, headers, body = self.request("drop", interval=interval)
            except http.client.IncompleteRead as exc:
                self.assertEqual(exc.partial, sample(first, BLOCK))
                self.assertEqual(exc.expected, last - first + 1 - BLOCK)
                return "drop"
            self.assertEqual(status, 206)
            self.assertEqual(headers["Content-Range"], f"bytes {first}-{last}/{TOTAL}")
            self.assertEqual(body, sample(first, last - first + 1))
            return "recovered"

        with ThreadPoolExecutor(max_workers=4) as pool:
            results = list(pool.map(receive, range(4)))
        self.assertCountEqual(results, ["drop", "recovered", "recovered", "recovered"])
        self.assertEqual(self.server.counts(), dict(EMPTY, drop=1, recovered=3))


if __name__ == "__main__":
    unittest.main()
