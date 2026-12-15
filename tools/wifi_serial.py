"""Read, scan or change Wi-Fi over the DIY box's 115200-baud UART bridge."""

from ipaddress import IPv4Address
import json
from pathlib import Path
import re
import secrets
import subprocess
import sys
import time

PREFIX = b"DIY_WIFI "
SSID_HEX = re.compile(rb"(?:[a-fA-F0-9]{2}){1,32}")
HEX_PSK = re.compile(rb"[a-fA-F0-9]{64}")
ACK_TIMEOUT = 5
SCAN_TIMEOUT = 14
MAX_NETWORKS = 24
DEVICE_ERRORS = {
    b"FORMAT": "盒子无法识别串口请求，请确认正在运行配套的新版固件。",
    b"SSID": "盒子拒绝了 Wi-Fi 名称，请检查名称和字节长度。",
    b"PASSWORD": "盒子拒绝了密码格式，请检查长度和字符。",
    b"STORAGE": "盒子无法保存 Wi-Fi 配置，请重启盒子后重试。",
    b"SCAN_BUSY": "盒子的 Wi-Fi 正在连接，请稍后重新扫描。",
    b"SCAN_FAILED": "盒子未能完成 Wi-Fi 扫描，请重试或手动填写网络名称。",
}


def validate_credentials(ssid, password):
    if not isinstance(ssid, str) or not isinstance(password, str):
        raise ValueError("请输入 Wi-Fi 名称和密码。")
    try:
        ssid_bytes = ssid.encode("utf-8")
        password_bytes = password.encode("ascii")
    except UnicodeError as error:
        raise ValueError("Wi-Fi 名称需为有效文本，密码需为 ASCII 字符。") from error
    if not 1 <= len(ssid_bytes) <= 32 or any(ord(char) < 32 or ord(char) == 127 for char in ssid):
        raise ValueError("Wi-Fi 名称需为 1 至 32 字节，且不能含控制字符。")
    printable_passphrase = 8 <= len(password_bytes) <= 63 and all(32 <= byte < 127 for byte in password_bytes)
    if password_bytes and not printable_passphrase and not HEX_PSK.fullmatch(password_bytes):
        raise ValueError("Wi-Fi 密码需为 8 至 63 位可打印 ASCII 字符，或 64 位十六进制。开放网络可留空。")
    return ssid_bytes, password_bytes


def serial_command(python, port, credentials=None, *, scan=False):
    # The child receives credentials on stdin. Its command line and error output
    # contain no credentials, and no settings are written on the computer.
    payload = {"port": port, "credentials": credentials, "scan": scan}
    try:
        result = subprocess.run(
            [str(python), "-B", "-I", str(Path(__file__).resolve())],
            input=json.dumps(payload).encode("ascii"), stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL, timeout=(SCAN_TIMEOUT if scan else ACK_TIMEOUT) + 4, check=True,
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
        )
        response = json.loads(result.stdout)
        if not isinstance(response, dict):
            raise ValueError
        return response
    except subprocess.TimeoutExpired as error:
        if scan:
            raise OSError("Wi-Fi 扫描超时，请稍后重试。") from error
        raise OSError("串口操作超时。请先读取盒子状态，再决定是否重试。") from error
    except (subprocess.SubprocessError, OSError, ValueError) as error:
        raise OSError("无法运行 USB 配网工具，请检查调试工具是否完整。") from error


def _parse_response(line, tag, setting):
    if not line.startswith(tag) or not line.endswith(b"\n"):
        return None
    fields = line[len(tag):].rstrip(b"\r\n").split(b" ")
    if fields[0] == b"ERROR" and len(fields) == 2:
        return {"ok": False, "error": DEVICE_ERRORS.get(fields[1], "盒子拒绝了串口请求。")}
    if setting:
        return {"ok": True, "saved": True} if fields == [b"SAVED"] else None
    if fields[0] != b"STATUS" or len(fields) != 3:
        return None
    name, ip = fields[1:]
    if name != b"-" and not SSID_HEX.fullmatch(name):
        return None
    try:
        ssid = "" if name == b"-" else bytes.fromhex(name.decode("ascii")).decode("utf-8", errors="replace")
        address = None if ip == b"-" else IPv4Address(ip.decode("ascii"))
    except ValueError:
        return None
    if address is not None and (address.is_unspecified or address.is_loopback or address.is_multicast
                                or address.is_reserved or address.is_link_local):
        return None
    return {"ok": True, "ssid": ssid, "ip": str(address) if address else ""}


