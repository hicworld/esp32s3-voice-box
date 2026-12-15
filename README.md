# ESP32-S3 变声盒

用 INMP441 收音，在 ESP32-S3 上处理人声，通过原生 USB 向电脑或手机提供一个 USB 麦克风。网页、Windows 本机工具和 Android App 负责调音、配网与固件更新。

```text
INMP441 ── I²S ──> ESP32-S3 ── 原生 USB ──> 录音或通话应用
                       ↑
                 Wi-Fi 网页调音
                       ↑
              浏览器 / Windows 工具 / Android App

UART 烧录口 <── USB 数据线 / 手机 OTG ──> 配网与固件更新
```

## 功能

- 48 kHz、16 位、单声道 USB 麦克风。
- 12 档音色预设，包含清晰原声、男变女、女变男、机器人、回响和对讲机。
- 音高 −24～+24 半音，共振峰 −6～+6 半音，步进 0.1 半音，可调音色、回响、颤音和机器人效果。
- 固定去直流高通，可选软噪声门与 AGC，手动增益、输出限幅和静音渐变。
- 网页显示电平、采集状态、参数应用与保存状态。调整停稳约两秒后写入 NVS，重启恢复。
- UART 配网支持扫描 2.4 GHz Wi-Fi、保存凭据和读取设备地址。音效预设保留当前增益、静音和人声整理设置。
- Windows 浏览器和 Android App 提供耳机试听。Android App 支持选择本项目的应用 `.bin` 并通过 UART 更新。

## 下载

在 [Releases](../../releases) 下载与你的使用方式对应的文件。

| 文件 | 用途 |
| --- | --- |
| `esp32s3-voice-box-android-v1.1.1.apk` | Android 控制台，支持 Android 8.0 及更新版本 |
| `esp32s3-voice-box-firmware.zip` | ESP32-S3 固件、分区表、引导程序及烧录参数 |
| `esp32s3-voice-box-windows-x64.zip` | Windows x64 便携调试工具，自带 Python 运行环境 |

下载固件后按包内说明烧录。Windows 便携工具解压后运行启动脚本，首次使用通过 UART 配置自己的网络。设备联网后的网页地址可以从 UART 读取，也可以在路由器设备列表中查找 `diy-voice`。

## 硬件接线

需要带原生 USB 接口的 ESP32-S3 开发板、INMP441 模块和支持数据传输的 USB 线。本项目使用以下引脚。

| INMP441 | ESP32-S3 |
| --- | --- |
| VDD | 3V3 |
| GND | GND |
| SCK | GPIO13 |
| WS | GPIO14 |
| SD | GPIO15 |
| L/R | GND |

L/R 接地，固件读取 I²S 左槽。I²S 使用 Philips 格式和两个 32 位槽，向 USB 输出单声道音频。

开发板两个 USB 口的用途如下，具体丝印以你的板子为准。

| 接口 | 用途 |
| --- | --- |
| 原生 USB／OTG | 连接电脑或手机，作为 USB 麦克风录音或试听 |
| UART／烧录口 | 烧录、日志和 Wi-Fi 配网，常见桥接芯片为 CH340 或 CP210x |

## 第一次使用

1. 烧录固件后，把 UART 口接电脑。打开 Windows 调试工具，选择对应串口并进入「Wi-Fi 配网」。关闭占用这个串口的串口监视器。
2. 点击「扫描 Wi-Fi」，选择盒子发现的网络，也可以手动填写。保存后盒子会重启。等待连接，点击「读取并切换地址」。
3. 让调音设备与盒子处于同一局域网。电脑或手机可以通过同一路由器的不同 Wi-Fi 频段接入，盒子使用 2.4 GHz。
4. 把原生 USB 口接到录音设备，在录音应用中选择盒子的 USB 麦克风。Windows 上通常显示为 `麦克风 (usb uac)`。
5. 先用「清晰原声」确认电平，再切换预设。看到「已保存 · 重启恢复」后可以断电。

更换网络时重复 UART 配网步骤。Wi-Fi 凭据和音效设置各自保存在 ESP32 的 NVS 中。

## 从源码编译固件

使用 ESP-IDF **5.4.3**。在已经加载该版本 ESP-IDF 环境的终端中，进入仓库根目录执行以下命令。

```sh
idf.py set-target esp32s3
idf.py build
idf.py -p COMx flash monitor
```

将 `COMx` 换成实际 UART 端口。串口日志使用 115200 波特率，退出 `monitor` 用 Ctrl+]。当前默认配置为 240 MHz CPU、10 ms 音频块和 48 kHz 单声道输入。

