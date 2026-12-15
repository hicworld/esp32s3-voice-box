"""Flash the built DIY image bundle through one explicitly selected USB COM port.

FirmwareFlasher.snapshot() reports firmware, ports and job as JSON-ready data.
start(port) returns the same shape. Invalid or missing ports raise ValueError,
busy or closed instances raise RuntimeError, and unavailable build artifacts or
tools raise OSError. close() lets an active job finish within its process timeout.
"""

from contextlib import contextmanager
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import threading
import time


FLASH_ARGS = ("--flash_mode", "dio", "--flash_size", "2MB", "--flash_freq", "80m")
FLASH_FILES = (
    ("bootloader", "0x0", "bootloader/bootloader.bin", 0x8000),
    ("partition-table", "0x8000", "partition_table/partition-table.bin", 0x1000),
    ("app", "0x10000", "esp32s3_usb_voice_diy.bin", 0x1F0000),
)
FLASH_LABEL = "ESP32-S3 USB 变声器 · DIO / 2 MB / 80 MHz"
FLASH_TIMEOUT = 120
PROBE_TIMEOUT = 5
LOG_LIMIT = 16_384
CACHE_SECONDS = 3
COM_PORT = re.compile(r"COM[1-9][0-9]{0,3}")
HIDDEN_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
PORT_QUERY = """
import json
from importlib.metadata import version
import esptool
from serial.tools import list_ports

ports = [dict(name=p.device, description=p.description)
         for p in list_ports.comports() if p.vid is not None and p.pid is not None]
print(json.dumps(dict(version=version('esptool'), ports=ports)))
"""


def _fixed_file(build, relative, maximum):
    path = build / relative
    try:
        if path.resolve(strict=True) != path or not path.is_file():
            raise OSError("不是项目构建目录内的普通文件")
        with path.open("rb") as source:
            data = source.read(maximum + 1)
    except (OSError, RuntimeError) as error:
        raise OSError(f"找不到或无法读取 build/{relative}，请重新编译。") from error
    if not 0 < len(data) <= maximum:
        raise OSError(f"build/{relative} 的大小不符合烧录配方，请重新编译。")
    return data


def _load_images(project):
    build = project / "build"
    try:
        if build.resolve(strict=True) != build or not build.is_dir():
            raise OSError("构建目录不在当前项目内")
    except (OSError, RuntimeError) as error:
        raise OSError("请先在当前项目中运行 ESP-IDF build，生成本地 build 目录。") from error
    try:
        manifest = json.loads(_fixed_file(build, "flasher_args.json", 65_536))
    except (ValueError, UnicodeError) as error:
        raise OSError("build/flasher_args.json 无法解析，请重新编译。") from error

    if not isinstance(manifest, dict) or (
        manifest.get("flash_files") != {offset: name for _, offset, name, _ in FLASH_FILES}
        or manifest.get("write_flash_args") != list(FLASH_ARGS)
        or manifest.get("flash_settings") != {"flash_mode": "dio", "flash_size": "2MB", "flash_freq": "80m"}
        or manifest.get("extra_esptool_args") != {
            "chip": "esp32s3", "before": "default_reset", "after": "hard_reset", "stub": True,
        }
    ):
        raise OSError("构建清单与 ESP32-S3 的固定烧录配方不符，请检查目标和 Flash 配置。")

    images = []
    for section, offset, name, maximum in FLASH_FILES:
        entry = manifest.get(section)
        if not isinstance(entry, dict) or entry.get("offset") != offset or entry.get("file") != name or (
            entry.get("encrypted") is not False and entry.get("encrypted") != "false"
        ):
            raise OSError("构建清单的镜像位置或加密设置不符合固定烧录配方。")
        data = _fixed_file(build, name, maximum)
        if section != "partition-table" and (
            len(data) < 24 or data[0] != 0xE9 or int.from_bytes(data[12:14], "little") != 9
        ):
            raise OSError(f"build/{name} 不是 ESP32-S3 镜像，请检查编译目标。")
        images.append((offset, Path(name).name, data))

    # The application must fit its factory partition. The partition table itself
    # is limited to one sector so writing it cannot erase the following NVS.
    table = images[1][2]
    app_size = len(images[2][2])
    for index in range(0, len(table) - 31, 32):
        magic, kind, subtype, offset, size, _, flags = struct.unpack_from("<HBBII16sI", table, index)
        if magic != 0x50AA:
            break
        if (kind, subtype, offset) == (0, 0, 0x10000) and app_size <= size <= 0x1F0000 and not flags & 1:
            return images
    raise OSError("分区表中没有可容纳该应用的 0x10000 工厂分区，请重新编译。")


