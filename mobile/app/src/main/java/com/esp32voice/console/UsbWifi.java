package com.esp32voice.console;

import android.app.Activity;
import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbDeviceConnection;
import android.hardware.usb.UsbManager;
import android.os.Build;
import android.os.Looper;
import android.os.SystemClock;

import com.hoho.android.usbserial.driver.Ch34xSerialDriver;
import com.hoho.android.usbserial.driver.Cp21xxSerialDriver;
import com.hoho.android.usbserial.driver.FtdiSerialDriver;
import com.hoho.android.usbserial.driver.ProlificSerialDriver;
import com.hoho.android.usbserial.driver.UsbSerialDriver;
import com.hoho.android.usbserial.driver.UsbSerialPort;
import com.hoho.android.usbserial.driver.UsbSerialProber;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.CharBuffer;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.StandardCharsets;
import java.security.SecureRandom;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;

/** Shares the external USB-to-UART connection between provisioning and firmware updates. */
public final class UsbWifi {
    private static final int AUTH_TIMEOUT_MS = 20_000;
    private static final int ACK_TIMEOUT_MS = 5_000;
    private static final int SCAN_TIMEOUT_MS = 14_000;
    private static final int MAX_NETWORKS = 24;
    private static final int MAX_LINE = 256;
    private static final byte[] HEX = "0123456789abcdef".getBytes(StandardCharsets.US_ASCII);
    private static final SecureRandom RANDOM = new SecureRandom();
    // A replacement Activity must wait for the previous Activity to release the port.
    private static final AtomicBoolean BUSY = new AtomicBoolean();

    private final Context context;
    private final UsbManager manager;
    private volatile boolean closed;
    private volatile CountDownLatch permissionWait;

    @FunctionalInterface
    private interface PortOperation<T> {
        T run(UsbSerialPort port) throws IOException, ProvisioningError, JSONException;
    }

    public UsbWifi(Activity activity) {
        context = activity.getApplicationContext();
        manager = (UsbManager) context.getSystemService(Context.USB_SERVICE);
    }

    /** Call on a worker thread. Actions are get, scan, and set (ssid, password). */
    public JSONObject run(String action, JSONObject payload) {
        if (!"get".equals(action) && !"scan".equals(action) && !"set".equals(action)) {
            return failure("未知的 USB 配网操作。");
        }

        try {
            String tag = "DIY_WIFI " + nonce() + " ";
            byte[] packet = buildRequest(tag, action, payload);
            try {
                return withPort(port -> {
                    if (!"get".equals(action)) {
                        // Confirm this is the box before sending the Wi-Fi credentials.
                        String statusTag = "DIY_WIFI " + nonce() + " ";
                        JSONObject status = exchange(port, "get", statusTag, buildRequest(statusTag, "get", null));
                        if (!status.optBoolean("ok")) return status;
                    }
                    return exchange(port, action, tag, packet);
                });
            } finally {
                Arrays.fill(packet, (byte) 0);
            }
        } catch (ProvisioningError error) {
            return failure(error.getMessage());
        } catch (InterruptedException error) {
            Thread.currentThread().interrupt();
            return failure("USB 配网已取消。");
        } catch (IOException | RuntimeException | JSONException error) {
            return failure("无法使用 USB 串口，请检查 OTG 连接和盒子的 UART 口。");
        }
    }

