"""Build a Windows x64 portable ZIP from clean firmware and a vetted runtime.

The runtime directory must contain CPython 3.11.2 and the exact packages below.
The ZIP is deterministic for identical input files. No installation is performed.
"""

import argparse
from email.parser import BytesParser
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import zipfile

from firmware_flash import FLASH_FILES, _load_images

PROJECT = Path(__file__).resolve().parents[1]
PACKAGE = "ESP32-S3-Voice-Box"
EXCLUDED = {"__pycache__", ".pytest_cache", "test", "tests", "ensurepip"}
VERSIONS = {
    "bitarray": "3.10.1", "bitstring": "4.4.0", "cffi": "2.1.1",
    "cryptography": "44.0.3", "ecdsa": "0.19.2", "esptool": "4.12.0",
    "intelhex": "2.3.0", "pycparser": "3.0", "pyserial": "3.5",
    "pyyaml": "6.0.3", "reedsolo": "1.7.0", "six": "1.17.0", "tibs": "0.5.7",
}
PROJECT_FILES = (
    "main/index.html", "tools/monitor_server.py", "tools/firmware_flash.py",
    "tools/wifi_serial.py", "tools/flash_panel.html", "tools/portable_launcher.py",
    "tools/windows_licenses/pyserial-LICENSE.txt",
)
RUNTIME_CHECK = """
from pathlib import Path
import importlib.util
import json
import platform
import sys
import esptool
from serial.tools import list_ports
from cryptography.hazmat.bindings._rust import openssl
root = Path(sys.executable).resolve().parent
assert sys.version_info[:3] == (3, 11, 2) and platform.machine() == 'AMD64'
assert all(Path(p).resolve().is_relative_to(root) for p in sys.path)
assert importlib.util.find_spec('pip') is None
assert len(list((root / 'Lib/site-packages/esptool/targets/stub_flasher').rglob('*.json'))) == 28
print(json.dumps({'python': platform.python_version(), 'esptool': esptool.__version__,
                  'ports_enumerated': len(list_ports.comports())}))
"""
INSTRUCTIONS = """ESP32-S3 变声盒调试工具 · Windows x64

1. 完整解压 ZIP，双击“启动调试页.cmd”。使用期间保持窗口打开。
2. 首次使用没有预设设备 IP。在 USB 配网页面选择 UART 串口，读取盒子状态。
   如果还没联网，扫描 2.4 GHz Wi-Fi、填写密码并保存，再读取新地址。
3. 电脑和盒子接入同一局域网后，可以选择预设、调参和静音。
4. 耳机返听需要把盒子的原生 USB 音频口接电脑，选择 USB 麦克风和耳机。
5. 烧录使用 UART 口，会重启盒子。请先停止返听，关闭占用串口的软件。
   此包包含的公开固件没有编译时 Wi-Fi 名称和密码，配网信息保存在盒子的 NVS。

需要 Windows 10/11 x64、可用的浏览器及开发板所用 USB 串口驱动。
Python 和 esptool 已包含在包内。首次使用会请求浏览器麦克风权限。
请将包解压到当前用户可写目录，读取设备地址后会在本目录保存“设备地址.txt”。
按 Ctrl+C 关闭服务。更多项目说明请参见对应 GitHub Release 的源码。

随包组件、版本及许可证见 WINDOWS_THIRD_PARTY_NOTICES.txt、runtime/LICENSE.txt
及 runtime/Lib/site-packages 中各组件的源码、许可证和 dist-info 元数据。
"""


def checked_runtime(path):
    runtime = path.resolve(strict=True)
    for name in ("python.exe", "python311.dll", "LICENSE.txt", "Lib/site-packages"):
        if not (runtime / name).exists():
            raise ValueError(f"Runtime 缺少 {name}")
    found = {}
    for metadata in (runtime / "Lib/site-packages").glob("*.dist-info/METADATA"):
        message = BytesParser().parsebytes(metadata.read_bytes())
        found[message["Name"].lower().replace("_", "-")] = message["Version"]
    if found != VERSIONS:
        raise ValueError("Runtime 的依赖与锁定的 13 项版本不符。")
    return runtime


