(() => {
  "use strict";

  function initializeMobileConsole() {
    const shell = document.querySelector("main.shell");
    const presets = document.getElementById("voicePresets")?.closest(".panel");
    const topbar = shell?.querySelector(".topbar");
    if (!shell || !presets || !topbar) return;

    const bridge = window.BoxNative;
    const canSetAddress = typeof bridge?.getAddress === "function" &&
      typeof bridge?.setAddress === "function";
    const canUseWifi = typeof bridge?.wifi === "function";
    const canMonitor = typeof bridge?.monitor === "function";
    const canFlash = typeof bridge?.flash === "function";

    document.body.classList.add("mobile-console");
    presets.id = "mobilePresets";
    const capture = document.getElementById("capture");
    if (capture) presets.querySelector(".panel-title")?.after(capture);
    document.getElementById("monitorStatus")?.closest(".panel")?.classList.add("mobile-desktop-only");
    shell.querySelector(".guide")?.classList.add("mobile-desktop-only");
    shell.querySelector("aside")?.setAttribute("aria-label", "设备状态");

    topbar.insertAdjacentHTML("afterend", '<a class="mobile-address-summary" id="mobileAddressSummary" href="#mobileDevice">设置设备地址</a>');
    shell.insertAdjacentHTML("beforeend", `
      <section class="panel mobile-tool-panel" id="mobileDevice" aria-labelledby="mobileDeviceTitle">
        <div class="panel-title"><h2 id="mobileDeviceTitle">设备地址</h2><span class="step">局域网</span></div>
        <form id="mobileAddressForm" class="mobile-form" novalidate>
          <label class="field" for="mobileAddress">盒子地址</label>
          <input id="mobileAddress" class="mobile-text-input" type="text" inputmode="url"
            autocomplete="off" autocapitalize="none" spellcheck="false" placeholder="例如 192.168.1.123">
          <div class="actions"><button class="action primary" id="mobileAddressSave" type="submit">保存并连接</button></div>
        </form>
        <p class="mobile-status" id="mobileAddressStatus" role="status"></p>
        <p class="note">手机与盒子连接同一局域网。也可以通过 USB 读取盒子的地址。</p>
      </section>

      <section class="panel mobile-tool-panel" id="mobileWifi" aria-labelledby="mobileWifiTitle">
        <div class="panel-title"><h2 id="mobileWifiTitle">USB 配网</h2><span class="step">2.4 GHz</span></div>
        <p class="note">用数据线将手机接到盒子的 UART 口，按系统提示授权。保存后等盒子连网，再读取并切换地址。</p>
        <form id="mobileWifiForm" class="mobile-form" autocomplete="off" novalidate>
          <label class="field" for="mobileSsid">Wi-Fi 名称</label>
          <input id="mobileSsid" class="mobile-text-input" type="text" maxlength="32"
            autocomplete="off" autocapitalize="none" spellcheck="false">
          <div class="mobile-scan-row">
            <button class="action" id="mobileScan" type="button">扫描 Wi-Fi</button>
            <select id="mobileNetworks" aria-label="扫描到的 Wi-Fi 网络" disabled>
              <option value="">请先扫描 Wi-Fi</option>
            </select>
          </div>
          <p class="note">隐藏网络可手动填写。选择扫描结果只填名称。</p>
          <label class="field" for="mobilePassword">Wi-Fi 密码</label>
          <input id="mobilePassword" class="mobile-text-input" type="password" maxlength="64"
            autocomplete="off" autocapitalize="none">
          <p class="note">开放网络可留空密码。保存确认后清空密码框。</p>
          <p class="mobile-status warning" id="mobileWifiValidation" hidden></p>
          <div class="actions">
            <button class="action primary" id="mobileWifiSave" type="submit">保存 Wi-Fi</button>
            <button class="action" id="mobileWifiRead" type="button">读取并切换地址</button>
          </div>
        </form>
        <p class="mobile-status" id="mobileWifiStatus" role="status"></p>
        <p class="note">读到地址后，可把数据线接回盒子的原生 USB 音频口。</p>
      </section>

      <section class="panel mobile-tool-panel" id="mobileMonitor" aria-labelledby="mobileMonitorTitle" hidden>
        <div class="panel-title"><h2 id="mobileMonitorTitle">本机试听</h2><span class="step">USB 音频</span></div>
        <p class="note">把盒子的原生 USB 音频口接到手机，戴上耳机再开始。语音或视频通话前请停止试听。通话输入由系统和通话应用选择。</p>
        <div class="actions"><button class="action" id="mobileAudioList" type="button">读取音频设备</button></div>
        <label class="field" for="mobileAudioInput">USB 麦克风</label>
        <select id="mobileAudioInput"><option value="">请选择 USB 麦克风</option></select>
        <label class="field" for="mobileAudioOutput">耳机输出</label>
        <select id="mobileAudioOutput"><option value="">系统默认 · 请连接耳机</option></select>
        <label class="field mobile-volume-label" for="mobileAudioVolume">
          试听音量 <output id="mobileAudioVolumeValue" for="mobileAudioVolume">15%</output>
        </label>
        <input id="mobileAudioVolume" type="range" min="0" max="100" step="1" value="15">
        <div class="actions">
          <button class="action primary" id="mobileAudioStart" type="button">开始本机试听</button>
          <button class="action" id="mobileAudioStop" type="button">停止试听</button>
        </div>
        <p class="mobile-status" id="mobileAudioStatus" role="status">先读取音频设备，再选择盒子的 USB 麦克风。</p>
      </section>

      <section class="panel mobile-tool-panel" id="mobileFlash" aria-labelledby="mobileFlashTitle" hidden>
        <div class="panel-title"><h2 id="mobileFlashTitle">固件更新</h2><span class="step">USB / UART</span></div>
        <p class="note">用 OTG 数据线把手机接到盒子的 UART 烧录口，按系统提示授权。</p>
        <p class="note">选择 ESP32-S3 变声盒项目的应用 .bin 文件。合并镜像不适用。更新写入应用分区，保留已保存的 Wi-Fi 和音效设置。</p>
        <div class="actions mobile-flash-actions">
          <button class="action" id="mobileFlashPick" type="button">选择应用 .bin</button>
        </div>
        <p class="mobile-flash-file" id="mobileFlashFile">尚未选择应用固件。</p>
        <p class="note">App 会尝试自动进入下载模式。需要手动操作时，按住 <strong>BOOT</strong>，按一下 <strong>EN／RST</strong>，再松开 <strong>BOOT</strong>，然后点「确认写入」。</p>
        <div class="actions">
          <button class="action primary" id="mobileFlashStart" type="button" disabled>确认写入</button>
        </div>
        <p class="note">写入期间保持线缆连接，并让 App 留在前台。</p>
        <progress class="mobile-flash-progress" id="mobileFlashProgress" max="100" aria-label="固件更新进度" hidden></progress>
        <p class="mobile-status" id="mobileFlashStatus" role="status">选择应用固件后，核对文件名再确认写入。</p>
      </section>
    `);
    document.body.insertAdjacentHTML("beforeend", `
      <nav class="mobile-nav" aria-label="变声盒控制台">
        <a href="#mobilePresets">音色</a>
        <a href="#mobileDevice">设备地址</a>
        <a href="#mobileWifi">USB 配网</a>
        <a href="#mobileMonitor" id="mobileMonitorLink" hidden>本机试听</a>
        <a href="#mobileFlash" id="mobileFlashLink" hidden>固件更新</a>
      </nav>
    `);

    const byId = id => document.getElementById(id);
    const ui = {
      summary: byId("mobileAddressSummary"),
      address: byId("mobileAddress"),
      addressForm: byId("mobileAddressForm"),
      addressSave: byId("mobileAddressSave"),
      addressStatus: byId("mobileAddressStatus"),
      ssid: byId("mobileSsid"),
      password: byId("mobilePassword"),
      networks: byId("mobileNetworks"),
      wifiForm: byId("mobileWifiForm"),
      scan: byId("mobileScan"),
      wifiRead: byId("mobileWifiRead"),
      wifiSave: byId("mobileWifiSave"),
      wifiValidation: byId("mobileWifiValidation"),
      wifiStatus: byId("mobileWifiStatus"),
      monitor: byId("mobileMonitor"),
      monitorLink: byId("mobileMonitorLink"),
      audioList: byId("mobileAudioList"),
      audioInput: byId("mobileAudioInput"),
      audioOutput: byId("mobileAudioOutput"),
      audioVolume: byId("mobileAudioVolume"),
      audioVolumeValue: byId("mobileAudioVolumeValue"),
      audioStart: byId("mobileAudioStart"),
      audioStop: byId("mobileAudioStop"),
      audioStatus: byId("mobileAudioStatus"),
      flash: byId("mobileFlash"),
      flashLink: byId("mobileFlashLink"),
      flashPick: byId("mobileFlashPick"),
      flashStart: byId("mobileFlashStart"),
      flashFile: byId("mobileFlashFile"),
      flashProgress: byId("mobileFlashProgress"),
      flashStatus: byId("mobileFlashStatus")
    };

    ui.monitor.hidden = !canMonitor;
    ui.monitorLink.hidden = !canMonitor;
    ui.flash.hidden = !canFlash;
    ui.flashLink.hidden = !canFlash;

    let address = "";
    let switching = false;
    let wifiAction = "";
    let monitorAction = "";
    let monitorActive = false;
    let monitorRevision = 0;
    let flashAction = "";
    let flashComplete = false;
    let selectedFirmware = "";
    let scannedNetworks = [];
    let audioInputs = [];
    let audioOutputs = [];

    function status(element, message, warning = false) {
      element.textContent = message;
      element.classList.toggle("warning", warning);
    }

    const requestPrefix = Date.now().toString(36) + "-" + Math.random().toString(36).slice(2);
    const requests = new Map();
    let sequence = 0;

    function decode(response) {
      return typeof response === "string" ? JSON.parse(response) : response;
    }

    function takeRequest(id) {
      const request = requests.get(id);
      requests.delete(id);
      if (request?.timeout !== undefined) clearTimeout(request.timeout);
      return request;
    }

    function completeRequest(kind, id, response) {
      if (requests.get(id)?.kind !== kind) return;
      const request = takeRequest(id);
      try {
        const result = decode(response);
        const canceledPick = kind === "flash" && request.action === "pick" && result?.canceled === true;
        if (result?.ok !== true && !canceledPick) {
          throw new Error(typeof result?.error === "string" ? result.error : "设备操作失败。");
        }
        request.resolve(result);
      } catch (error) {
        request.reject(error);
      }
    }

    function callNative(kind, action, payload) {
      return new Promise((resolve, reject) => {
        const id = requestPrefix + "-" + (++sequence);
        const request = { kind, action, resolve, reject };
        if (kind === "wifi") {
          request.timeout = setTimeout(() => {
            takeRequest(id)?.reject(new Error("USB 配网响应超时。请检查 UART 连接后重试。"));
          }, 45000);
        }
        requests.set(id, request);
        try {
          if (kind === "flash") bridge.flash(action, id);
          else bridge[kind](action, JSON.stringify(payload), id);
        } catch (error) {
          takeRequest(id)?.reject(error);
        }
      });
    }

    window.onBoxWifiResult = (id, response) => completeRequest("wifi", id, response);
    window.onBoxMonitorResult = (id, response) => completeRequest("monitor", id, response);
    window.onBoxFlashResult = (id, response) => completeRequest("flash", id, response);
    const flashPhases = new Map([
      ["connect", "连接 UART 下载模式"],
      ["check", "核对固件与分区"],
      ["erase", "擦除应用分区"],
      ["write", "写入应用固件"],
      ["verify", "校验写入内容"],
      ["restart", "重启盒子"],
      ["done", "确认更新结果"]
    ]);
    window.onBoxFlashProgress = response => {
      if (flashAction !== "start") return;
      let result;
      try { result = decode(response); } catch { return; }
      const phase = flashPhases.get(result?.phase) || "正在更新固件";
      if (Number.isFinite(result?.percent)) {
        const percent = Math.round(Math.max(0, Math.min(100, result.percent)));
        ui.flashProgress.value = percent;
        const message = phase + " · " + percent + "%";
        if (ui.flashStatus.textContent !== message) status(ui.flashStatus, message);
      } else {
        ui.flashProgress.removeAttribute("value");
        status(ui.flashStatus, phase);
      }
    };
    window.onBoxMonitorState = response => {
      let result;
      try { result = decode(response); } catch { return; }
      if (typeof result?.active !== "boolean") return;
      monitorRevision++;
      monitorActive = result.active;
      status(ui.audioStatus, result.error || (monitorActive ? "本机试听中。" : "本机试听已停止。"),
        Boolean(result.error));
      render();
    };

    function validSsid(value) {
      if (typeof value !== "string" || /[\x00-\x1f\x7f]/.test(value)) return false;
      const bytes = new TextEncoder().encode(value).length;
      return bytes >= 1 && bytes <= 32;
    }

    function wifiValidation() {
      const password = ui.password.value;
      if (!validSsid(ui.ssid.value)) return "Wi-Fi 名称需为 1–32 个 UTF-8 字节，且不能含控制字符。";
      if (password && !/^[\x20-\x7e]{8,63}$/.test(password) && !/^[0-9a-fA-F]{64}$/.test(password)) {
        return "密码应为 8–63 个可打印 ASCII 字符、64 个十六进制字符，或留空。";
      }
      return "";
    }

    function selectedDevice(devices, value) {
      return devices.find(device => String(device.id) === value);
    }

    function render() {
      const busy = switching || Boolean(wifiAction || monitorAction || flashAction);
      const usbLocked = busy || monitorActive;
      ui.summary.textContent = address ? "盒子地址 · " + address : "设置设备地址";
      ui.address.disabled = usbLocked || !canSetAddress;
      ui.addressSave.disabled = usbLocked || !canSetAddress || !ui.address.value.trim();
      ui.ssid.disabled = ui.password.disabled = usbLocked || !canUseWifi;
      ui.scan.disabled = ui.wifiRead.disabled = usbLocked || !canUseWifi;
      ui.networks.disabled = usbLocked || !canUseWifi || !scannedNetworks.length;
      const invalid = wifiValidation();
      ui.wifiSave.disabled = usbLocked || !canUseWifi || Boolean(invalid);
      ui.wifiValidation.textContent = invalid;
      ui.wifiValidation.hidden = !invalid || (!ui.ssid.value && !ui.password.value);

      ui.audioList.disabled = busy || !canMonitor || monitorActive;
      ui.audioInput.disabled = busy || monitorActive || !audioInputs.length;
      ui.audioOutput.disabled = busy || monitorActive || !audioOutputs.length;
      ui.audioVolume.disabled = busy || !canMonitor;
      ui.audioStart.disabled = busy || !canMonitor || monitorActive ||
        !selectedDevice(audioInputs, ui.audioInput.value);
      ui.audioStop.disabled = busy || !monitorActive;
      ui.audioVolumeValue.textContent = ui.audioVolume.value + "%";

      ui.flashPick.disabled = usbLocked || !canFlash;
      ui.flashStart.disabled = usbLocked || !canFlash || !selectedFirmware || flashComplete;
      ui.flashProgress.hidden = flashAction !== "start" && !flashComplete;
    }

    function applyAddress(raw) {
      const value = raw.trim();
      if (!value) throw new Error("请先填写设备地址。");
      const normalized = bridge.setAddress(value);
      if (typeof normalized !== "string" || !normalized.trim()) {
        throw new Error("请输入盒子的局域网 IPv4 地址，例如 192.168.1.123。");
      }
      const changed = normalized !== address;
      address = normalized;
      ui.address.value = normalized;
      status(ui.addressStatus, "已保存设备地址 " + normalized + "。");
      if (changed) {
        switching = true;
        render();
        // A new page also drops any queued control edits for the previous box.
        window.location.reload();
      }
    }

    function setNetworks(networks, placeholder) {
      scannedNetworks = networks;
      ui.networks.replaceChildren(new Option(placeholder, ""));
      for (const network of networks) {
        ui.networks.add(new Option(network.ssid + " · " + Math.round(network.rssi) + " dBm · " +
          (network.open ? "开放" : "加密"), network.ssid));
      }
    }

    async function configureWifi(action) {
      if (!canUseWifi || wifiAction || monitorAction || monitorActive || flashAction || switching) return;
      if (action === "set" && wifiValidation()) return;
      const password = action === "set" ? ui.password.value : "";
      const payload = action === "set" ? { ssid: ui.ssid.value, password } : {};
      wifiAction = action;
      if (action === "scan") setNetworks([], "正在扫描 Wi-Fi…");
      const messages = { scan: "盒子正在扫描附近的 2.4 GHz Wi-Fi。", get: "正在读取盒子地址。", set: "正在通过 USB 保存 Wi-Fi。" };
      status(ui.wifiStatus, messages[action]);
      render();
      try {
        const result = await callNative("wifi", action, payload);
        if (action === "scan") {
          if (!Array.isArray(result.networks)) throw new Error("设备返回的扫描结果无效。");
          const networks = result.networks.filter(network => validSsid(network?.ssid) &&
            Number.isFinite(network.rssi) && typeof network.open === "boolean");
          setNetworks(networks, networks.length ? "请选择扫描结果" : "未发现可选 Wi-Fi");
          status(ui.wifiStatus, networks.length ? "找到 " + networks.length + " 个网络，可在下拉框选择。" :
            "未扫描到可选的 2.4 GHz Wi-Fi，也可手动输入网络名称。");
        } else if (action === "set") {
          if (result.saved !== true) throw new Error("盒子尚未确认保存 Wi-Fi。");
          ui.password.value = "";
          status(ui.wifiStatus, "Wi-Fi 已保存。等盒子连网几秒，再点击“读取并切换地址”。");
        } else {
          if (typeof result.ip !== "string") throw new Error("盒子返回的地址无效。");
          if (!result.ip || result.ip === "0.0.0.0") {
            status(ui.wifiStatus, "盒子尚未取得 IP 地址。请等几秒后再读取。");
          } else if (canSetAddress) {
            applyAddress(typeof result.device === "string" && result.device ? result.device : "http://" + result.ip);
            status(ui.wifiStatus, "已切换到 " + address + "。");
          } else {
            status(ui.wifiStatus, "盒子地址为 " + result.ip + "。");
          }
        }
      } catch (error) {
        let message = error.message || "USB 配网失败。";
        if (password) message = message.split(password).join("••••");
        if (action === "scan") {
          setNetworks([], "扫描未完成");
          if (!message.includes("手动")) message += " 也可以手动填写网络名称。";
        }
        status(ui.wifiStatus, message, true);
      } finally {
        wifiAction = "";
        render();
      }
    }

    function setAudioOptions(select, devices, placeholder) {
      const selected = select.value;
      select.replaceChildren(new Option(placeholder, ""));
      for (const device of devices) select.add(new Option(device.name, String(device.id)));
      if (selectedDevice(devices, selected)) select.value = selected;
    }

    function audioDevices(devices) {
      if (!Array.isArray(devices)) throw new Error("音频设备列表无效。");
      return devices.filter(device => Number.isInteger(device?.id) && device.id >= 0 &&
        typeof device.name === "string" && device.name.length);
    }

    async function controlMonitor(action) {
      if (!canMonitor || monitorAction || wifiAction || flashAction || switching) return;
      const input = selectedDevice(audioInputs, ui.audioInput.value);
      const output = selectedDevice(audioOutputs, ui.audioOutput.value);
      const volume = Number(ui.audioVolume.value);
      if ((action === "list" || action === "start") && monitorActive) return;
      if (action === "start" && !input) return;
      if ((action === "stop" || action === "volume") && !monitorActive) return;
      if ((action === "start" || action === "volume") &&
          (!Number.isInteger(volume) || volume < 0 || volume > 100)) return;

      const payload = action === "start" ? { inputId: input.id, volume } : (action === "volume" ? { volume } : {});
      if (action === "start" && output) payload.outputId = output.id;
      const revision = monitorRevision;
      monitorAction = action;
      const messages = { list: "正在读取手机的音频设备。", start: "正在打开本机试听。", stop: "正在停止本机试听。" };
      if (messages[action]) status(ui.audioStatus, messages[action]);
      render();
      try {
        const result = await callNative("monitor", action, payload);
        if (revision !== monitorRevision) return;
        if (action === "list") {
          audioInputs = audioDevices(result.inputs);
          audioOutputs = audioDevices(result.outputs || []);
          setAudioOptions(ui.audioInput, audioInputs, "请选择 USB 麦克风");
          setAudioOptions(ui.audioOutput, audioOutputs, "系统默认 · 请连接耳机");
          monitorActive = result.running === true;
          const message = monitorActive ? "本机试听中。开始语音或视频通话前，请停止试听。" :
            (audioInputs.length ? "请选择盒子的 USB 麦克风，再开始试听。" :
              "未检测到 USB 麦克风。请接盒子的原生 USB 音频口后重试。");
          const monitorError = typeof result.monitorError === "string" ? result.monitorError : "";
          status(ui.audioStatus, monitorError || message, Boolean(monitorError));
        } else if (action === "start") {
          if (result.active === false) throw new Error("本机试听未开始。");
          monitorActive = true;
          status(ui.audioStatus, "本机试听中。开始语音或视频通话前，请停止试听。");
        } else if (action === "stop") {
          monitorActive = false;
          status(ui.audioStatus, "本机试听已停止。");
        }
      } catch (error) {
        if (revision === monitorRevision) status(ui.audioStatus, error.message || "本机试听操作失败。", true);
      } finally {
        monitorAction = "";
        render();
      }
    }

    async function controlFlash(action) {
      if (!canFlash || flashAction || wifiAction || monitorAction || monitorActive || switching) return;
      if (action === "start" && (!selectedFirmware || flashComplete)) return;

      flashAction = action;
      flashComplete = false;
      if (action === "pick") {
        selectedFirmware = "";
        ui.flashFile.textContent = "尚未选择应用固件。";
        status(ui.flashStatus, "请在系统文件选择器中选择应用 .bin。");
      } else {
        ui.flashProgress.removeAttribute("value");
        status(ui.flashStatus, "正在核对「" + selectedFirmware + "」和 UART 连接。请保持 App 在前台。");
      }
      render();
      try {
        const result = await callNative("flash", action);
        if (action === "pick") {
          if (result.canceled === true) {
            status(ui.flashStatus, "已取消选择固件。");
          } else {
            if (typeof result.name !== "string" || !/\.bin$/i.test(result.name) ||
                !Number.isSafeInteger(result.size) || result.size <= 0) {
              throw new Error("请选择 ESP32-S3 项目的应用 .bin 文件。");
            }
            selectedFirmware = result.name;
            const size = result.size < 1024 ? result.size + " B" : (result.size / 1024).toFixed(1) + " KiB";
            ui.flashFile.textContent = selectedFirmware + " · " + size;
            status(ui.flashStatus, "已选择应用固件。请核对文件名和 UART 接线，再确认写入。");
          }
        } else {
          if (result.verified !== true) throw new Error("设备尚未确认写入校验结果。");
          flashComplete = true;
          ui.flashProgress.value = 100;
          status(ui.flashStatus, result.manualReset === true
            ? "已写入并校验，请松开 BOOT 后按 EN/RST 启动。"
            : "写入并校验完成。等待盒子重启，再把数据线接回原生 USB 音频口。");
        }
      } catch (error) {
        status(ui.flashStatus, error.message || "固件更新失败。", true);
      } finally {
        flashAction = "";
        render();
      }
    }

    ui.address.addEventListener("input", render);
    ui.addressForm.addEventListener("submit", event => {
      event.preventDefault();
      if (!canSetAddress || wifiAction || monitorAction || monitorActive || flashAction || switching) return;
      try { applyAddress(ui.address.value); } catch (error) {
        status(ui.addressStatus, error.message || "设备地址未保存。", true);
      }
      render();
    });
    ui.ssid.addEventListener("input", () => { ui.networks.value = ""; render(); });
    ui.password.addEventListener("input", render);
    ui.networks.addEventListener("change", () => {
      if (ui.networks.disabled || !scannedNetworks.some(network => network.ssid === ui.networks.value)) return;
      ui.ssid.value = ui.networks.value;
      render();
    });
    ui.scan.addEventListener("click", () => configureWifi("scan"));
    ui.wifiRead.addEventListener("click", () => configureWifi("get"));
    ui.wifiForm.addEventListener("submit", event => {
      event.preventDefault();
      return configureWifi("set");
    });

    ui.audioList.addEventListener("click", () => controlMonitor("list"));
    ui.audioInput.addEventListener("change", render);
    ui.audioStart.addEventListener("click", () => controlMonitor("start"));
    ui.audioStop.addEventListener("click", () => controlMonitor("stop"));
    ui.audioVolume.addEventListener("input", render);
    ui.audioVolume.addEventListener("change", () => controlMonitor("volume"));
    ui.flashPick.addEventListener("click", () => controlFlash("pick"));
    ui.flashStart.addEventListener("click", () => controlFlash("start"));

    if (canSetAddress) {
      try {
        const saved = bridge.getAddress();
        if (typeof saved === "string") address = saved;
        ui.address.value = address;
        if (!address) {
          status(ui.addressStatus, "首次使用请填写盒子的局域网 IP，或接 UART 口后通过 USB 读取地址。");
        }
      } catch {
        status(ui.addressStatus, "无法读取已保存的设备地址。可手动填写。", true);
      }
    } else {
      status(ui.addressStatus, "请在安卓应用内设置设备地址。");
    }
    status(ui.wifiStatus, canUseWifi ? "连接 UART 口后可读取、扫描或保存。" : "请在安卓应用内使用 USB 配网。");
    render();
  }

  if (document.readyState === "loading") {
    document.addEventListener("DOMContentLoaded", initializeMobileConsole, { once: true });
  } else {
    initializeMobileConsole();
  }
})();
