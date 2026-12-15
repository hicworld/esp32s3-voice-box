package com.esp32voice.console;

import android.Manifest;
import android.app.Activity;
import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.database.Cursor;
import android.graphics.Color;
import android.net.Uri;
import android.os.Bundle;
import android.provider.OpenableColumns;
import android.view.WindowManager;
import android.webkit.JavascriptInterface;
import android.webkit.PermissionRequest;
import android.webkit.WebChromeClient;
import android.webkit.WebResourceRequest;
import android.webkit.WebResourceResponse;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.widget.FrameLayout;
import android.widget.Toast;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.ByteArrayInputStream;
import java.io.DataInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.Collections;
import java.util.HashMap;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.RejectedExecutionException;

public final class MainActivity extends Activity {
    private static final String APP_HOST = "console.esp32.local";
    private static final String APP_URL = "https://" + APP_HOST + "/";
    private static final String ADDRESS_KEY = "box_address";
    private static final int MIC_PERMISSION = 21;
    private static final int PICK_FIRMWARE = 22;
    private static final int MAX_REQUEST_BYTES = 1024;
    private static final int BACKGROUND_COLOR = Color.rgb(20, 21, 29);

    private final ExecutorService networkWorker = Executors.newSingleThreadExecutor();
    private final ExecutorService uartWorker = Executors.newSingleThreadExecutor();
    private final ExecutorService audioWorker = Executors.newSingleThreadExecutor();
    private volatile boolean destroyed;
    private volatile boolean resumed;
    private volatile String address;
    private volatile boolean flashInProgress;
    private volatile boolean monitorStarting;
    private SharedPreferences preferences;
    private WebView web;
    private UsbWifi usbWifi;
    private UsbMonitor monitor;
    private String pendingMonitorId;
    private JSONObject pendingMonitorOptions;
    private boolean monitorPermissionGranted;
    private String firmwarePickerId;
    private FlashImages selectedFirmware;

    @Override
    protected void onCreate(Bundle savedState) {
        super.onCreate(savedState);
        preferences = getSharedPreferences("console", MODE_PRIVATE);
        String defaultAddress = BoxHttp.normalizeAddress(BuildConfig.DEFAULT_BOX_ADDRESS);
        address = BoxHttp.normalizeAddress(preferences.getString(ADDRESS_KEY, defaultAddress));
        if (address.isEmpty()) address = defaultAddress;
        usbWifi = new UsbWifi(this);
        monitor = new UsbMonitor(this);
        monitor.setStateListener(this::reportMonitorState);

        FrameLayout container = new FrameLayout(this);
        container.setBackgroundColor(BACKGROUND_COLOR);
        container.setOnApplyWindowInsetsListener((view, insets) -> {
            view.setPadding(insets.getSystemWindowInsetLeft(), insets.getSystemWindowInsetTop(),
                    insets.getSystemWindowInsetRight(), insets.getSystemWindowInsetBottom());
            return insets;
        });

        web = new WebView(this);
        web.setBackgroundColor(BACKGROUND_COLOR);
        WebSettings settings = web.getSettings();
        settings.setJavaScriptEnabled(true);
        settings.setAllowFileAccess(false);
        settings.setAllowContentAccess(false);
        settings.setMixedContentMode(WebSettings.MIXED_CONTENT_NEVER_ALLOW);
        web.setWebViewClient(new ConsoleAssets());
        web.setWebChromeClient(new WebChromeClient() {
            @Override
            public void onPermissionRequest(PermissionRequest request) {
                request.deny();
            }
        });
        web.addJavascriptInterface(new NativeBridge(), "BoxNative");
        container.addView(web, new FrameLayout.LayoutParams(-1, -1));
        setContentView(container);
        web.loadUrl(APP_URL);
    }

    @Override
    protected void onResume() {
        super.onResume();
        resumed = true;
        web.onResume();
        startMonitorAfterPermission();
    }

    @Override
    protected void onPause() {
        resumed = false;
        monitor.stop();
        evaluate("window.onBoxMonitorState?.({active:false});");
        web.onPause();
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        destroyed = true;
        usbWifi.close();
        monitor.setStateListener(null);
        monitor.stop();
        networkWorker.shutdownNow();
        uartWorker.shutdownNow();
        audioWorker.shutdownNow();
        web.removeJavascriptInterface("BoxNative");
        web.stopLoading();
        ((FrameLayout) web.getParent()).removeView(web);
        web.destroy();
        super.onDestroy();
    }

