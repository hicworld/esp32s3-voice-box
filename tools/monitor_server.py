#!/usr/bin/env python3
"""Serve the DIY panel, its device proxy, USB flashing and Wi-Fi setup on localhost."""

import argparse
import json
import socket
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from tempfile import TemporaryDirectory
from urllib.error import HTTPError, URLError
from urllib.parse import urlsplit
from urllib.request import HTTPRedirectHandler, ProxyHandler, Request, build_opener

from firmware_flash import FirmwareFlasher
from wifi_serial import serial_command, validate_credentials

PROJECT = Path(__file__).resolve().parents[1]
PAGE = PROJECT / "main" / "index.html"
FLASH_PANEL = PROJECT / "tools" / "flash_panel.html"
DEVICE_ADDRESS = PROJECT / "设备地址.txt"
USB_ROUTES = ("/api/flash", "/api/wifi", "/api/wifi/status", "/api/wifi/scan")
MAX_CONTROL_BYTES = 1024
MAX_RESPONSE_BYTES = 65536
UPSTREAM_TIMEOUT = 2.0


def reject_nonfinite(value):
    raise ValueError("JSON 不支持非有限数值")


class NoRedirect(HTTPRedirectHandler):
    def redirect_request(self, request, fp, code, message, headers, new_url):
        return None


def device_url(value):
    try:
        if any(character.isspace() or ord(character) < 32 for character in value):
            raise ValueError("设备地址包含空白或控制字符")
        parts = urlsplit(value)
        valid = (
            parts.scheme in ("http", "https")
            and parts.hostname
            and parts.username is None
            and parts.password is None
            and parts.path in ("", "/")
            and not parts.query
            and not parts.fragment
        )
        # Accessing port also validates its numeric value and range.
        parts.port
    except ValueError as error:
        raise argparse.ArgumentTypeError("设备地址格式错误") from error
    if not valid:
        raise argparse.ArgumentTypeError("设备地址应类似 http://192.168.1.123，包含地址与可选端口")
    return value.rstrip("/")


def default_device():
    try:
        address = DEVICE_ADDRESS.read_text(encoding="utf-8-sig").strip()
        if "://" not in address:
            address = "http://" + address
        return device_url(address)
    except (OSError, UnicodeError, argparse.ArgumentTypeError):
        return None


class PanelServer(ThreadingHTTPServer):
    def server_bind(self):
        if hasattr(socket, "SO_EXCLUSIVEADDRUSE"):
            # Windows SO_REUSEADDR otherwise lets two local panels share a port.
            self.allow_reuse_address = False
            self.socket.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        super().server_bind()