def check_public_firmware():
    header = PROJECT / "build/config/sdkconfig.h"
    configuration = header.read_text(encoding="utf-8")
    for key in ("CONFIG_DIY_WIFI_SSID", "CONFIG_DIY_WIFI_PASSWORD"):
        match = re.search(r"^#define\s+" + key + r"\s+([^\r\n]+)$", configuration, re.MULTILINE)
        if match is None or match[1].strip() != '\"\"':
            raise ValueError("公开固件必须使用空的 Wi-Fi 名称和密码，请清理构建后重新编译。")
    # Reuse the flasher's manifest, chip and factory-partition checks.
    return _load_images(PROJECT)


def copy_runtime(source, destination):
    def ignored(directory, names):
        return set(names) & EXCLUDED
    shutil.copytree(source, destination, ignore=ignored)
    if (destination / "Lib/site-packages/sitecustomize.py").exists():
        raise ValueError("Runtime 含额外的 sitecustomize.py。")


def copy_firmware_licenses(stage):
    description = json.loads((PROJECT / "build/project_description.json").read_text(encoding="utf-8"))
    sdk = Path(description["idf_path"]).resolve(strict=True)
    components = set(description["build_components"])
    files = {
        "esp-idf/LICENSE": sdk / "LICENSE",
        "usb_device_uac/LICENSE.txt": PROJECT / "managed_components/espressif__usb_device_uac/license.txt",
        "cmake_utilities/LICENSE.txt": PROJECT / "managed_components/espressif__cmake_utilities/license.txt",
        "tinyusb/LICENSE": PROJECT / "managed_components/espressif__tinyusb/LICENSE",
    }
    optional = {
        "lwip": "components/lwip/lwip/COPYING",
        "mbedtls": "components/mbedtls/mbedtls/LICENSE",
        "freertos": "components/freertos/FreeRTOS-Kernel/LICENSE.md",
        "newlib": "components/newlib/COPYING.NEWLIB",
        "json": "components/json/cJSON/LICENSE",
    }
    for component, relative in optional.items():
        if component in components and (sdk / relative).is_file():
            files[component + "/" + Path(relative).name] = sdk / relative
    for relative, source in files.items():
        destination = stage / "licenses/firmware" / relative
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, destination)


def package_files(stage, runtime, images):
    copy_runtime(runtime, stage / "runtime")
    for relative in PROJECT_FILES:
        source = PROJECT / relative
        destination = stage / relative
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, destination)
    for relative in ("LICENSE", "THIRD_PARTY_NOTICES.md"):
        if (PROJECT / relative).is_file():
            shutil.copy2(PROJECT / relative, stage / relative)
    copy_firmware_licenses(stage)
    (stage / "build").mkdir()
    shutil.copy2(PROJECT / "build/flasher_args.json", stage / "build/flasher_args.json")
    for entry, image in zip(FLASH_FILES, images):
        destination = stage / "build" / entry[2]
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_bytes(image[2])
    (stage / "使用说明.txt").write_text(INSTRUCTIONS, encoding="utf-8-sig")
    launcher = (
        '@echo off\r\nsetlocal\r\nchcp 65001 >nul\r\ncd /d "%~dp0"\r\n'
        '"%~dp0runtime\\python.exe" -E -s -B -u -X utf8 "%~dp0tools\\portable_launcher.py" %*\r\n'
        'if errorlevel 1 pause\r\n'
    )
    (stage / "启动调试页.cmd").write_bytes(launcher.encode("utf-8"))
    notices = [
        "Windows portable runtime third-party components", "",
        "CPython 3.11.2, Windows AMD64, PSF License Agreement.",
        "Python standard-library test/ensurepip/cache directories were omitted.",
        "Full Python notices and acknowledgements: runtime/LICENSE.txt.", "",
        "The following unmodified packages include their Python source, native extensions,",
        "resource files and installed distribution metadata. Their individual licenses apply.",
        "esptool is GPL-2.0-or-later. Its Python source and license are included.",
        "esptool source: https://github.com/espressif/esptool/tree/v4.12.0",
        "pyserial source/license: https://github.com/pyserial/pyserial/tree/v3.5",
        "Additional pyserial license copy: tools/windows_licenses/pyserial-LICENSE.txt.", "",
        "Firmware dependency license copies: licenses/firmware/.",
        "ESP-IDF source: https://github.com/espressif/esp-idf/tree/v5.4.3",
        "Managed dependency versions are pinned in the release source dependencies.lock.", "",
    ]
    notices += [f"{name} {version}" for name, version in sorted(VERSIONS.items())]
    (stage / "WINDOWS_THIRD_PARTY_NOTICES.txt").write_text("\n".join(notices) + "\n", encoding="utf-8")