class FirmwareFlasher:
    def __init__(self, project: Path):
        self.project = Path(project).resolve()
        self._lock = threading.Lock()
        self._inventory_lock = threading.Lock()
        self._starting = False
        self._serial_busy = False
        self._closed = False
        self._thread = None
        self._python = None
        self._inventory = None
        self._inventory_time = 0.0
        self._job = {"status": "idle", "port": "", "log": "", "returncode": None}

    def _list_ports(self):
        candidates = (self._python, Path(sys.executable))
        for python in dict.fromkeys(candidates):
            if not python or not python.is_file():
                continue
            try:
                result = subprocess.run(
                    [str(python), "-I", "-c", PORT_QUERY], cwd=self.project,
                    stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                    timeout=PROBE_TIMEOUT, check=True, creationflags=HIDDEN_WINDOW,
                )
                inventory = json.loads(result.stdout)
                version = inventory["version"]
                if not version.startswith("4."):
                    continue
                ports = {}
                for item in inventory["ports"]:
                    name = item["name"].upper()
                    if COM_PORT.fullmatch(name):
                        description = " ".join(str(item["description"] or name).split())[:160]
                        ports[name] = {"name": name, "description": description}
                self._python = python
                return python, sorted(ports.values(), key=lambda item: int(item["name"][3:]))
            except (OSError, ValueError, TypeError, KeyError, AttributeError, subprocess.SubprocessError):
                continue
        self._python = None
        raise OSError("无法读取 USB 串口。请检查本机是否有可用的 esptool 4.x 和 pyserial。")

    def _inspect(self, refresh=False):
        # Cache passive polling only. Every start reads the current bundle and USB list.
        with self._inventory_lock:
            if (not refresh and self._inventory is not None and
                    time.monotonic() - self._inventory_time < CACHE_SECONDS):
                return self._inventory
            images, python, ports, error = None, None, [], ""
            try:
                images = _load_images(self.project)
            except OSError as failure:
                error = str(failure)
            try:
                python, ports = self._list_ports()
            except OSError as failure:
                error = error or str(failure)
            firmware = {"ready": not error, "label": FLASH_LABEL, "error": error}
            self._inventory = firmware, ports, python, images
            self._inventory_time = time.monotonic()
            return self._inventory

    def _snapshot_locked(self, inventory):
        firmware, ports, _, _ = inventory
        return {"firmware": dict(firmware), "ports": [dict(port) for port in ports],
                "job": dict(self._job), "serial_busy": self._serial_busy}

    def snapshot(self):
        inventory = self._inspect()
        with self._lock:
            return self._snapshot_locked(inventory)

    @staticmethod
    def _normalize_port(port):
        if not isinstance(port, str) or not COM_PORT.fullmatch(port.upper()):
            raise ValueError("请选择列表中的 USB 串口。")
        return port.upper()

    @contextmanager
    def serial_session(self, port):
        port = self._normalize_port(port)
        with self._lock:
            if self._closed:
                raise RuntimeError("串口服务正在关闭。")
            if self._serial_busy or self._starting or self._job["status"] == "running":
                raise RuntimeError("串口正在使用，请等待烧录或 Wi-Fi 操作完成。")
            self._serial_busy = True
        try:
            with self._inventory_lock:
                python, ports = self._list_ports()
            if port not in {item["name"] for item in ports}:
                raise ValueError("找不到所选 USB 串口，请重新连接 UART 口并刷新列表。")
            yield python, port
        finally:
            with self._lock:
                self._serial_busy = False

    def start(self, port):
        port = self._normalize_port(port)
        with self._lock:
            if self._closed:
                raise RuntimeError("烧录服务正在关闭。")
            if self._serial_busy:
                raise RuntimeError("串口正在配网，请等待 Wi-Fi 操作完成。")
            if self._starting or self._job["status"] == "running":
                raise RuntimeError("已有烧录任务，请等待完成。")
            self._starting = True
        try:
            inventory = self._inspect(refresh=True)
            firmware, ports, python, images = inventory
            if not firmware["ready"]:
                raise OSError(firmware["error"])
            if port not in {item["name"] for item in ports}:
                raise ValueError("找不到所选 USB 串口，请重新连接开发板并刷新列表。")
            with self._lock:
                if self._closed:
                    raise RuntimeError("烧录服务正在关闭。")
                self._job = {"status": "running", "port": port, "log": f"准备烧录 {port}。\n", "returncode": None}
                thread = threading.Thread(target=self._flash, args=(python, port, images), name="diy-firmware-flash")
                try:
                    thread.start()
                except RuntimeError as error:
                    self._job.update(status="failed", log="无法启动烧录后台任务。\n")
                    raise OSError("无法启动烧录后台任务。") from error
                self._thread = thread
                return self._snapshot_locked(inventory)
        finally:
            with self._lock:
                self._starting = False

    def _append(self, message):
        with self._lock:
            self._job["log"] = (self._job["log"] + message)[-LOG_LIMIT:]

    def _read_output(self, output):
        with output:
            for line in output:
                self._append(line)

    def _flash(self, python, port, images):
        code = None
        error = ""
        try:
            # Flash the checked bytes, even if a later build replaces project files.
            with tempfile.TemporaryDirectory(prefix="diy_voice_flash_") as directory:
                stage = Path(directory)
                arguments = [str(python), "-I", "-u", "-m", "esptool", "--chip", "esp32s3",
                             "--port", port, "--baud", "921600", "--before", "default_reset",
                             "--after", "hard_reset", "write_flash", *FLASH_ARGS]
                for offset, filename, data in images:
                    (stage / filename).write_bytes(data)
                    arguments.extend((offset, filename))
                config = stage / "esptool.cfg"
                config.write_text("[esptool]\n", encoding="utf-8")
                env = {key: value for key, value in os.environ.items() if not key.upper().startswith("ESPTOOL_")}
                env["ESPTOOL_CFGFILE"] = str(config)
                with subprocess.Popen(
                    arguments, cwd=stage, env=env, stdin=subprocess.DEVNULL,
                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, encoding="utf-8",
                    errors="replace", creationflags=HIDDEN_WINDOW,
                ) as process:
                    reader = threading.Thread(target=self._read_output, args=(process.stdout,), daemon=True)
                    reader.start()
                    try:
                        code = process.wait(timeout=FLASH_TIMEOUT)
                    except subprocess.TimeoutExpired:
                        error = "烧录超时，已停止工具。请检查 USB 串口和开发板后重试。"
                        process.kill()
                        code = process.wait()
                    reader.join()
        except (OSError, RuntimeError, subprocess.SubprocessError) as failure:
            error = f"无法完成烧录。{failure}"
        finally:
            succeeded = code == 0 and not error
            with self._lock:
                if succeeded:
                    message = "烧录完成，开发板正在重启。"
                else:
                    message = error or f"烧录工具退出，返回码 {code}。请查看上方日志。"
                self._job["log"] = (self._job["log"] + "\n" + message + "\n")[-LOG_LIMIT:]
                self._job.update(status="succeeded" if succeeded else "failed", returncode=code)

    def close(self):
        """Reject new starts and wait for a running flash to exit safely."""
        with self._lock:
            self._closed = True
            thread = self._thread
        if thread is not None:
            thread.join()
