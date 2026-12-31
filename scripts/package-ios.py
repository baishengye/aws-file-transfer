"""将交叉编译的动态库整理为扁平 iOS Framework，检查导出及诊断隔离。"""
from pathlib import Path
import plistlib
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def pack(build, variant, dest):
    sim = build.name == "iphonesimulator"
    probe = variant == "probe"
    if variant not in ("probe", "sdk") or build.name not in ("iphoneos", "iphonesimulator") or probe and not sim:
        raise ValueError("iOS 切片或构建类型错误")
    lib = build / variant / "AWSFT"
    exports = set(subprocess.check_output(["xcrun", "nm", "-gUj", lib], text=True).splitlines())
    classes = ["AWSFTTransfer", "AWSFTManagedTask"] + (["AWSFTFixture"] if probe else [])
    required = {"_OBJC_" + kind + "_$_" + name for kind in ("CLASS", "METACLASS") for name in classes}
    # RN 桥和直接调用 C API 的宿主依赖这些入口，打包时同时检查两个切片。
    public_c = {
        "_ft_s3_upload_fd_observed", "_ft_s3_download_file_observed",
        "_ft_s3_download_url_observed", "_ft_s3_cleanup_url", "_ft_store_open",
        "_ft_s3_upload_url_fd_observed", "_ft_scheduler_claim_url_upload", "_ft_scheduler_cancel_url_upload",
        "_ft_scheduler_claim", "_ft_scheduler_configure_ex", "_ft_scheduler_enqueue_ex",
        "_ft_store_queue_list",
    }
    if (not (required | public_c).issubset(exports)
            or any(not item.startswith("_ft_") for item in exports - required)):
        raise ValueError("符号缺失或私有实现泄露")
    contents = lib.read_bytes()
    if not probe and any(x in contents for x in (b"play.min.io", b"ft-local-test", b"http://127.0.0.1:", b"AWSFTFixture")):
        raise ValueError("正式 SDK 含诊断入口")
    if not probe and bytes(ROOT) in contents:
        raise ValueError("正式 SDK 含本机仓库路径")
    dest.mkdir(parents=True, exist_ok=True)
    framework = dest / "AWSFT.framework"
    if framework.exists():
        shutil.rmtree(framework)
    headers = framework / "Headers"
    headers.mkdir(parents=True)
    shutil.copy2(lib, framework / "AWSFT")
    public = [ROOT / "platforms/ios/AWSFTTransfer.h", *sorted((ROOT / "include").glob("*.h"))]
    if probe:
        public.append(ROOT / "examples/ios-probe/AWSFTFixture.h")
    for path in public:
        # 模块化头文件使用 Framework 限定名，避免引用宿主同名文件。
        source = path.read_text()
        for dependency in public:
            source = source.replace(f'#include "{dependency.name}"', f'#include <AWSFT/{dependency.name}>')
        (headers / path.name).write_text(source)
    (headers / "AWSFT.h").write_text("".join(f"#import <AWSFT/{p.name}>\n" for p in public))
    modules = framework / "Modules"
    modules.mkdir()
    (modules / "module.modulemap").write_text('framework module AWSFT {\n  umbrella header "AWSFT.h"\n  export *\n}\n')
    info = dict(CFBundleExecutable="AWSFT", CFBundleName="AWSFT", CFBundleIdentifier="io.awsft.transfer",
                CFBundleShortVersionString="0.5.0", CFBundleVersion="8", MinimumOSVersion="15.0",
                CFBundleInfoDictionaryVersion="6.0", CFBundlePackageType="FMWK",
                CFBundleSupportedPlatforms=["iPhoneSimulator" if sim else "iPhoneOS"])
    (framework / "Info.plist").write_bytes(plistlib.dumps(info))
    print(build.name, variant, len(contents), "bytes", len(exports), "exports")


if __name__ == "__main__":
    pack(Path(sys.argv[1]), sys.argv[2], Path(sys.argv[3]))
