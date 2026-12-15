# Windows 便携包

先在干净构建中把 `CONFIG_DIY_WIFI_SSID` 和 `CONFIG_DIY_WIFI_PASSWORD` 留空，运行 ESP-IDF build。打包器读取 `build/config/sdkconfig.h` 并核对烧录清单，发现非空默认凭据会停止。

运行打包器的电脑需要 Python 3.11 或更新版本。目标电脑直接使用 ZIP 内的运行时。

```powershell
python -B tools/package_windows.py --runtime 'D:/vetted-python-runtime'
```

`--runtime` 指向已经核查的 Windows AMD64 CPython 3.11.2 目录，包含 `python.exe`、标准库、运行时 DLL 和打包器 `VERSIONS` 中锁定的 13 项依赖及其许可证、`.dist-info`、原生扩展和 esptool stub 资源。可以使用同版本已发布 ZIP 中的 `runtime` 目录再次打包。打包器不会安装依赖，完整组件版本和输入文件哈希会随包保留。

产物为 `dist/esp32s3-voice-box-windows-x64.zip` 和 `.zip.sha256`。相同输入文件使用固定 ZIP 时间戳与排序。同一 Python/zlib 工具版本下再次打包可比较 ZIP 哈希。

工程文件采用明确的白名单。不会包含本机 `sdkconfig`、ELF、录音、设备地址、NVS 备份或其他 dist 文件。新解压的工具从空设备地址开始，用户通过 UART 配网并读取 IP。包内服务只监听 localhost。

验收时完整解压到包含中文和空格的可写目录。使用包内 Python、清除全局 Python/ESP-IDF 环境并只保留 Windows 系统 PATH，运行 `tools/portable_launcher.py --no-browser --port 0`。检查首页、烧录清单和空地址提示。接入开发板后的音频、串口和烧录仍需按所用 Windows 驱动实测。
