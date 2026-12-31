"""使用 DevEco 自带的 Node 和 TypeScript 离线验证 HAR 客户端。"""
import os
from pathlib import Path
import subprocess
import unittest


ROOT = Path(__file__).resolve().parents[1]


class HarmonyClientTests(unittest.TestCase):
    def test_transfer_client_contract(self):
        studio = Path(os.getenv("DEVECO_CONTENTS", "/Applications/DevEco-Studio.app/Contents"))
        sdk = Path(os.getenv("DEVECO_SDK_HOME", studio / "sdk"))
        node = studio / "tools/node/bin/node"
        compiler = sdk / "default/openharmony/ets/build-tools/ets-loader/node_modules/typescript/lib/typescript.js"
        if not node.is_file() or not os.access(node, os.X_OK):
            self.skipTest("未找到 DevEco 自带的 Node，请检查 DEVECO_CONTENTS")
        if not compiler.is_file():
            self.skipTest("未找到 DevEco 自带的 TypeScript，请检查 DEVECO_SDK_HOME")

        # 使用项目的真实入口，不依赖已打包的 HAR、手机或测试存储服务。
        contract = ROOT / "tests/harmony_client_contract.cjs"
        entry = ROOT / "platforms/harmony/transfer/Index.ets"
        result = subprocess.run(
            [node, "--unhandled-rejections=strict", contract, compiler.resolve(), entry],
            cwd=ROOT, text=True, capture_output=True, timeout=30,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertRegex(result.stdout, r"(?m)^# pass [1-9]\d*$", "Node 未报告任何通过的客户端用例")


if __name__ == "__main__":
    unittest.main()
