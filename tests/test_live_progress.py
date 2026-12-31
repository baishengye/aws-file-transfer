"""对原生诊断采样的判定做离线回归，不需要启动设备或 RustFS。"""
from pathlib import Path
import runpy
import unittest

_ios = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'scripts' / 'test-ios.py'))
summarize = _ios['live_progress']


class LiveProgressTest(unittest.TestCase):
    def test_heartbeat_keeps_real_byte_position(self):
        # 网络暂时停顿时可重复读数，恢复后仍需看到至少三个不同位置。
        summary = summarize([[201, 16], [401, 32], [1403, 32], [1604, 48]])
        self.assertEqual((summary['count'], summary['distinct']), (4, 3))
        self.assertEqual((summary['median_ms'], summary['max_interval_ms']), (201, 1002))

    def test_heartbeat_alone_does_not_prove_progress(self):
        with self.assertRaises(_ios['Error']):
            summarize([[201, 16], [1202, 16], [2203, 16]])

    def test_reject_invalid_first_part_evidence(self):
        # 限速基线没有重试。首片结束、逆序或两次相邻事件间隔过大均不能算通过。
        for point in [[600, 5242880], [600, 1], [400, 3], [1600, 3]]:
            with self.subTest(point=point), self.assertRaises(_ios['Error']):
                summarize([[200, 1], [400, 2], point])