def _parse_scan_response(line, tag, networks):
    if not line.startswith(tag) or not line.endswith(b"\n"):
        return None
    fields = line[len(tag):].rstrip(b"\r\n").split(b" ")
    if fields == [b"DONE"]:
        return {"ok": True, "networks": sorted(networks.values(), key=lambda ap: -ap["rssi"])}
    if fields[0] == b"ERROR" and len(fields) == 2:
        message = DEVICE_ERRORS.get(fields[1], "盒子未能扫描 Wi-Fi，请重试。")
        if fields[1] == b"FORMAT":
            message = "盒子还不支持扫描 Wi-Fi，请烧录新版固件。也可以手动填写 Wi-Fi 名称。"
        return {"ok": False, "error": message}
    if fields[0] != b"AP" or len(fields) != 4:
        return None
    name, signal, security = fields[1:]
    if not SSID_HEX.fullmatch(name) or not re.fullmatch(rb"-?[0-9]{1,3}", signal):
        return None
    rssi = int(signal)
    if not -128 <= rssi <= 0 or security not in (b"OPEN", b"SECURED"):
        return None
    try:
        ssid = bytes.fromhex(name.decode("ascii")).decode("utf-8")
        validate_credentials(ssid, "")
    except ValueError:
        return None
    previous = networks.get(ssid)
    if (previous is not None and rssi > previous["rssi"]) or (previous is None and len(networks) < MAX_NETWORKS):
        networks[ssid] = {"ssid": ssid, "rssi": rssi, "open": security == b"OPEN"}
    return None


def _exchange(connection, credentials, *, scan=False):
    tag = PREFIX + secrets.token_hex(8).encode("ascii") + b" "
    setting = credentials is not None
    if scan:
        request = b"SCAN"
    elif setting:
        ssid, password = validate_credentials(*credentials)
        request = b"SET " + ssid.hex().encode("ascii") + b" " + (password.hex().encode("ascii") or b"-")
    else:
        request = b"GET"
    packet = b"\n" + tag + request + b"\n"
    deadline = time.monotonic() + (SCAN_TIMEOUT if scan else ACK_TIMEOUT)
    next_send = 0
    networks = {}
    pending = b""
    discarding = False
    while time.monotonic() < deadline:
        now = time.monotonic()
        if now >= next_send:
            connection.write(packet)
            # Only status is retried while a board boots.
            next_send = deadline if setting or scan else now + 0.8
        data = connection.read_until(b"\n", size=256)
        if not discarding:
            pending += data
        if data.endswith(b"\n"):
            if not discarding and len(pending) <= 256:
                response = (_parse_scan_response(pending, tag, networks) if scan
                            else _parse_response(pending, tag, setting))
                if response is not None:
                    return response
            pending = b""
            discarding = False
        elif len(pending) >= 256:
            pending = b""
            discarding = True
    if scan:
        return {"ok": False, "error": "盒子未返回扫描结果。请确认 UART 接线和固件版本，再重新扫描。"}
    if setting:
        return {"ok": False, "error": "未收到保存回执。请先读取盒子状态，或确认已烧录新版固件并接在 UART 口。"}
    return {"ok": False, "error": "盒子没有响应。请确认已烧录新版固件、接在 UART 口，并退出串口监视器。"}


def _worker():
    import serial

    request = json.load(sys.stdin)
    try:
        with serial.Serial(baudrate=115200, timeout=0.25, write_timeout=0.75) as connection:
            connection.dtr = False
            connection.rts = False
            connection.port = request["port"]
            connection.open()
            connection.reset_input_buffer()
            result = _exchange(connection, request["credentials"], scan=request.get("scan", False))
    except (serial.SerialException, OSError):
        result = {"ok": False, "error": "无法使用串口。请检查 UART 线是否插好，并关闭占用该串口的软件。"}
    print(json.dumps(result))


if __name__ == "__main__":
    _worker()
