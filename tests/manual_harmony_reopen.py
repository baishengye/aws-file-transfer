"""仅在 GUI 验收时显式调用，重新打开用户已在诊断界面授权的测试文件。
不要在自动合成数据测试中调用。界面内容不得输出到日志。
"""
import json
from pathlib import Path
import re
import runpy
import secrets
import time

runner = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'scripts/test-harmony.py'))
bundle = runner['BUNDLE']


def panel(device):
    path = '/data/local/tmp/s3-panel-' + secrets.token_hex(12) + '.json'
    result = device.shell(f'uitest dumpLayout -b {bundle} -p {path} && cat {path}; rm -f {path}')
    if '{' not in result:
        raise SystemExit("Diagnostic app not visible")
    items = []
    def read(node):
        items.append(node['attributes'])
        for child in node.get('children', []):
            read(child)
    read(json.loads(result[result.index('{'):]))
    if not any(x.get('text', '').startswith('02   文件选择器') for x in items):
        raise SystemExit("Diagnostics panel not visible")
    return items


def main():
    device = runner['Device']()
    if device.mappings():
        raise SystemExit('Finish the USB fixture test first')
    device.stop()
    device.shell(f'aa start -a EntryAbility -b {bundle}')
    time.sleep(2)
    buttons = [item for item in panel(device) if item.get('text') == '重开上次文件'
               and item.get('type') == 'Button' and item.get('enabled') == 'true']
    if len(buttons) != 1:
        raise SystemExit('Reopen button unavailable')
    left, top, right, bottom = map(int, re.findall(r'-?\d+', buttons[0]['bounds']))
    if top <= 0 or bottom - top < 70 or right <= left:
        raise SystemExit('Reopen button obscured')
    device.shell(f'uitest uiInput click {(left+right)//2} {(top+bottom)//2}')
    for _ in range(12):
        time.sleep(1)
        texts = [a.get('text', '') for a in panel(device) if a.get('type') == 'Text']
        if any(s.startswith('跨次重开校验通过') for s in texts):
            print('PASS process_reopen=1 identity_match=1')
            return
        if any('失败' in s or '不一致' in s or '无法完整读取' in s for s in texts):
            raise SystemExit('File could not be reopened or content changed')
    raise SystemExit('No confirmation of content match')


if __name__ == '__main__':
    main()
