#!/usr/bin/env python3
"""使用已构建的移动核心测试库和回环 HTTP，覆盖预签名 GET 协议及断点安全。"""
import ctypes as C
from http.server import ThreadingHTTPServer, BaseHTTPRequestHandler
from pathlib import Path
import argparse
import os
import runpy
import sqlite3
import subprocess
import re
import sys
import tempfile
import threading
import time

U, L, S = C.c_uint32, C.c_uint64, C.c_char_p


class Target(C.Structure):
    _fields_ = [('size', U), ('abi', U), ('url', S), ('resource', S), ('ca', S)]


class Options(C.Structure):
    _fields_ = [('size', U), ('abi', U), ('directory', S), ('scope', S), ('task', S),
                ('part', L), ('concurrency', U), ('limit', U), ('ticket', L)]


class Progress(C.Structure):
    _fields_ = [('size', U), ('abi', U), ('total', L), ('confirmed', L), ('parts', U),
                ('reused', U), ('completed', U), ('peak', U), ('etag', C.c_char * 256), ('live', L)]


Report = C.CFUNCTYPE(None, C.POINTER(Progress), C.c_void_p)


def load(library):
    sdk = C.CDLL(str(Path(library).resolve()))
    sdk.ft_s3_download_url_observed.argtypes = [C.POINTER(Target), S, C.POINTER(Options), Report,
                                                C.c_void_p, C.POINTER(Progress)]
    sdk.ft_s3_cleanup_url.argtypes = [C.POINTER(Target), C.POINTER(Options)]
    sdk.ft_store_open.argtypes = [S, S, C.POINTER(C.c_void_p)]
    sdk.ft_store_change.argtypes = [C.c_void_p, S, L, U]
    sdk.ft_store_close.argtypes = [C.c_void_p]
    sdk.ft_store_close.restype = None
    return sdk


def transfer(sdk, folder, url, task='object', limit=0, expected=0, resource=b'file-1', part=5242880):
    target = Target(C.sizeof(Target), 1, url.encode(), resource, b'/')
    options = Options(C.sizeof(Options), 1, os.fsencode(folder), b'test', task.encode(), part, 3, limit, 0)
    out = Progress(C.sizeof(Progress), 1)
    progress = []
    callback = Report(lambda p, _: progress.append((p.contents.live, p.contents.confirmed, p.contents.total)))
    status = sdk.ft_s3_download_url_observed(C.byref(target), (task+'.bin').encode(), C.byref(options),
                                            callback, None, C.byref(out))
    assert status == expected, (task, status, expected)
    if status == 0:
        assert progress and all(0 <= b <= a <= c for a,b,c in progress)
    return out, progress


class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *args):
        pass

    def do_GET(self):
        s = self.server
        request = self.headers.get('Range')
        s.calls.append((self.path, request, self.headers.get('If-Match'), self.headers.get('Authorization')))
        data = s.data
        tag = s.tag
        response = 200
        interval = None
        if s.status:
            data = s.error
            response = s.status
        elif request and not s.whole:
            a, b = map(int, re.fullmatch(r'bytes=(\d+)-(\d+)', request).groups())
            interval = f'bytes {a}-{b}/{len(data)}'
            if request != 'bytes=0-0' and s.wrong:
                interval = 'bytes 0-0/1'
            data = data[a:b+1]
            response = 206
        self.close_connection = True
        self.send_response(response)
        self.send_header('Connection', 'close')
        self.send_header('Content-Length', str(len(data)))
        if interval:
            self.send_header('Content-Range', interval)
        if tag:
            self.send_header('ETag', tag)
        if response == 302:
            self.send_header('Location', '/forbidden')
        self.end_headers()
        if response == 200 and s.truncate:
            data = data[:6 * 1024**2]
        try:
            for offset in range(0, len(data), 131072):
                self.wfile.write(data[offset:offset+131072])
                if s.slow:
                    time.sleep(.02)
        except (ConnectionResetError, BrokenPipeError):
            pass


