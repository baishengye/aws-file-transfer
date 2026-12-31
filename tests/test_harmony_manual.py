"""运行手动传输页的实际 ArkTS 控制器，替换选择器文件、临时服务和 SDK 操作。"""
import os
from pathlib import Path
import subprocess
import unittest


ROOT = Path(__file__).resolve().parents[1]


class ManualTransferTests(unittest.TestCase):
    def test_manual_session(self):
        studio = Path(os.getenv('DEVECO_CONTENTS', '/Applications/DevEco-Studio.app/Contents'))
        node = studio / 'tools/node/bin/node'
        ts = Path(os.getenv('DEVECO_SDK_HOME', studio / 'sdk')) / (
            'default/openharmony/ets/build-tools/ets-loader/node_modules/typescript/lib/typescript.js')
        if not node.is_file() or not ts.is_file():
            self.skipTest("本机缺少 DevEco 的 Node 或 ArkTS 编译器")
        result = subprocess.run([node, '--unhandled-rejections=strict', '-', ts], cwd=ROOT,
                                input=CONTRACT, text=True, capture_output=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertRegex(result.stdout, r'(?m)^# pass [1-9]\d*$')


CONTRACT = r"""
const assert = require('node:assert/strict');
const { test } = require('node:test');
const { readFileSync } = require('node:fs');
const { compileFunction } = require('node:vm');
const ts = require(process.argv[2]);
const src = readFileSync('examples/harmony-probe/entry/src/main/ets/entryability/ManualTransfer.ets','utf8');
const code = ts.transpileModule(src, { compilerOptions: { target: ts.ScriptTarget.ES2020,
  module: ts.ModuleKind.CommonJS } }).outputText;
const uri = 'file://docs/storage/ReadOnly/File.bin', run = 'b'.repeat(32);
const dir = '/app/manual-' + run, size = 13 * 1024 * 1024;
const make = (play=false) => {
  const calls = [], states = [], opened = new Set();
  const config = { length:size, mismatch:false, changed:false, online:true, uncertain:false, failed:false };
  const io = {
    OpenMode:{ READ_ONLY:0, CREATE:1, WRITE_ONLY:2 },
    mkdir:async path => assert.equal(path, dir),
    open:async (path, mode) => {
      assert.ok([uri,dir+'/sample.bin',dir+'/download.bin'].includes(path));
      if (path !== dir+'/sample.bin') assert.equal(mode,0);
      const fd = path.endsWith('download.bin') ? 20 : 10;
      assert(!opened.has(fd)); opened.add(fd); calls.push(['open',path,mode]);
      return {name:'File.bin',fd};
    },
    stat:async fd => ({isFile:()=>true, size:config.length}),
    close:async file => assert(opened.delete(file.fd)),
    write:async (fd, data) => { calls.push(['write',fd,data.byteLength]); return data.byteLength; },
    rmdir:async path => { assert.equal(opened.size,0); assert.equal(path,dir); calls.push(['remove',path]); }
  };
  const probe = {
    playGrant:async (id,create,ca) => {
      assert(play); assert.equal(id,run); assert.equal(ca,'/system/ca');
      calls.push(['public',create]);
      if (!config.online) throw new Error('DO_NOT_DISPLAY');
      return {accessKeyId:'publicID', secretAccessKey:'publicKey',sessionToken:'publicToken',
        expiration:new Date(Date.now()+60000).toISOString()};
    },
    playDelete:async (id,ca) => {
      assert(play); assert.equal(id,run); assert.equal(ca,'/system/ca'); calls.push(['publicDelete']);
      if (config.deleteFailed) throw new Error('privateToken');
      return 'OK';
    },
    probe:async fd => {
      assert(opened.has(fd));
      return size+'#'+((fd===20?config.mismatch:config.changed)?'d':'c').repeat(64);
    },
    manualGrant:async () => {
      calls.push(['grant']);
      if (!config.online) throw new Error('DO_NOT_DISPLAY');
      return { accessKeyId:'privateID', secretAccessKey:'privateKey', sessionToken:'privateToken',
        expiration:new Date(Date.now()+60000).toISOString() };
    },
    manualDelete:async id => {assert.equal(id,run); calls.push(['delete']); return 'OK';}
  };
  const done = { completed:true, confirmedBytes:String(size), transferredBytes:String(size), totalBytes:String(size) };
  class Queue {
    async upload(t,fd,opts,renew,onProgress) {
      assert.equal(fd,10); assert(opened.has(fd)); assert.equal(opts.directory,dir);
      assert.equal(opts.partBytes,5*1024*1024);
      assert.equal(t.objectKey,run+'/data'); assert.equal(t.endpoint,play?'https://play.min.io':'http://127.0.0.1:19640');
      assert.equal(t.bucket,play?'ft-'+run:'ft-harmony-test'); calls.push(['upload']);
      this.report(onProgress);
      if(config.uncertain) throw new Error('FT_UNCERTAIN');
      if(config.failed) throw new Error('FT_S3_FAILED');
      return done;
    }
    async download(t,name,opts,renew,onProgress) {
      assert.equal(t.objectKey,run+'/data'); assert.equal(name,'download.bin');
      assert.equal(opts.partBytes,play?256*1024:5*1024*1024);
      calls.push(['download']); this.report(onProgress); return done;
    }
    report(listener) {
      // 在途字节先于分片确认，进度条可以提前到达文件末尾，但不能提前显示合并成功。
      for(const [live,saved] of [[0,0],[65536,0],[5*1024*1024,5*1024*1024],[size,5*1024*1024],[size,size]]) {
        listener({...done,confirmedBytes:String(saved),transferredBytes:String(live),completed:false,
          bytesPerSecond:live===0?null:4096,remainingSeconds:live===size?null:23});
      }
    }
    async close() {}
  }
  const modules = {
    '@ohos.security.certManager': {default:{CertType:{CA_CERT_SYSTEM:1},getCertificateStorePath:()=>'/system/ca'}},
    '@kit.ArkTS':{util:{generateRandomUUID:()=>run}},
    '@kit.CoreFileKit':{fileIo:io},
    'libs3probe.so':{default:probe},
    'aws-s3-file-transfer':{TransferQueue:Queue,
      ResumableTransfer:{verifyUpload:async () => {calls.push(['verify']);return done;},
        cleanup:async () => {calls.push(['abort']);}},
      TransferStore:{ acknowledge:async (dir,scope,id) => calls.push(['ack',id]),
        unfinished:async () => [run+'-up'], cancel:async () => calls.push(['cancel']) }}
  };
  const api={};
  compileFunction(code,['exports','require','canIUse'])(api, name => modules[name],()=>true);
  const ctrl = new api.ManualTransfer('/app',s=>states.push(s));
  if(!play) ctrl.setPublic(false);
  return {ctrl,states,config,calls,opened,latest:()=>states.at(-1), count:name=>calls.filter(c=>c[0]===name).length};
};
test('Play 选中后锁定目标，首次上传创建随机桶，重试和下载只续签，清理不访问本机服务', async () => {
  const r=make(true); await r.ctrl.select(uri);
  assert(r.latest().usePlay); assert.equal(r.count('public'),0);
  r.ctrl.setPublic(false); assert(r.latest().usePlay);
  r.config.failed=true; await r.ctrl.upload(); assert(!r.latest().uploaded);
  r.config.failed=false; await r.ctrl.upload(); await r.ctrl.download();
  assert(r.latest().verified); assert.equal(r.count('publicDelete'),1);
  assert.deepEqual(r.calls.filter(c=>c[0]==='public').map(c=>c[1]),[true,false,false]);
  for(const op of ['grant','write','delete']) assert.equal(r.count(op),0);
  assert.doesNotMatch(JSON.stringify(r.states),/publicID|publicToken|publicKey|file:\/\//);
  await r.ctrl.reset(); r.ctrl.setPublic(false); assert(!r.latest().usePlay);
});
test('公网授权失败不尝试其他服务，也不删除未确认创建的桶', async () => {
  const r=make(true); r.config.online=false; await r.ctrl.select(uri); await r.ctrl.upload();
  assert.match(r.latest().error,/MinIO Play/); await r.ctrl.reset();
  for(const op of ['grant','delete','publicDelete','upload']) assert.equal(r.count(op),0);
});
test('Play 清理失败时保留同一轮次，恢复网络后可再次确认清理', async () => {
  const r=make(true); await r.ctrl.select(uri); await r.ctrl.upload(); r.config.deleteFailed=true;
  await r.ctrl.download();
  assert(r.latest().cleanupPending && r.latest().verified);
  await r.ctrl.reset(); r.ctrl.setPublic(false);
  assert(r.latest().cleanupPending && r.latest().usePlay);
  r.config.deleteFailed=false; await r.ctrl.reset();
  assert(!r.latest().selected && !r.latest().cleanupPending);
  assert.equal(r.count('publicDelete'),3); assert.equal(r.count('remove'),1);
  assert.doesNotMatch(JSON.stringify(r.states),/privateToken/);
});
test('只读 URI 不复制，选中不上传，连续点击去重，确认所有字节之后再看最终结果', async () => {
  const r=make();
  await r.ctrl.select(uri); await r.ctrl.download();
  assert(r.latest().selected); assert.equal(r.count('grant'),0); assert.equal(r.count('write'),0);
  await Promise.all([r.ctrl.upload(),r.ctrl.upload()]);
  assert.equal(r.count('upload'),1); assert.equal(r.count('write'),0);
  assert(r.states.some(s=>s.sent===65536 && s.status==='上传中' && !s.uploaded));
  assert(r.states.some(s=>s.sent===5*1024*1024 && s.speed===4096 && s.remaining===23));
  assert(r.states.some(s=>s.sent===size && s.status==='上传中'));
  assert(r.states.some(s=>s.sent===size && s.status==='正在确认上传结果'));
  assert(r.states.some(s=>s.sent===size && !s.uploaded)); assert(r.latest().uploaded);
  assert.equal(r.count('download'),0); assert.equal(r.count('delete'),0);
  await Promise.all([r.ctrl.download(),r.ctrl.download()]);
  assert.equal(r.count('download'),1); assert(r.latest().verified); assert.equal(r.latest().received,size);
  assert(r.states.some(s=>s.received===65536 && s.status==='下载中' && !s.verified));
  assert(r.states.some(s=>s.received===size && s.status==='下载中'));
  assert(r.states.some(s=>s.received===size && s.status==='正在保存下载文件'));
  assert.deepEqual(r.calls.filter(c=>c[0]==='ack').map(c=>c[1]),[run+'-up',run+'-down']);
  assert.equal(r.count('delete'),1); assert.equal(r.count('remove'),1); assert.equal(r.opened.size,0);
  assert.doesNotMatch(JSON.stringify(r.states),/privateKey|privateToken|privateID|file:\/\/|\/app\//);
  await r.ctrl.reset(); assert(!r.latest().selected); assert.equal(r.count('delete'),1);
});
test('取消、空文件和源内容变化均不得发出请求', async () => {
  const r=make();
  await r.ctrl.select(''); assert.equal(r.count('open'),0);
  r.config.length=0; await r.ctrl.select(uri); assert(!r.latest().selected);
  r.config.length=size; await r.ctrl.select(uri); r.config.changed=true; await r.ctrl.upload();
  assert(r.latest().error); assert.equal(r.count('grant'),0); assert.equal(r.opened.size,0);
});
test('服务未开可重试，合并结果未知时须核实，校验失败不确认结果', async () => {
  const r=make(); await r.ctrl.generate();
  assert.equal(r.calls.filter(c=>c[0]==='write').reduce((n,c)=>n+c[2],0),size);
  r.config.online=false; await r.ctrl.upload();
  assert.match(r.latest().error,/启动传输验证/); assert.equal(r.count('upload'),0);
  r.config.online=true; r.config.uncertain=true; await r.ctrl.upload();
  assert(r.latest().uncertain); assert(!r.latest().uploaded);
  await r.ctrl.upload(); assert.equal(r.count('verify'),1); assert.equal(r.count('upload'),1);
  r.config.mismatch=true; await r.ctrl.download();
  assert(!r.latest().verified); assert(r.latest().error); assert.equal(r.count('ack'),0);
  await r.ctrl.reset(); assert.equal(r.count('delete'),1); assert.equal(r.opened.size,0);
});
test('失败后重置只撤回本轮资源，页面销毁后不再传输',async()=>{
  const r=make(); await r.ctrl.select(uri); r.config.failed=true; await r.ctrl.upload();
  assert(!r.latest().uploaded); await r.ctrl.reset();
  assert.equal(r.count('cancel'),1); assert.equal(r.count('abort'),1); assert.equal(r.count('remove'),1);
  r.ctrl.dispose(); const n=r.calls.length; await r.ctrl.generate(); await r.ctrl.upload();
  assert.equal(r.calls.length,n);
});
"""