    @Override
    public void onBackPressed() {
        if (flashInProgress) {
            Toast.makeText(this, "固件正在烧录，请等待写入和校验完成。", Toast.LENGTH_SHORT).show();
            return;
        }
        super.onBackPressed();
    }

    private static boolean isAppOrigin(Uri uri) {
        return "https".equals(uri.getScheme()) && APP_HOST.equals(uri.getHost())
                && uri.getUserInfo() == null && uri.getPort() == -1;
    }

    private final class ConsoleAssets extends WebViewClient {
        @Override
        public boolean shouldOverrideUrlLoading(WebView view, WebResourceRequest request) {
            Uri url = request.getUrl();
            return !isAppOrigin(url) || !"/".equals(url.getPath()) || url.getQuery() != null;
        }

        @Override
        public WebResourceResponse shouldInterceptRequest(WebView view, WebResourceRequest request) {
            Uri url = request.getUrl();
            if (!isAppOrigin(url) || url.getQuery() != null || !"GET".equals(request.getMethod())) {
                return blocked();
            }
            String path = url.getPath();
            String asset;
            String type;
            if ("/".equals(path)) {
                asset = "index.html";
                type = "text/html";
            } else if ("/mobile.css".equals(path)) {
                asset = "mobile.css";
                type = "text/css";
            } else if ("/bridge.js".equals(path) || "/mobile.js".equals(path)) {
                asset = path.substring(1);
                type = "application/javascript";
            } else {
                return blocked();
            }
            try {
                Map<String, String> headers = new HashMap<>();
                headers.put("Cache-Control", "no-store");
                headers.put("Content-Security-Policy", "default-src 'none'; script-src 'self' 'unsafe-inline'; "
                        + "style-src 'self' 'unsafe-inline'; connect-src 'none'; "
                        + "frame-src 'none'; form-action 'none'; base-uri 'none'");
                return new WebResourceResponse(type, "utf-8", 200, "OK", headers, getAssets().open(asset));
            } catch (IOException error) {
                return blocked();
            }
        }
    }

    private static WebResourceResponse blocked() {
        return new WebResourceResponse("text/plain", "utf-8", 403, "Forbidden", Collections.emptyMap(),
                new ByteArrayInputStream(new byte[0]));
    }

    private static boolean validId(String id) {
        return id != null && id.matches("[a-zA-Z0-9_-]{1,100}");
    }

    private static JSONObject options(String payload) throws JSONException {
        if (payload == null || payload.getBytes(StandardCharsets.UTF_8).length > MAX_REQUEST_BYTES) {
            throw new JSONException("Invalid request size");
        }
        return new JSONObject(payload);
    }

    private static JSONObject error(String message) {
        JSONObject result = new JSONObject();
        try {
            result.put("ok", false);
            result.put("error", message);
        } catch (JSONException impossible) {
            throw new AssertionError(impossible);
        }
        return result;
    }

    private void evaluate(String script) {
        runOnUiThread(() -> {
            if (!destroyed) web.evaluateJavascript(script, null);
        });
    }

    private void sendHttp(String id, BoxHttp.Result reply) {
        evaluate("window.onBoxHttpResult?.(" + JSONObject.quote(id) + ","
                + reply.status() + "," + JSONObject.quote(reply.body()) + ");");
    }

    private void sendResult(String callback, String id, JSONObject result) {
        evaluate("window." + callback + "?.(" + JSONObject.quote(id) + ",JSON.parse("
                + JSONObject.quote(result.toString()) + "));");
    }

    private void reportMonitorState() {
        JSONObject state = monitor.run("list", new JSONObject());
        evaluate("window.onBoxMonitorState?.({active:" + state.optBoolean("running") + ",error:"
                + JSONObject.quote(state.optString("monitorError", "")) + "});");
    }

    private void execute(ExecutorService worker, Runnable task) {
        if (destroyed) return;
        try {
            worker.execute(task);
        } catch (RejectedExecutionException ignored) {
            // The activity can close between a JavaScript call and dispatch.
        }
    }

    public final class NativeBridge {
        @JavascriptInterface
        public String getAddress() {
            return address;
        }

        @JavascriptInterface
        public String setAddress(String value) {
            if (flashInProgress) return "";
            String normalized = BoxHttp.normalizeAddress(value);
            if (!normalized.isEmpty()) {
                preferences.edit().putString(ADDRESS_KEY, normalized).apply();
                address = normalized;
            }
            return normalized;
        }