    public JSONObject runFlash(FlashImages firmware, byte[] partitionTable, Esp32RomFlasher.Progress progress) {
        try {
            progress.update("connect", 0);
            return withPort(port -> {
                Esp32RomFlasher.Transport transport = new Esp32RomFlasher.Transport() {
                    private void ensureActive() throws IOException {
                        if (closed || Thread.currentThread().isInterrupted()) {
                            throw new IOException("烧录已中断，请重新打开 App 后重试。");
                        }
                    }

                    @Override
                    public int read(byte[] buffer, int timeoutMs) throws IOException {
                        ensureActive();
                        return port.read(buffer, timeoutMs);
                    }

                    @Override
                    public void write(byte[] buffer, int timeoutMs) throws IOException {
                        ensureActive();
                        port.write(buffer, timeoutMs);
                    }

                    @Override
                    public void setDtr(boolean enabled) throws IOException {
                        ensureActive();
                        port.setDTR(enabled);
                    }

                    @Override
                    public void setRts(boolean enabled) throws IOException {
                        ensureActive();
                        port.setRTS(enabled);
                    }
                };
                boolean manualReset = false;
                try {
                    new Esp32RomFlasher(transport, progress)
                            .flash(firmware.offsets, firmware.images, partitionTable);
                } catch (Esp32RomFlasher.RestartRequired error) {
                    manualReset = true;
                }
                return new JSONObject().put("ok", true).put("verified", true).put("manualReset", manualReset);
            });
        } catch (ProvisioningError error) {
            return failure(error.getMessage());
        } catch (InterruptedException error) {
            Thread.currentThread().interrupt();
            return failure("烧录已中断，请重新打开 App 后重试。");
        } catch (IOException error) {
            String message = error.getMessage();
            return failure(message == null ? "烧录过程中 USB 通信失败。" : message);
        } catch (RuntimeException | JSONException error) {
            return failure("无法使用 USB 串口，请检查 OTG 连接和盒子的 UART 口。");
        }
    }

    private <T> T withPort(PortOperation<T> operation)
            throws IOException, JSONException, ProvisioningError, InterruptedException {
        checkOpen();
        if (Looper.myLooper() == Looper.getMainLooper()) throw new ProvisioningError("请在后台执行串口操作。");
        if (!BUSY.compareAndSet(false, true)) throw new ProvisioningError("串口正在使用，请等待当前操作完成。");
        try {
            UsbSerialPort port = selectPort();
            UsbDevice device = port.getDriver().getDevice();
            ensurePermission(device);
            checkOpen();
            UsbDeviceConnection connection = manager.openDevice(device);
            if (connection == null) throw new ProvisioningError("无法打开 USB 串口，请重新连接盒子的 UART 口。");

            boolean opened = false;
            try {
                port.open(connection);
                opened = true;
                port.setParameters(115200, 8, UsbSerialPort.STOPBITS_1, UsbSerialPort.PARITY_NONE);
                return operation.run(port);
            } finally {
                try {
                    if (opened) port.close();
                } catch (IOException | RuntimeException ignored) {
                    // The connection is released below, including after a USB detach.
                } finally {
                    try {
                        connection.close();
                    } catch (RuntimeException ignored) {
                        // Preserve a received SAVED acknowledgement if teardown races unplug.
                    }
                }
            }
        } finally {
            BUSY.set(false);
        }
    }

    /** Cancel permission/I/O waits. The worker closes its own port on exit. */
    public void close() {
        closed = true;
        CountDownLatch waiting = permissionWait;
        if (waiting != null) waiting.countDown();
    }

    private void checkOpen() throws ProvisioningError {
        if (closed) throw new ProvisioningError("USB 串口已关闭。");
    }

    private UsbSerialPort selectPort() throws ProvisioningError {
        if (manager == null) throw new ProvisioningError("此设备无法使用 USB 主机模式。");
        List<UsbSerialPort> ports = new ArrayList<>();
        for (UsbSerialDriver driver : UsbSerialProber.getDefaultProber().findAllDrivers(manager)) {
            if (driver instanceof Ch34xSerialDriver || driver instanceof Cp21xxSerialDriver
                    || driver instanceof FtdiSerialDriver || driver instanceof ProlificSerialDriver) {
                ports.addAll(driver.getPorts());
            }
        }
        if (ports.isEmpty()) {
            throw new ProvisioningError("未找到 USB 串口，请用 OTG 数据线连接盒子的 UART 烧录口。");
        }
        if (ports.size() != 1) {
            throw new ProvisioningError("检测到多个 USB 串口，请只连接盒子的单口 UART 转接器。");
        }
        return ports.get(0);
    }