def verify_runtime(stage):
    python = stage / "runtime/python.exe"
    env = {key: value for key, value in os.environ.items()
           if not key.upper().startswith(("PYTHON", "CONDA", "ESPTOOL"))}
    windows = Path(os.environ["SystemRoot"])
    env["PATH"] = os.pathsep.join((str(windows / "System32"), str(windows)))
    run = subprocess.run([str(python), "-B", "-I", "-c", RUNTIME_CHECK], cwd=stage,
                         env=env, check=True, capture_output=True, text=True, timeout=15)
    result = json.loads(run.stdout)
    if result["esptool"] != VERSIONS["esptool"]:
        raise ValueError("Runtime 中的 esptool 版本无效。")
    image = subprocess.run([str(python), "-B", "-I", "-m", "esptool", "--chip", "esp32s3",
                            "image_info", str(stage / "build/esp32s3_usb_voice_diy.bin")], cwd=stage,
                           env=env, check=True, capture_output=True, timeout=15)
    if (b"Checksum:" not in image.stdout or b"Validation Hash:" not in image.stdout
            or b"(invalid)" in image.stdout or image.stdout.count(b"(valid)") < 2):
        raise ValueError("应用镜像的 esptool 校验未通过。")
    return result


def write_zip(stage, output, runtime_info):
    hashes = {path.relative_to(stage).as_posix(): hashlib.sha256(path.read_bytes()).hexdigest()
              for path in sorted(stage.rglob("*")) if path.is_file()}
    manifest = {"format": 1, "runtime": {"python": runtime_info["python"], "packages": VERSIONS},
                "wifi_build_defaults": "empty", "files_sha256": hashes}
    (stage / "release-manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".esp32-package-", dir=output.parent) as temporary:
        archive_path = Path(temporary) / output.name
        with zipfile.ZipFile(archive_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
            for path in sorted(stage.rglob("*")):
                if not path.is_file():
                    continue
                entry = zipfile.ZipInfo(PACKAGE + "/" + path.relative_to(stage).as_posix(), (2026, 1, 1, 0, 0, 0))
                entry.create_system = 3
                entry.external_attr = 0o100644 << 16
                entry.compress_type = zipfile.ZIP_DEFLATED
                archive.writestr(entry, path.read_bytes(), compresslevel=9)
        checksum = hashlib.sha256(archive_path.read_bytes()).hexdigest()
        checksum_path = Path(temporary) / (output.name + ".sha256")
        checksum_path.write_text(f"{checksum}  {output.name}\n", encoding="ascii")
        archive_path.replace(output)
        checksum_path.replace(output.with_suffix(output.suffix + ".sha256"))
    return checksum


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", type=Path, required=True, help="经过核查的便携 Python runtime 目录")
    parser.add_argument("--output", type=Path, default=PROJECT / "dist/esp32s3-voice-box-windows-x64.zip")
    args = parser.parse_args()
    try:
        runtime = checked_runtime(args.runtime)
        images = check_public_firmware()
        with tempfile.TemporaryDirectory(prefix="esp32-public-windows-") as temporary:
            stage = Path(temporary) / PACKAGE
            stage.mkdir()
            package_files(stage, runtime, images)
            result = verify_runtime(stage)
            checksum = write_zip(stage, args.output.resolve(), result)
        print(json.dumps({"archive": str(args.output.resolve()), "sha256": checksum,
                          "runtime": result}, ensure_ascii=False))
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        parser.exit(1, f"打包失败：{error}\n")


if __name__ == "__main__":
    main()
