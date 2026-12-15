# 第三方依赖

- ESP-IDF 5.4.3 及其内置组件由 Espressif 等提供。ESP-IDF 的许可证和各组件的版权说明以对应源码为准。[ESP-IDF v5.4.3](https://github.com/espressif/esp-idf/tree/v5.4.3)
- 固件使用 Espressif USB Device UAC 1.3.2、CMake Utilities 1.3.0 和 TinyUSB 0.19.0~3。组件由 ESP-IDF 组件管理器按 `dependencies.lock` 下载。[USB Device UAC](https://components.espressif.com/components/espressif/usb_device_uac/versions/1.3.2) · [CMake Utilities](https://components.espressif.com/components/espressif/cmake_utilities/versions/1.3.0) · [TinyUSB](https://components.espressif.com/components/espressif/tinyusb/versions/0.19.0~3)
- 安卓 App 使用 usb-serial-for-android 3.11.0，按 MIT 许可证提供。版权和许可随 APK 附带。[许可证](mobile/app/src/main/assets/usb-serial-LICENSE.txt)
- Windows 便携包包含 CPython、esptool、pyserial 及其依赖。运行时文件和各依赖随附的版权、许可及分发元数据保留在包中。esptool 4.12.0 的 Python 源码位于包内 `runtime/Lib/site-packages/esptool`。[esptool 4.12.0](https://github.com/espressif/esptool/tree/v4.12.0) · [pyserial 3.5](https://github.com/pyserial/pyserial/tree/v3.5)