    private void ensurePermission(UsbDevice device) throws ProvisioningError, InterruptedException {
        checkOpen();
        if (manager.hasPermission(device)) return;

        String action = context.getPackageName() + ".USB_WIFI_PERMISSION." + nonce();
        CountDownLatch completed = new CountDownLatch(1);
        BroadcastReceiver receiver = new BroadcastReceiver() {
            @Override public void onReceive(Context ignored, Intent intent) {
                if (action.equals(intent.getAction())) completed.countDown();
            }
        };
        Intent callback = new Intent(action).setPackage(context.getPackageName());
        PendingIntent pending = PendingIntent.getBroadcast(context, 0, callback,
                PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_ONE_SHOT);
        boolean registered = false;
        try {
            IntentFilter filter = new IntentFilter(action);
            if (Build.VERSION.SDK_INT >= 33) {
                context.registerReceiver(receiver, filter, Context.RECEIVER_NOT_EXPORTED);
            } else {
                context.registerReceiver(receiver, filter);
            }
            registered = true;
            permissionWait = completed;
            checkOpen();
            manager.requestPermission(device, pending);
            boolean delivered = completed.await(AUTH_TIMEOUT_MS, TimeUnit.MILLISECONDS);
            checkOpen();
            // Verify the grant with UsbManager. Immutable callbacks need no fill-in extras.
            if (manager.hasPermission(device)) return;
            if (!manager.getDeviceList().containsKey(device.getDeviceName())) {
                throw new ProvisioningError("USB 串口已断开，请重新连接盒子。");
            }
            throw new ProvisioningError(delivered ? "请允许应用访问盒子的 USB 串口。" : "等待 USB 授权超时，请重试。");
        } finally {
            permissionWait = null;
            pending.cancel();
            if (registered) context.unregisterReceiver(receiver);
        }
    }

    private static String nonce() {
        byte[] random = new byte[8];
        RANDOM.nextBytes(random);
        byte[] result = new byte[16];
        for (int i = 0; i < random.length; i++) writeHex(result, 2 * i, random[i]);
        return new String(result, StandardCharsets.US_ASCII);
    }

    private static void writeHex(byte[] output, int offset, int value) {
        output[offset] = HEX[(value >>> 4) & 15];
        output[offset + 1] = HEX[value & 15];
    }

    private static boolean validSsidText(String value) {
        if (value.isEmpty() || value.length() > 32) return false;
        for (int i = 0; i < value.length(); i++) {
            char character = value.charAt(i);
            if (character < 32 || character == 127) return false;
        }
        return true;
    }

    private static byte[] ssidBytes(String value) throws ProvisioningError {
        if (validSsidText(value)) {
            try {
                ByteBuffer bytes = StandardCharsets.UTF_8.newEncoder().encode(CharBuffer.wrap(value));
                if (bytes.remaining() <= 32) {
                    byte[] result = new byte[bytes.remaining()];
                    bytes.get(result);
                    return result;
                }
            } catch (CharacterCodingException ignored) {
                // Invalid UTF-16 input cannot be sent as a UTF-8 SSID.
            }
        }
        throw new ProvisioningError("Wi-Fi 名称需为有效文本，UTF-8 长度为 1 至 32 字节，且不能含控制字符。");
    }

    private static boolean validPassword(String value) {
        int length = value.length();
        if (length == 0) return true;
        if (length < 8 || length > 64) return false;
        for (int i = 0; i < length; i++) {
            char character = value.charAt(i);
            if (length == 64 ? hexDigit(character) < 0 : character < 32 || character > 126) return false;
        }
        return true;
    }