class PanelHandler(BaseHTTPRequestHandler):
    def log_message(self, format_string, *args):
        # One-second state polling should not fill the user's terminal.
        pass

    def reply(self, status, body, content_type="application/json; charset=utf-8"):
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Permissions-Policy", "microphone=(self), camera=(), speaker-selection=(self)")
        self.send_header(
            "Content-Security-Policy",
            "default-src 'self'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; "
            "connect-src 'self'; media-src blob:; frame-ancestors 'none'; base-uri 'none'",
        )
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def json_reply(self, status, value):
        self.reply(status, json.dumps(value, ensure_ascii=False, allow_nan=False).encode("utf-8"))

    def local_request(self):
        port = self.server.server_port
        allowed_hosts = {f"127.0.0.1:{port}", f"localhost:{port}"}
        if self.headers.get("Host", "").lower() not in allowed_hosts:
            self.json_reply(403, {"error": "请通过本机 127.0.0.1 或 localhost 地址访问。"})
            return False
        origin = self.headers.get("Origin")
        allowed_origins = {f"http://{host}" for host in allowed_hosts}
        if origin and origin not in allowed_origins:
            self.json_reply(403, {"error": "仅接受本机控制页面的请求。"})
            return False
        return True

    def proxy(self, route, body=None):
        if not self.server.device:
            self.json_reply(503, {"error": "请先通过 UART 读取盒子地址，或用 --device 指定设备地址。"})
            return
        request = Request(
            self.server.device + route,
            data=body,
            headers={"Accept": "application/json", "Content-Type": "application/json"},
            method="POST" if body is not None else "GET",
        )
        try:
            opener = build_opener(ProxyHandler({}), NoRedirect())
            try:
                upstream = opener.open(request, timeout=UPSTREAM_TIMEOUT)
            except HTTPError as error:
                upstream = error
            with upstream:
                status = upstream.code
                if 300 <= status < 400:
                    self.json_reply(502, {"error": "设备返回了重定向，请直接设置 ESP32 的 HTTP 地址。"})
                    return
                raw = upstream.read(MAX_RESPONSE_BYTES + 1)
            if len(raw) > MAX_RESPONSE_BYTES:
                raise ValueError("设备响应过大")
            value = json.loads(raw, parse_constant=reject_nonfinite)
            self.json_reply(status, value)
        except (socket.timeout, TimeoutError):
            self.json_reply(504, {"error": "ESP32 响应超时，请检查 Wi-Fi 与设备 IP。"})
        except (URLError, OSError):
            self.json_reply(502, {"error": "无法连接 ESP32，请检查电脑与盒子是否在同一 Wi-Fi，或通过 UART 读取盒子地址。"})
        except (ValueError, UnicodeError):
            self.json_reply(502, {"error": "设备没有返回有效 JSON，请确认地址指向变声器固件。"})

    def do_GET(self):
        if not self.local_request():
            return
        if self.path in ("/", "/index.html"):
            try:
                page = PAGE.read_bytes().replace(
                    b"</aside>", FLASH_PANEL.read_bytes() + b"\n    </aside>", 1
                )
                self.reply(200, page, "text/html; charset=utf-8")
            except OSError:
                self.json_reply(500, {"error": "找不到监听页或烧录面板，请在完整 DIY 项目中运行此脚本。"})
        elif self.path == "/api/state":
            self.proxy("/api/state")
        elif self.path == "/api/flash":
            self.json_reply(200, self.server.flasher.snapshot())
        else:
            self.json_reply(404, {"error": "页面不存在。"})

    def do_POST(self):
        if not self.local_request():
            return
        if self.path != "/api/control" and self.path not in USB_ROUTES:
            self.json_reply(404, {"error": "接口不存在。"})
            return
        if self.path in USB_ROUTES:
            expected_origin = "http://" + self.headers["Host"].lower()
            if self.headers.get("Origin") != expected_origin:
                self.json_reply(403, {"error": "请通过本机监听页操作 USB 串口。"})
                return
        if self.headers.get("Transfer-Encoding"):
            self.json_reply(400, {"error": "不支持分块请求。"})
            return
        try:
            length = int(self.headers.get("Content-Length", ""))
        except ValueError:
            self.json_reply(411, {"error": "请求需要有效的 Content-Length。"})
            return
        if length <= 0 or length > MAX_CONTROL_BYTES:
            self.json_reply(413, {"error": "控制请求应为 1 至 1024 字节。"})
            return
        content_type = self.headers.get("Content-Type", "").split(";", 1)[0].strip().lower()
        if content_type != "application/json":
            self.json_reply(415, {"error": "控制请求需要 application/json。"})
            return
        try:
            self.connection.settimeout(3)
            raw = self.rfile.read(length)
            if len(raw) != length:
                raise ValueError("请求不完整")
            patch = json.loads(raw, parse_constant=reject_nonfinite)
            if not isinstance(patch, dict):
                raise ValueError("控制请求应为 JSON 对象")
        except (ValueError, UnicodeError):
            self.json_reply(400, {"error": "控制请求需要有效的 JSON 对象。"})
            return
        except (socket.timeout, TimeoutError):
            self.json_reply(408, {"error": "读取控制请求超时。"})
            return
        if self.path == "/api/control":
            self.proxy("/api/control", raw)
            return
        if self.path != "/api/flash":
            self.wifi(patch)
            return
        if set(patch) != {"port"} or not isinstance(patch["port"], str):
            self.json_reply(400, {"error": "请选择一个已检测到的 USB 烧录串口。"})
            return
        try:
            result = self.server.flasher.start(patch["port"])
        except ValueError as error:
            self.json_reply(400, {"error": str(error)})
        except RuntimeError as error:
            self.json_reply(409, {"error": str(error)})
        except OSError as error:
            self.json_reply(503, {"error": str(error)})
        else:
            self.json_reply(202, result)

    def wifi(self, patch):
        setting = self.path == "/api/wifi"
        scanning = self.path == "/api/wifi/scan"
        fields = {"port", "ssid", "password"} if setting else {"port"}
        try:
            if set(patch) != fields:
                raise ValueError("请选择 USB 串口，配网时请填写 Wi-Fi 名称和密码。")
            credentials = (patch["ssid"], patch["password"]) if setting else None
            if setting:
                validate_credentials(*credentials)
            with self.server.flasher.serial_session(patch["port"]) as (python, port):
                result = serial_command(python, port, credentials, scan=scanning)
                if result.get("ok") and self.path == "/api/wifi/status":
                    address = "http://" + result["ip"] if result["ip"] else ""
                    if address:
                        with TemporaryDirectory(dir=DEVICE_ADDRESS.parent) as directory:
                            stage = Path(directory) / DEVICE_ADDRESS.name
                            stage.write_text(address + "\n", encoding="utf-8")
                            stage.replace(DEVICE_ADDRESS)
                        self.server.device = address
                    result["device"] = address
        except ValueError as error:
            self.json_reply(400, {"ok": False, "error": str(error)})
        except RuntimeError as error:
            self.json_reply(409, {"ok": False, "error": str(error)})
        except OSError as error:
            self.json_reply(503, {"ok": False, "error": str(error)})
        else:
            self.json_reply(200 if result.get("ok") else 502, result)


def main():
    parser = argparse.ArgumentParser(description="DIY USB 变声器电脑监听页面与控制代理")
    parser.add_argument("--device", type=device_url, default=default_device(),
                        help="ESP32 在同一 Wi-Fi 中的地址，默认读取设备地址.txt")
    parser.add_argument("--port", type=int, default=8766, help="本机端口，默认 8766")
    args = parser.parse_args()
    if not 1 <= args.port <= 65535:
        parser.error("端口应在 1 至 65535 之间")
    server = PanelServer(("127.0.0.1", args.port), PanelHandler)
    server.daemon_threads = True
    server.device = args.device
    server.flasher = FirmwareFlasher(PROJECT)
    print(f"控制设备 {args.device or '尚未选择'}")
    print(f"请在这台电脑的浏览器打开 http://127.0.0.1:{args.port}")
    print("将盒子原生 USB 接到电脑，戴上耳机，再在页面开始监听。按 Ctrl+C 退出。")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
        server.flasher.close()


if __name__ == "__main__":
    main()