        @JavascriptInterface
        public void request(String method, String payload, String id, String pageAddress) {
            if (!validId(id)) return;
            String target = address;
            if (target.isEmpty()) {
                sendHttp(id, BoxHttp.error(400, "请填写设备地址，或通过 USB 配网读取盒子的 IP。"));
                return;
            }
            if (!target.equals(pageAddress)) {
                sendHttp(id, BoxHttp.error(409, "设备地址已切换，请刷新控制台。"));
                return;
            }
            byte[] body;
            try {
                if ("GET".equals(method)) {
                    body = null;
                } else if ("POST".equals(method)) {
                    if (flashInProgress) {
                        sendHttp(id, BoxHttp.error(409, "请等待固件烧录完成。"));
                        return;
                    }
                    options(payload);
                    body = payload.getBytes(StandardCharsets.UTF_8);
                } else {
                    throw new JSONException("Invalid method");
                }
            } catch (JSONException error) {
                sendHttp(id, BoxHttp.error(400, "控制参数格式无效。"));
                return;
            }
            execute(networkWorker, () -> {
                BoxHttp.Result reply = BoxHttp.send(target, method, body);
                try {
                    new JSONObject(reply.body());
                } catch (JSONException error) {
                    reply = BoxHttp.error(502, "设备返回了无效状态，请检查盒子的地址。");
                }
                sendHttp(id, reply);
            });
        }

        @JavascriptInterface
        public void wifi(String action, String payload, String id) {
            if (!validId(id)) return;
            if (flashInProgress) {
                sendResult("onBoxWifiResult", id, error("串口正在烧录，请等待完成。"));
                return;
            }
            execute(uartWorker, () -> {
                JSONObject reply;
                try {
                    reply = usbWifi.run(action, options(payload));
                } catch (JSONException error) {
                    reply = MainActivity.error("Wi-Fi 请求格式无效。");
                }
                sendResult("onBoxWifiResult", id, reply);
            });
        }

        @JavascriptInterface
        public void monitor(String action, String payload, String id) {
            if (!validId(id)) return;
            try {
                JSONObject request = options(payload);
                runOnUiThread(() -> requestMonitor(action, request, id));
            } catch (JSONException error) {
                sendResult("onBoxMonitorResult", id, MainActivity.error("返听参数格式无效。"));
            }
        }

        @JavascriptInterface
        public void flash(String action, String id) {
            if (validId(id)) runOnUiThread(() -> requestFlash(action, id));
        }
    }

    private void requestFlash(String action, String id) {
        if (!resumed || flashInProgress || firmwarePickerId != null) {
            sendResult("onBoxFlashResult", id, error("请在控制台前台操作，并等待当前固件任务完成。"));
            return;
        }
        if ("pick".equals(action)) {
            selectedFirmware = null;
            firmwarePickerId = id;
            Intent choose = new Intent(Intent.ACTION_OPEN_DOCUMENT)
                    .addCategory(Intent.CATEGORY_OPENABLE)
                    .setType("*/*")
                    .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
            try {
                startActivityForResult(choose, PICK_FIRMWARE);
            } catch (ActivityNotFoundException error) {
                firmwarePickerId = null;
                sendResult("onBoxFlashResult", id, MainActivity.error("系统文件选择器无法打开。"));
            }
            return;
        }
        if (!"start".equals(action) || selectedFirmware == null) {
            sendResult("onBoxFlashResult", id, error("请先选择本项目的应用固件 .bin。"));
            return;
        }
        if (pendingMonitorId != null || monitorStarting || monitor.run("list", new JSONObject()).optBoolean("running")) {
            sendResult("onBoxFlashResult", id, error("请先停止本机试听。"));
            return;
        }
        FlashImages firmware = selectedFirmware;
        flashInProgress = true;
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        execute(uartWorker, () -> {
            JSONObject result;
            try {
                result = usbWifi.runFlash(firmware, loadPartitionTable(), (phase, percent) ->
                        evaluate("window.onBoxFlashProgress?.({phase:" + JSONObject.quote(phase)
                                + ",percent:" + percent + "});"));
            } catch (IOException error) {
                result = MainActivity.error("App 缺少本项目的分区表，无法核对设备布局。");
            }
            JSONObject reply = result;
            runOnUiThread(() -> {
                if (destroyed) return;
                flashInProgress = false;
                getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                sendResult("onBoxFlashResult", id, reply);
            });
        });
    }