    private static byte[] buildRequest(String tag, String action, JSONObject payload) throws ProvisioningError {
        if ("get".equals(action)) return ("\n" + tag + "GET\n").getBytes(StandardCharsets.US_ASCII);
        if ("scan".equals(action)) return ("\n" + tag + "SCAN\n").getBytes(StandardCharsets.US_ASCII);
        Object name = payload == null ? null : payload.opt("ssid");
        Object secret = payload == null ? null : payload.opt("password");
        if (!(name instanceof String) || !(secret instanceof String)) {
            throw new ProvisioningError("请输入 Wi-Fi 名称和密码，开放网络的密码可留空。");
        }
        byte[] ssid = ssidBytes((String) name);
        String password = (String) secret;
        if (!validPassword(password)) {
            throw new ProvisioningError("Wi-Fi 密码需为 8 至 63 位可打印 ASCII 字符，或 64 位十六进制。开放网络可留空。");
        }

        byte[] start = ("\n" + tag + "SET ").getBytes(StandardCharsets.US_ASCII);
        byte[] result = Arrays.copyOf(start, start.length + 2 * ssid.length + 2 + Math.max(1, 2 * password.length()));
        int next = start.length;
        for (byte value : ssid) {
            writeHex(result, next, value);
            next += 2;
        }
        result[next++] = ' ';
        if (password.isEmpty()) {
            result[next++] = '-';
        } else {
            for (int i = 0; i < password.length(); i++) {
                writeHex(result, next, password.charAt(i));
                next += 2;
            }
        }
        result[next] = '\n';
        return result;
    }

    private JSONObject exchange(UsbSerialPort port, String action, String tag, byte[] request)
            throws IOException, JSONException, ProvisioningError {
        byte[] prefix = tag.getBytes(StandardCharsets.US_ASCII);
        boolean scanning = "scan".equals(action);
        long deadline = SystemClock.elapsedRealtime() + (scanning ? SCAN_TIMEOUT_MS : ACK_TIMEOUT_MS);
        long nextSend = 0;
        byte[] incoming = new byte[4096];
        byte[] line = new byte[MAX_LINE];
        int used = 0;
        boolean dropping = false;
        Map<String, Network> networks = new LinkedHashMap<>();
        while (SystemClock.elapsedRealtime() < deadline) {
            checkOpen();
            long now = SystemClock.elapsedRealtime();
            if (now >= nextSend) {
                port.write(request, remainingMillis(deadline, 750));
                nextSend = "get".equals(action) ? now + 800 : deadline;
            }
            int received = port.read(incoming, remainingMillis(deadline, 250));
            for (int i = 0; i < received; i++) {
                byte value = incoming[i];
                if (value == '\n') {
                    if (!dropping) {
                        JSONObject result = parseLine(line, used, prefix, action, networks);
                        if (result != null) return result;
                    }
                    used = 0;
                    dropping = false;
                } else if (used == line.length) {
                    dropping = true;
                } else if (!dropping) {
                    line[used++] = value;
                }
            }
        }
        if (scanning) return failure("盒子未返回扫描结果，请检查 UART 接线后重试。");
        if ("set".equals(action)) return failure("未收到保存回执，请先读取盒子状态再决定是否重试。");
        return failure("盒子没有响应，请确认接在 UART 口并已烧录配套固件。");
    }

    private static int remainingMillis(long deadline, int maximum) {
        return (int) Math.max(1, Math.min(maximum, deadline - SystemClock.elapsedRealtime()));
    }

    private static JSONObject parseLine(byte[] line, int length, byte[] prefix, String action,
                                        Map<String, Network> networks) throws JSONException {
        if (length > 0 && line[length - 1] == '\r') length--;
        if (length <= prefix.length) return null;
        for (int i = 0; i < prefix.length; i++) if (line[i] != prefix[i]) return null;
        String[] fields = new String(line, prefix.length, length - prefix.length, StandardCharsets.US_ASCII).split(" ", -1);
        if (fields.length == 2 && "ERROR".equals(fields[0])) return failure(deviceError(fields[1], action));

        if ("set".equals(action)) {
            return fields.length == 1 && "SAVED".equals(fields[0]) ? ok().put("saved", true) : null;
        }
        if ("get".equals(action)) {
            if (fields.length != 3 || !"STATUS".equals(fields[0])) return null;
            String ssid = "-".equals(fields[1]) ? "" : ssidFromHex(fields[1]);
            String ip = "-".equals(fields[2]) ? "" : validIp(fields[2]);
            return ssid != null && ip != null ? ok().put("ssid", ssid).put("ip", ip) : null;
        }
        if (fields.length == 1 && "DONE".equals(fields[0])) {
            List<Network> sorted = new ArrayList<>(networks.values());
            Collections.sort(sorted, (left, right) -> Integer.compare(right.rssi, left.rssi));
            JSONArray results = new JSONArray();
            for (Network network : sorted) {
                results.put(new JSONObject().put("ssid", network.ssid).put("rssi", network.rssi).put("open", network.open));
            }
            return ok().put("networks", results);
        }
        if (fields.length == 4 && "AP".equals(fields[0])) keepNetwork(fields, networks);
        return null;
    }

