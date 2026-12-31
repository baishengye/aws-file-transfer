import { fileIo } from '@kit.CoreFileKit';
import { SmallObjectTransfer, S3Target, SmallObjectProgress } from 'aws-s3-file-transfer';
import s3probe from 'libs3probe.so';

// 直接调用宿主可用的 HAR 公开接口。只使用合成数据和回环服务签发的内存临时凭证。
export async function smallTest(directory: string, run: string): Promise<string> {
  const fixture = await s3probe.prepareSmall(directory, run);
  let step = 'expiration';
  try {
    const target: S3Target = {
      endpoint: 'http://127.0.0.1:19640',
      region: 'us-east-1',
      bucket: 'ft-harmony-test',
      objectKey: run + '/data',
      accessKeyId: fixture.accessKeyId,
      secretAccessKey: fixture.secretAccessKey,
      sessionToken: fixture.sessionToken,
      expirationUnixSeconds: Math.floor(Date.parse(fixture.expiration) / 1000)
    };
    if (!(target.expirationUnixSeconds > Date.now() / 1000)) {
      return 'FAIL step=expiration';
    }
    step = 'put';
    const events: string[] = [];
    const track = (progress: SmallObjectProgress): void => {
      if (!progress.completed && progress.totalBytes === null && progress.confirmedBytes === '0') events.push('start');
      else if (progress.completed && progress.totalBytes === '65536' && progress.confirmedBytes === '65536') {
        events.push('done');
      } else events.push('invalid');
    };
    const uploaded = await SmallObjectTransfer.put(target, fixture.source, track);
    if (uploaded.bytes !== 65536 || uploaded.httpStatus !== 200 || !uploaded.etag.length) {
      return 'FAIL step=put_metadata';
    }
    step = 'stale';
    // 使用旧 ETag 发起条件下载，确认版本不符时不会写入临时文件。
    let rejected = false;
    try {
      await SmallObjectTransfer.get(target, fixture.destination, '"stale"', track);
    } catch (err) {
      rejected = (err as Error).message === 'FT_CHANGED';
    }
    if (!rejected || fileIo.statSync(fixture.destination).size !== 0) {
      return 'FAIL step=stale';
    }
    step = 'get';
    const downloaded = await SmallObjectTransfer.get(target, fixture.destination, uploaded.etag, track);
    if (downloaded.bytes !== uploaded.bytes || downloaded.etag !== uploaded.etag || downloaded.httpStatus !== 200) {
      return 'FAIL step=get_metadata';
    }
    step = 'compare';
    const before = await s3probe.probe(fixture.source);
    const after = await s3probe.probe(fixture.destination);
    if (!/^65536#[0-9a-f]{64}$/.test(before) || after !== before) {
      return 'FAIL step=compare';
    }
    if (events.join(',') !== 'start,done,start,start,done') return 'FAIL step=small_progress';
    return 'PASS bytes=65536 stale=1 unchanged=1 sts=1 callbacks=' + events.length + ' final=2';
  } catch {
    return 'FAIL step=' + step;
  } finally {
    // 即使关闭源文件失败，也要释放目标文件描述符。
    try {
      fileIo.closeSync(fixture.source);
    } finally {
      fileIo.closeSync(fixture.destination);
    }
  }
}