def exercise(sdk, s, root):
    s.data = os.urandom(11 * 1024**2 + 11)
    s.tag = '"first"'
    s.calls = []
    s.whole = s.wrong = s.slow = s.truncate = False
    suffix = '/store/f%2Fab%20c?z=1+2&X-Amz-Signature=private-token&z=3%2B4'
    base = f'http://127.0.0.1:{s.server_port}'
    url = base + suffix
    for invalid in ['ftp://host/file','https://u:p@host/object','http://host/a#f',base+'/a%Q0',url+'\nHeader: bad']:
        transfer(sdk, root, invalid, expected=1)
    assert not s.calls
    s.status = 403
    s.error = b'<Error><Code>AccessDenied</Code><Message>Request has expired</Message></Error>'
    transfer(sdk, root, url, expected=10)
    s.error = b'<Error><Code>AccessDenied</Code><Message>denied</Message></Error>'
    transfer(sdk, root, url, expected=8)
    s.status = 302
    count = len(s.calls)
    transfer(sdk, root, url, expected=8)
    assert len(s.calls) == count + 1
    s.status = 404
    transfer(sdk, root, url, expected=2)
    for status in (412, 416):
        s.status = status
        transfer(sdk, root, url, expected=11)
    s.status = 0
    s.slow = True
    first, samples = transfer(sdk, root, url, limit=1)
    assert not first.completed and first.parts == 1 and any(a > b for a,b,_ in samples)
    assert all(t[0] == suffix and t[3] is None for t in s.calls)
    assert s.calls[-2][1] == 'bytes=0-0' and s.calls[-1][2] == s.tag
    s.slow = False
    renewed = url.replace('private-token', 'new-secret')
    s.tag = '"changed"'
    transfer(sdk, root, renewed, expected=11)
    s.tag = '"first"'
    transfer(sdk, root, renewed, expected=11, resource=b'other')
    assert not (root/'object.bin').exists()
    final, _ = transfer(sdk, root, renewed)
    assert final.completed and final.reused == 1 and final.parts == 2 and (root/'object.bin').read_bytes() == s.data
    (root/'existing.bin').write_bytes(b'keep')
    transfer(sdk, root, renewed, task='existing', expected=3)
    assert (root/'existing.bin').read_bytes() == b'keep'
    transfer(sdk, root, url, task='cancel', limit=1)
    before = len(s.calls)
    cancel(sdk, root)
    assert len(s.calls) == before
    s.wrong = True
    transfer(sdk, root, url, task='bad', expected=11)
    assert not (root/'bad.bin').exists()
    s.wrong = False
    s.whole = True
    n = len(s.calls)
    s.data = os.urandom(17 * 1024**2 + 11)
    out, _ = transfer(sdk, root, renewed, task='whole')
    assert out.completed and out.peak == 1 and len(s.calls) == n + 1 and (root/'whole.bin').read_bytes() == s.data
    # 服务器忽略 Range 且无版本保证。中断后即使长度相同，也不能把两版内容拼在一起。
    s.tag = None
    transfer(sdk, root, url, task='budget', limit=1, expected=1)
    s.truncate = True
    transfer(sdk, root, url, task='cut', expected=8)
    assert not (root/'cut.bin').exists()
    s.truncate = False
    s.data = os.urandom(len(s.data))
    out, _ = transfer(sdk, root, renewed, task='cut')
    assert not out.reused and out.completed and (root/'cut.bin').read_bytes() == s.data
    s.whole = False
    s.tag = 'W/"weak"'
    out, _ = transfer(sdk, root, renewed, task='weak')
    assert not out.etag and out.completed and (root/'weak.bin').read_bytes() == s.data
    databases = list(root.glob('ft-*/file-transfer.db*'))
    assert databases
    for db in databases:
        data = db.read_bytes()
        assert b'private-token' not in data and b'new-secret' not in data and b'X-Amz-Signature' not in data
    print('PASS GET probe, signed path, renewal, resume, changed version, 200 streaming, weak ETag, byte equality')


def cancel(sdk, root):
    db = next(root.glob('ft-*/file-transfer.db'))
    with sqlite3.connect(db) as reader:
        epoch, = reader.execute("SELECT run_epoch FROM transfer_tasks WHERE task_id='cancel'").fetchone()
    store = C.c_void_p()
    assert sdk.ft_store_open(os.fsencode(root), b'test', C.byref(store)) == 0
    try:
        assert sdk.ft_store_change(store, b'cancel', epoch, 2) == 0
    finally:
        sdk.ft_store_close(store)
    options = Options(C.sizeof(Options), 1, os.fsencode(root), b'test', b'cancel', 5242880, 3, 0, 0)
    target = Target(C.sizeof(Target), 1, None, b'wrong', None)
    assert sdk.ft_s3_cleanup_url(C.byref(target), C.byref(options)) == 11
    target.resource = b'file-1'
    assert sdk.ft_s3_cleanup_url(C.byref(target), C.byref(options)) == 0
    assert not (root/'cancel.bin').exists()
    with sqlite3.connect(db) as reader:
        assert reader.execute("SELECT intent,temporary_id FROM transfer_tasks WHERE task_id='cancel'").fetchone() == (2, '')