首次构建会根据 `main/idf_component.yml` 和 `dependencies.lock` 下载 USB 音频依赖。公开默认配置中的 Wi-Fi 名称和密码为空，烧录后通过 UART 配网即可。也可以用 `idf.py menuconfig` 中的 `DIY Voice Wi-Fi` 设置自己的编译默认值，生成的本地配置和固件需按个人配置保管。

主要构建产物如下。

```text
build/bootloader/bootloader.bin
build/partition_table/partition-table.bin
build/esp32s3_usb_voice_diy.bin
build/flasher_args.json
```

手机更新时选择 `esp32s3_usb_voice_diy.bin`。App 会检查 ESP32-S3 镜像、项目名称及校验值，并在擦写前核对目标分区表。更新写入 `0x10000` 起的应用分区，现有 NVS 设置可继续使用。

## 从源码启动 Windows 调试页

先安装 Python 3.11 和本机工具依赖，在仓库根目录运行以下命令。

```sh
python -m pip install -r tools/requirements.txt
python tools/monitor_server.py
```

在电脑浏览器打开 `http://127.0.0.1:8766/`。通过 UART 配网后点击「读取并切换地址」，工具会记住设备地址。已知盒子地址时，也可以启动时通过 `--device` 指定。

```sh
python tools/monitor_server.py --device http://DEVICE_IP
```

将 `DEVICE_IP` 换成盒子实际的 IPv4 地址。耳机试听需要在本机页面授权麦克风，明确选中盒子的 USB 麦克风和耳机，再点击开始。停止试听会释放输入和播放资源。

Windows 调试页的烧录入口使用本项目 `build` 中的完整固件，先完成固件编译，再连接 UART 口并核对所选串口。烧录过程中保持连接，等结果返回后切回原生 USB 录音。

## Android 控制台

App 通过局域网调整音效，通过手机 OTG 连接 UART 口配网和更新固件。配网完成后，将线接到盒子的原生 USB 音频口进行试听或在其他应用中使用。

安装、USB 授权、更新步骤与 Android 源码构建环境见 [mobile/README.md](mobile/README.md)。

## 实测与当前限制

Windows 上已经验证 USB 录音、网页调参、静音、NVS 保存与重启恢复。一次真人录音为 40.84 秒、1,960,320 帧，I²S 采集错误计数增量为零。该轮 DSP 墙钟观测中位数为 3.578 ms，开机累计最大值为 9.420 ms，音频块长为 10 ms。

自然人声模式约有 40 ms 算法缓冲。实际耳机返听还包含 USB、浏览器或 App、耳机的缓冲延迟。上述 DSP 计时覆盖块内处理，I²S 错误计数记录读取异常，端到端延迟和 USB 样本连续性需要单独测量。

男变女、女变男等音效仍在打磨，表现随说话人、发声方式和参数而变化。手机是否支持 USB 音频输入，以及微信等通话应用是否采用这只麦克风，需要在实际机型和应用中由通话对端确认。通话前试听完成后先停止试听，让通话应用获取输入。

## 代码入口

| 路径 | 内容 |
| --- | --- |
| `main/main.c` | I²S 采集、处理链、增益、限幅、静音和 USB 输出 |
| `main/natural_voice.c` | 自然人声的周期同步移调与共振峰处理 |
| `main/voice_effect.c` | 其他移调、音色、机器人、回响与颤音 |
| `main/mic_dc_filter.c`、`main/mic_processing.c` | 去直流、软噪声门与 AGC |
| `main/web_control.c`、`main/index.html` | HTTP 控制、状态和网页 |
| `main/wifi_provision.c`、`main/settings_store.c` | UART 配网与设置存储 |
| `tools/` | Windows 本机调试、配网和烧录工具 |
| `mobile/` | Android 控制台 |

## 依赖

固件锁定 ESP-IDF 5.4.3、`espressif/usb_device_uac` 1.3.2、`espressif/tinyusb` 0.19.0~3 和 `espressif/cmake_utilities` 1.3.0。Android USB 串口使用 [usb-serial-for-android 3.11.0](https://github.com/mik3y/usb-serial-for-android/tree/3.11.0)，其许可文本随 App 源码和 APK 提供。

在 Windows x64 上可用 Python、NumPy、SciPy 和 TinyCC 运行 `tools/test_*.py` 中的主机测试。TinyCC 未加入 PATH 时用 `--tcc` 指定可执行文件。测试生成合成信号，并调用实际 C 源码检查去直流、移调、预设和设置存储。
