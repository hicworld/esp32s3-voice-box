"""Open the bundled localhost panel with the packaged Python interpreter."""

import argparse
import errno
import webbrowser

from firmware_flash import FirmwareFlasher
from monitor_server import PROJECT, PanelHandler, PanelServer, default_device, device_url


def main():
    parser = argparse.ArgumentParser(description="ESP32-S3 变声盒便携调试工具")
    parser.add_argument("--device", type=device_url, help="本次启动使用的盒子 HTTP 地址")
    parser.add_argument("--port", type=int, default=8766, help="本机端口，0 表示自动选择")
    parser.add_argument("--no-browser", action="store_true", help="启动服务，稍后手动打开浏览器")
    args = parser.parse_args()
    if not 0 <= args.port <= 65535:
        parser.error("端口必须在 0 到 65535 之间。")
    try:
        server = PanelServer(("127.0.0.1", args.port), PanelHandler)
    except OSError as error:
        if error.errno != errno.EADDRINUSE and getattr(error, "winerror", None) != 10048:
            raise
        server = PanelServer(("127.0.0.1", 0), PanelHandler)
        print(f"端口 {args.port} 已占用，改用 {server.server_port}。")
    server.daemon_threads = True
    server.device = args.device or default_device()
    server.flasher = FirmwareFlasher(PROJECT)
    url = f"http://127.0.0.1:{server.server_port}/"
    print(f"本机调试页 {url}", flush=True)
    if server.device:
        print(f"当前盒子地址 {server.device}")
    else:
        print("请在页面通过 UART 读取盒子状态，或配置 Wi-Fi 后读取地址。")
    print("使用期间保持本窗口打开。按 Ctrl+C 退出。")
    try:
        if not args.no_browser:
            try:
                if not webbrowser.open(url):
                    print("请把本机调试页地址复制到浏览器打开。")
            except (OSError, webbrowser.Error):
                print("请把本机调试页地址复制到浏览器打开。")
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
        server.flasher.close()


if __name__ == "__main__":
    main()