    private byte[] loadPartitionTable() throws IOException {
        byte[] table = new byte[0xc00];
        try (DataInputStream input = new DataInputStream(getAssets().open("partition-table.bin"))) {
            input.readFully(table);
            if (input.read() != -1) throw new IOException("Unexpected partition table size");
        }
        return table;
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode != PICK_FIRMWARE || firmwarePickerId == null) return;
        String id = firmwarePickerId;
        Uri uri = data == null ? null : data.getData();
        if (resultCode != RESULT_OK || uri == null) {
            firmwarePickerId = null;
            JSONObject canceled = new JSONObject();
            try {
                canceled.put("ok", false).put("canceled", true);
            } catch (JSONException impossible) {
                throw new AssertionError(impossible);
            }
            sendResult("onBoxFlashResult", id, canceled);
            return;
        }
        execute(uartWorker, () -> readSelectedFirmware(uri, id));
    }

    private void readSelectedFirmware(Uri uri, String id) {
        FlashImages firmware = null;
        JSONObject reply;
        try {
            String name = firmwareName(uri);
            try (InputStream input = getContentResolver().openInputStream(uri)) {
                if (input == null) throw new IOException("无法打开所选固件文件。");
                firmware = FlashImages.read(input, name);
            }
            reply = new JSONObject().put("ok", true).put("name", name)
                    .put("size", firmware.images[0].length);
        } catch (IOException error) {
            reply = error(error.getMessage() == null ? "无法读取所选固件文件。" : error.getMessage());
        } catch (RuntimeException | JSONException error) {
            reply = error("无法读取所选固件文件。请将 .bin 保存到手机后重新选择。");
        }
        FlashImages parsed = firmware;
        JSONObject result = reply;
        runOnUiThread(() -> {
            if (destroyed) return;
            selectedFirmware = result.optBoolean("ok") ? parsed : null;
            firmwarePickerId = null;
            sendResult("onBoxFlashResult", id, result);
        });
    }

    private String firmwareName(Uri uri) throws IOException {
        String[] columns = {OpenableColumns.DISPLAY_NAME};
        try (Cursor cursor = getContentResolver().query(uri, columns, null, null, null)) {
            if (cursor != null && cursor.moveToFirst()) {
                int column = cursor.getColumnIndex(OpenableColumns.DISPLAY_NAME);
                String name = column < 0 ? null : cursor.getString(column);
                if (name != null && !name.isEmpty() && name.length() <= 200) return name;
            }
        }
        throw new IOException("无法读取固件文件名，请选择本地的 .bin 文件。");
    }

    private void requestMonitor(String action, JSONObject request, String id) {
        if (flashInProgress) {
            sendResult("onBoxMonitorResult", id, error("请等待固件烧录完成。"));
            return;
        }
        if ("start".equals(action) && checkSelfPermission(Manifest.permission.RECORD_AUDIO)
                != PackageManager.PERMISSION_GRANTED) {
            if (pendingMonitorId != null) {
                sendResult("onBoxMonitorResult", id, error("正在等待麦克风授权。"));
                return;
            }
            pendingMonitorId = id;
            pendingMonitorOptions = request;
            requestPermissions(new String[]{Manifest.permission.RECORD_AUDIO}, MIC_PERMISSION);
        } else {
            runMonitor(action, request, id);
        }
    }

    private void runMonitor(String action, JSONObject request, String id) {
        boolean starting = "start".equals(action);
        if (starting) monitorStarting = true;
        execute(audioWorker, () -> {
            try {
                JSONObject result;
                if (starting && (!resumed || flashInProgress)) {
                    result = error("请回到控制台后开始耳机返听。");
                } else {
                    result = monitor.run(action, request);
                    if (starting && !resumed) {
                        monitor.stop();
                        result = error("返听已结束，请回到控制台后重新开始。");
                    }
                }
                sendResult("onBoxMonitorResult", id, result);
            } finally {
                if (starting) monitorStarting = false;
            }
        });
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] results) {
        super.onRequestPermissionsResult(requestCode, permissions, results);
        if (requestCode != MIC_PERMISSION || pendingMonitorId == null) return;
        monitorPermissionGranted = results.length > 0 && results[0] == PackageManager.PERMISSION_GRANTED;
        if (monitorPermissionGranted) {
            startMonitorAfterPermission();
        } else {
            sendResult("onBoxMonitorResult", pendingMonitorId, error("耳机返听需要麦克风权限。"));
            pendingMonitorId = null;
            pendingMonitorOptions = null;
        }
    }

    private void startMonitorAfterPermission() {
        if (!resumed || !monitorPermissionGranted || pendingMonitorId == null) return;
        runMonitor("start", pendingMonitorOptions, pendingMonitorId);
        pendingMonitorId = null;
        pendingMonitorOptions = null;
        monitorPermissionGranted = false;
    }
}
