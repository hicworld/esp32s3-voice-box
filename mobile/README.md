# ESP32 变声盒 Android 控制台

从本项目的 GitHub Releases 下载 `esp32s3-voice-box-android-v1.1.1.apk`，复制到 Android 8.0 或更新版本的手机，打开文件并按系统提示安装。首次启动时，在「设备地址」中填写盒子的局域网 IPv4 地址，或通过「USB 配网」读取并切换地址。手机和盒子接入同一局域网后，可以用 12 种音效预设，也可以调音高、共振峰、回响、颤音、增益、静音、降噪和 AGC。App 显示 USB 采集、参数应用和设备保存状态。

此发布 APK 使用 Release 构建，未启用应用调试。签名沿用早期版本的 Android Debug 证书，以便已有安装覆盖升级。

App 首次安装时设备地址为空。手动保存或通过 USB 读到的地址只保存在本机，重新构建时不会读取开发者的「设备地址.txt」。

## 通话中切换音效

1. 用支持数据传输的 USB/OTG 线，把盒子的原生 USB 音频口接到通话手机。在控制台确认设备已连接。
2. 戴上耳机，在「试听」里读取并选择盒子的 USB 麦克风和耳机。短试听确认声音后停止试听，释放输入。
3. 在你实际使用的通话软件里发起测试通话。如果软件提供输入选择，选盒子的 USB 麦克风。通话保持接通时切回「ESP32 变声盒」，点两档容易区分的音效，例如「清晰原声」和「机器人」。请对方确认听到变化。

App 通过局域网把参数发给盒子，变声在 ESP32 上运行。通话软件实际采用的麦克风由 Android 和该软件决定。通话前的返听能验证 USB 输入和本机播放，通话音源要由实际测试确认。 [Android 音频输入共享](https://developer.android.com/media/platform/sharing-audio-input)

## 更换 Wi-Fi

用 OTG 将手机接到盒子的 **UART／烧录口**，在「配网」里按提示允许 USB 访问。点击「扫描 Wi-Fi」，选择盒子搜到的 2.4 GHz 网络，或手动填写名称。输入密码并保存，等盒子重启、手机也加入同一局域网后，点「读取并切换地址」。完成后把线接回盒子的原生 USB 音频口。

## 用手机更新固件

1. 将同一版本 GitHub Release 中的应用固件 `.bin` 存到手机。自行编译时选择 `build/esp32s3_usb_voice_diy.bin`。
2. 用 OTG 接盒子的 **UART／烧录口**。进入 App 底栏的「固件更新」，点「选择应用 .bin」并选中文件。
3. 核对文件名后点「确认写入」，按系统提示允许访问 USB。若自动进入下载模式失败，按住 **BOOT**，短按 **EN／RST**，松开 **BOOT**，再点「确认写入」重试。
4. 等进度显示「写入并校验完成」。如果盒子没有自动启动，松开 **BOOT** 后按一次 **EN／RST**。

App 会检查镜像属于本项目，写入前核对目标板上的分区表，随后只更新应用分区。Wi-Fi 和音效设置所在的 NVS 分区保留。文件选择器接受本项目单独的应用 `.bin`，分区表布局不匹配时会停止在擦写前。

## 构建

先按根目录 README 构建 ESP32 项目，生成 `build/partition_table/partition-table.bin`。App 会把这份分区表打包进去，在更新固件前核对目标板的布局。

构建需要 JDK 17、Android SDK Platform 35 和 Build Tools 35.0.0。项目自带官方 Gradle 8.10.2 Wrapper，并固定发行 ZIP 的 SHA-256。Android Gradle Plugin 固定为 8.7.3，USB 串口库固定为 3.11.0。可在 Android Studio 打开 `mobile`，将 Gradle JDK 设为 17，并使用项目的 Wrapper。首次构建需要联网下载 Gradle，并访问 Google Maven、Maven Central 和 JitPack 下载依赖。

命令行构建时，先让 `JAVA_HOME` 指向 JDK 17、`ANDROID_HOME` 指向 Android SDK，然后从项目根目录运行以下命令。macOS 或 Linux 中将 `.\gradlew.bat` 换为 `sh ./gradlew`。

```powershell
cd mobile
.\gradlew.bat --version
.\gradlew.bat --no-daemon --console=plain clean :app:assembleDebug
```

输出为 `mobile/app/build/outputs/apk/debug/app-debug.apk`。构建生成的网页来自 `main/index.html`，移动布局和原生桥接来自 `mobile/app/src/main/assets`。源码不包含 Gradle 缓存、Android SDK、本机配置或签名私钥。

自行构建的调试包使用本机 Android 调试签名。签名与已安装版本不同时，Android 会拒绝覆盖安装，需要卸载旧版本后再安装。正式分发时应自行配置并妥善保存发布签名。

需要发布包时，运行 `.\gradlew.bat --no-daemon --console=plain clean :app:assembleRelease`，输出为 `mobile/app/build/outputs/apk/release/app-release-unsigned.apk`。使用 Android SDK 的 `apksigner` 和自己的密钥签署后，再执行 `apksigner verify --verbose --print-certs` 核对签名。发布签名和密码应保存在仓库以外。

USB 驱动使用 [usb-serial-for-android 3.11.0](https://github.com/mik3y/usb-serial-for-android/tree/3.11.0)，许可文件包含在 APK 内。

Gradle 运行时还包含 Kotlin 标准库 2.2.10 和 JetBrains annotations 13.0。APK 的 assets 中附带运行时归属清单、Apache-2.0 全文，以及 Kotlin JVM 库相关的 ThreeTenBP BSD-3-Clause 和 Boost-1.0 许可。依赖来源及对应文本见[第三方声明](../THIRD_PARTY_NOTICES.md)和[APK 归属清单](app/src/main/assets/runtime-NOTICES.txt)。