def presign(fixture, suffix):
    """测试服务端只使用回环 RustFS 的临时凭证。客户端仅获得签好的 URL。"""
    import datetime
    import hashlib
    import hmac
    import xml.etree.ElementTree as ET
    from urllib.parse import urlsplit, urlencode, quote
    endpoint = fixture['ENDPOINT']
    assert endpoint == 'http://127.0.0.1:19640'
    response = subprocess.check_output([
        'curl', '-q', '--noproxy', '*', '-sf', '--max-time', '10', '--aws-sigv4', 'aws:amz:us-east-1:sts',
        '--user', fixture['LOCAL_ID'] + ':' + fixture['LOCAL_KEY'],
        '-H', 'Content-Type: application/x-www-form-urlencoded',
        '--data-binary', 'Action=AssumeRole&Version=2011-06-15&DurationSeconds=900', endpoint + '/'])
    credentials = ET.fromstring(response)
    access, secret, token = (credentials.findtext('.//{*}' + k) for k in
                             ('AccessKeyId', 'SecretAccessKey', 'SessionToken'))
    assert access and secret and token
    now = datetime.datetime.now(datetime.timezone.utc).strftime('%Y%m%dT%H%M%SZ')
    scope = now[:8] + '/us-east-1/s3/aws4_request'
    algorithm = 'AWS4-HMAC-SHA256'
    params = {'X-Amz-Algorithm': algorithm, 'X-Amz-Credential': access + '/' + scope,
              'X-Amz-Date': now, 'X-Amz-Expires': '900', 'X-Amz-SignedHeaders': 'host',
              'X-Amz-Security-Token': token}
    query = urlencode(sorted(params.items()), quote_via=quote, safe='-_.~')
    path = '/' + fixture['BUCKET'] + suffix
    request = '\n'.join(['GET', path, query, 'host:' + urlsplit(endpoint).netloc + '\n', 'host', 'UNSIGNED-PAYLOAD'])
    string = '\n'.join([algorithm, now, scope, hashlib.sha256(request.encode()).hexdigest()])
    key = ('AWS4' + secret).encode()
    for field in scope.split('/'):
        key = hmac.digest(key, field.encode(), 'sha256')
    sig = hmac.digest(key, string.encode(), 'sha256').hex()
    return endpoint + path + '?' + query + '&X-Amz-Signature=' + sig


def rustfs(sdk, root):
    script = Path(__file__).with_name('harmony-fixture.py')
    fixture = runpy.run_path(str(script))
    process = subprocess.Popen([sys.executable, '-B', str(script)], stdout=subprocess.PIPE)
    try:
        assert process.stdout.readline().startswith(b'READY ')
        suffix = '/presigned.bin'
        data = os.urandom(13 * 1024**2 + 9)
        fixture['request']('PUT', suffix, data)
        url = presign(fixture, suffix)
        partial, _ = transfer(sdk, root, url, task='rustfs', limit=1)
        assert partial.parts == 1 and not partial.completed
        renewed = presign(fixture, suffix)
        assert renewed != url
        final, _ = transfer(sdk, root, renewed, task='rustfs')
        assert final.reused == 1 and final.completed and (root/'rustfs.bin').read_bytes() == data
        for db in root.glob('ft-*/file-transfer.db*'):
            assert b'X-Amz-' not in db.read_bytes()
        print('PASS RustFS STS, SigV4 GET, new credentials, resumed file byte equality')
    finally:
        process.terminate()
        process.wait(timeout=15)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('library', type=Path)
    parser.add_argument('--rustfs', action='store_true', help='另启动隔离的 RustFS 验证真实签名')
    args = parser.parse_args()
    sdk = load(args.library)
    with ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server, tempfile.TemporaryDirectory() as td:
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            exercise(sdk, server, Path(td).resolve())
        finally:
            server.shutdown()
            thread.join()
        if args.rustfs:
            rustfs(sdk, Path(td).resolve())