    private static void keepNetwork(String[] fields, Map<String, Network> networks) {
        String ssid = ssidFromHex(fields[1]);
        if (ssid == null || !fields[2].matches("-?[0-9]{1,3}")) return;
        int rssi = Integer.parseInt(fields[2]);
        boolean open = "OPEN".equals(fields[3]);
        if (rssi < -128 || rssi > 0 || (!open && !"SECURED".equals(fields[3]))) return;
        Network previous = networks.get(ssid);
        if ((previous == null && networks.size() < MAX_NETWORKS) || (previous != null && rssi > previous.rssi)) {
            networks.put(ssid, new Network(ssid, rssi, open));
        }
    }

    private static int hexDigit(char value) {
        if (value >= '0' && value <= '9') return value - '0';
        if (value >= 'a' && value <= 'f') return value - 'a' + 10;
        if (value >= 'A' && value <= 'F') return value - 'A' + 10;
        return -1;
    }

    private static String ssidFromHex(String hex) {
        if (hex.isEmpty() || hex.length() > 64 || (hex.length() & 1) != 0) return null;
        byte[] data = new byte[hex.length() / 2];
        for (int i = 0; i < data.length; i++) {
            int high = hexDigit(hex.charAt(2 * i));
            int low = hexDigit(hex.charAt(2 * i + 1));
            if (high < 0 || low < 0) return null;
            data[i] = (byte) ((high << 4) | low);
        }
        try {
            String value = StandardCharsets.UTF_8.newDecoder().decode(ByteBuffer.wrap(data)).toString();
            return validSsidText(value) ? value : null;
        } catch (CharacterCodingException ignored) {
            return null;
        }
    }

    private static String validIp(String value) {
        if (!value.matches("(?:[0-9]{1,3}\\.){3}[0-9]{1,3}")) return null;
        String[] groups = value.split("\\.");
        int[] octets = new int[4];
        for (int i = 0; i < octets.length; i++) {
            octets[i] = Integer.parseInt(groups[i]);
            if (octets[i] > 255) return null;
        }
        if (octets[0] == 0 || octets[0] == 127 || octets[0] >= 224
                || (octets[0] == 169 && octets[1] == 254)) return null;
        return octets[0] + "." + octets[1] + "." + octets[2] + "." + octets[3];
    }

    private static String deviceError(String code, String action) {
        switch (code) {
            case "FORMAT": return "scan".equals(action) ? "盒子固件不支持 Wi-Fi 扫描，可以手动填写名称。"
                    : "盒子无法识别串口请求，请确认已烧录配套固件。";
            case "SSID": return "盒子拒绝了 Wi-Fi 名称，请检查名称和长度。";
            case "PASSWORD": return "盒子拒绝了 Wi-Fi 密码格式。";
            case "STORAGE": return "盒子无法保存 Wi-Fi 配置，请重启后重试。";
            case "SCAN_BUSY": return "盒子正在扫描或连接 Wi-Fi，请稍后重试。";
            case "SCAN_FAILED": return "盒子未能完成 Wi-Fi 扫描，请重试或手动填写名称。";
            default: return "盒子拒绝了 USB 配网请求。";
        }
    }

    private static JSONObject ok() throws JSONException {
        return new JSONObject().put("ok", true);
    }

    private static JSONObject failure(String message) {
        try {
            return new JSONObject().put("ok", false).put("error", message);
        } catch (JSONException impossible) {
            throw new AssertionError(impossible);
        }
    }

    private static final class Network {
        final String ssid;
        final int rssi;
        final boolean open;

        Network(String ssid, int rssi, boolean open) {
            this.ssid = ssid;
            this.rssi = rssi;
            this.open = open;
        }
    }

    private static final class ProvisioningError extends Exception {
        ProvisioningError(String message) { super(message); }
    }
}
