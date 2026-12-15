package com.esp32voice.console;

import android.Manifest;
import android.content.Context;
import android.content.pm.PackageManager;
import android.media.AudioAttributes;
import android.media.AudioDeviceInfo;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.media.AudioRecord;
import android.media.AudioRecordingConfiguration;
import android.media.AudioRouting;
import android.media.AudioTrack;
import android.media.MediaRecorder;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.util.Collections;
import java.util.HashMap;
import java.util.Map;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/** Foreground-only USB microphone audition. Call stop() when the Activity pauses. */
public final class UsbMonitor {
    private static final int RATE = 48000;
    private static final int BLOCK = 480;
    private static final int PCM = AudioFormat.ENCODING_PCM_16BIT;
    private static final String ROUTE_ERROR = "返听音频设备已切换，请重新选择 USB 麦克风和耳机。";
    private static final String CALL_ERROR = "通话时已停止返听，可以继续调节盒子的效果。";

    private final Context context;
    private final AudioManager audio;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Object lock = new Object();
    private Session active;
    private volatile String lastError;
    private volatile Runnable stateListener;

    private static final class Session {
        final int inputId;
        final int outputId;
        final CountDownLatch ready = new CountDownLatch(1);
        volatile int volume;
        volatile boolean running;
        volatile boolean cancelled;
        volatile String error;
        AudioTrack output;

        Session(int inputId, int outputId, int volume) {
            this.inputId = inputId;
            this.outputId = outputId;
            this.volume = volume;
        }
    }

    public UsbMonitor(Context context) {
        this.context = context.getApplicationContext();
        audio = this.context.getSystemService(AudioManager.class);
    }

    /** Called on the main thread when playback starts or has been released. */
    public void setStateListener(Runnable listener) {
        stateListener = listener;
    }

    private void reportState() {
        main.post(() -> {
            Runnable listener = stateListener;
            if (listener != null) listener.run();
        });
    }

    /** Run bridge actions on a background thread. */
    public JSONObject run(String action, JSONObject payload) {
        if (audio == null) return error("此设备未提供 Android 音频服务。");
        try {
            if ("list".equals(action)) return list();
            if ("start".equals(action)) {
                int input = number(payload, "inputId", 1, Integer.MAX_VALUE);
                int output = payload.isNull("outputId") ? 0 :
                        number(payload, "outputId", 1, Integer.MAX_VALUE);
                return start(input, output, number(payload, "volume", 0, 100));
            }
            if ("stop".equals(action)) {
                stop();
                return ok();
            }
            if ("volume".equals(action)) {
                int volume = number(payload, "volume", 0, 100);
                synchronized (lock) {
                    if (active != null) active.volume = volume;
                }
                return ok();
            }
            return error("未知返听操作。");
        } catch (IllegalArgumentException e) {
            return error("请选择有效的 USB 麦克风、耳机和音量。");
        } catch (JSONException | IllegalStateException | SecurityException e) {
            return error("无法读取返听状态，请检查设备连接和录音权限。");
        }
    }

    private static int number(JSONObject object, String key, int min, int max) {
        Object value = object == null ? null : object.opt(key);
        if (!(value instanceof Number)) throw new IllegalArgumentException(key);
        double n = ((Number) value).doubleValue();
        if (!(n >= min && n <= max) || n != (int) n) throw new IllegalArgumentException(key);
        return (int) n;
    }

    private static JSONObject ok() {
        return new JSONObject(Collections.singletonMap("ok", true));
    }

    private static JSONObject error(String message) {
        Map<String, Object> fields = new HashMap<>();
        fields.put("ok", false);
        fields.put("error", message);
        return new JSONObject(fields);
    }

    private JSONObject list() throws JSONException {
        JSONArray inputs = new JSONArray();
        JSONArray outputs = new JSONArray();
        for (AudioDeviceInfo device : audio.getDevices(AudioManager.GET_DEVICES_ALL)) {
            boolean input = usbInput(device);
            boolean output = headphone(device, true);
            if (!input && !output) continue;
            JSONObject item = new JSONObject();
            item.put("id", device.getId());
            item.put("name", device.getProductName().toString());
            if (input) inputs.put(item);
            if (output) outputs.put(item);
        }
        JSONObject result = ok().put("inputs", inputs).put("outputs", outputs);
        synchronized (lock) {
            result.put("running", active != null && active.running && !active.cancelled);
        }
        String reason = lastError;
        if (reason != null) result.put("monitorError", reason);
        return result;
    }

    private static boolean usbInput(AudioDeviceInfo device) {
        return device != null && device.isSource() &&
                (device.getType() == AudioDeviceInfo.TYPE_USB_DEVICE ||
                 device.getType() == AudioDeviceInfo.TYPE_USB_HEADSET);
    }

    private static boolean headphone(AudioDeviceInfo device, boolean explicitlySelected) {
        if (device == null || !device.isSink()) return false;
        switch (device.getType()) {
            case AudioDeviceInfo.TYPE_WIRED_HEADPHONES:
            case AudioDeviceInfo.TYPE_WIRED_HEADSET:
            case AudioDeviceInfo.TYPE_USB_HEADSET:
            case AudioDeviceInfo.TYPE_BLE_HEADSET:
                return true;
            case AudioDeviceInfo.TYPE_BLUETOOTH_A2DP:
                // A2DP can be a speaker, so the user must select it explicitly.
                return explicitlySelected;
            default:
                return false;
        }
    }

    private AudioDeviceInfo findDevice(int id, int flag) {
        for (AudioDeviceInfo device : audio.getDevices(flag)) {
            if (device.getId() == id) return device;
        }
        return null;
    }

    private JSONObject start(int input, int output, int volume) {
        Session session = new Session(input, output, volume);
        synchronized (lock) {
            if (active != null) return error("已有返听任务，请先停止并稍候。");
            active = session;
            lastError = null;
            new Thread(() -> play(session), "esp32-usb-monitor").start();
        }
        try {
            if (!session.ready.await(2000, TimeUnit.MILLISECONDS)) {
                requestStop(session, "无法确认耳机和 USB 麦克风的实际路由。");
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            requestStop(session, null);
        }
        if (session.running && !session.cancelled) return ok();
        String reason = session.error;
        return error(reason != null ? reason : "返听已停止。");
    }

    /** Stop asynchronously and mute any queued audio immediately. Safe from onPause(). */
    public void stop() {
        Session session;
        synchronized (lock) {
            session = active;
        }
        if (session != null) requestStop(session, null);
    }

    private static void requestStop(Session session, String reason) {
        synchronized (session) {
            if (session.cancelled) return;
            session.error = reason;
            session.cancelled = true;
            if (session.output != null) {
                try {
                    session.output.setVolume(0f);
                } catch (IllegalStateException ignored) {
                    // The audio service may already have stopped this track.
                }
            }
            session.ready.countDown();
        }
    }

    private boolean inputRouted(Session session, AudioDeviceInfo device) {
        return usbInput(device) && device.getId() == session.inputId;
    }

    private boolean outputRouted(Session session, AudioDeviceInfo device) {
        return headphone(device, session.outputId != 0) &&
                (session.outputId == 0 || device.getId() == session.outputId);
    }

    private boolean unavailableForMonitor() {
        // Ringing and calls both take precedence over local audition.
        return audio.getMode() != AudioManager.MODE_NORMAL;
    }

    private void play(Session session) {
        AudioRecord record = null;
        AudioTrack track = null;
        AudioRouting.OnRoutingChangedListener routing = null;
        try {
            if (session.cancelled) return;
            if (unavailableForMonitor()) throw new IllegalStateException(CALL_ERROR);
            if (context.checkSelfPermission(Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) {
                throw new SecurityException();
            }
            AudioDeviceInfo source = findDevice(session.inputId, AudioManager.GET_DEVICES_INPUTS);
            AudioDeviceInfo sink = findDevice(session.outputId, AudioManager.GET_DEVICES_OUTPUTS);
            if (!usbInput(source) || (session.outputId != 0 && !headphone(sink, true))) {
                throw new IllegalStateException(ROUTE_ERROR);
            }
            int recordBytes = AudioRecord.getMinBufferSize(RATE, AudioFormat.CHANNEL_IN_MONO, PCM);
            int trackBytes = AudioTrack.getMinBufferSize(RATE, AudioFormat.CHANNEL_OUT_MONO, PCM);
            if (recordBytes <= 0 || trackBytes <= 0) {
                throw new IllegalStateException("手机无法建立 48 kHz 单声道返听。");
            }
            record = new AudioRecord.Builder().setAudioSource(MediaRecorder.AudioSource.MIC)
                    .setAudioFormat(format(AudioFormat.CHANNEL_IN_MONO))
                    .setBufferSizeInBytes(Math.max(recordBytes, BLOCK * 4)).build();
            track = new AudioTrack.Builder()
                    .setAudioAttributes(new AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA)
                            .setContentType(AudioAttributes.CONTENT_TYPE_SPEECH).build())
                    .setAudioFormat(format(AudioFormat.CHANNEL_OUT_MONO))
                    .setTransferMode(AudioTrack.MODE_STREAM)
                    .setBufferSizeInBytes(Math.max(trackBytes, BLOCK * 4)).build();
            if (record.getState() != AudioRecord.STATE_INITIALIZED || track.getState() != AudioTrack.STATE_INITIALIZED) {
                throw new IllegalStateException("手机无法初始化 USB 返听。");
            }
            if (!record.setPreferredDevice(source) || (sink != null && !track.setPreferredDevice(sink))) {
                throw new IllegalStateException(ROUTE_ERROR);
            }
            track.setVolume(0f);
            synchronized (session) {
                if (session.cancelled) return;
                session.output = track;
            }
            AudioRecord inputTrack = record;
            routing = changed -> {
                if (session.running && !session.cancelled) {
                    AudioDeviceInfo device = changed.getRoutedDevice();
                    boolean valid = changed == inputTrack ? inputRouted(session, device) : outputRouted(session, device);
                    if (!valid) requestStop(session, ROUTE_ERROR);
                }
            };
            record.addOnRoutingChangedListener(routing, main);
            track.addOnRoutingChangedListener(routing, main);
            if (session.cancelled) return;
            if (unavailableForMonitor()) throw new IllegalStateException(CALL_ERROR);
            record.startRecording();
            track.play();
            // Prime playback silently so the platform establishes the real route.
            track.write(new short[BLOCK], 0, BLOCK, AudioTrack.WRITE_NON_BLOCKING);
            long deadline = SystemClock.elapsedRealtime() + 1000;
            while (!session.cancelled) {
                if (unavailableForMonitor()) throw new IllegalStateException(CALL_ERROR);
                if (inputRouted(session, record.getRoutedDevice()) && outputRouted(session, track.getRoutedDevice())) break;
                if (SystemClock.elapsedRealtime() >= deadline) throw new IllegalStateException(ROUTE_ERROR);
                SystemClock.sleep(10);
            }
            if (session.cancelled) return;
            if (record.getRecordingState() != AudioRecord.RECORDSTATE_RECORDING) {
                throw new IllegalStateException("USB 麦克风未开始录音。");
            }
            session.running = true;
            session.ready.countDown();
            reportState();
            transfer(session, record, track);
        } catch (SecurityException e) {
            requestStop(session, "请先授予麦克风权限再开始返听。");
        } catch (IllegalStateException | IllegalArgumentException e) {
            requestStop(session, e.getMessage() == null ? "USB 返听已停止。" : e.getMessage());
        } finally {
            synchronized (session) {
                session.running = false;
                session.output = null;
            }
            if (track != null) {
                if (routing != null) track.removeOnRoutingChangedListener(routing);
                track.release();
            }
            if (record != null) {
                if (routing != null) record.removeOnRoutingChangedListener(routing);
                record.release();
            }
            synchronized (lock) {
                lastError = session.error;
                active = null;
            }
            session.ready.countDown();
            reportState();
        }
    }

    private static AudioFormat format(int channel) {
        return new AudioFormat.Builder().setEncoding(PCM).setSampleRate(RATE).setChannelMask(channel).build();
    }

    private void transfer(Session session, AudioRecord record, AudioTrack track) {
        short[] buffer = new short[BLOCK];
        int available = 0;
        int offset = 0;
        int appliedVolume = -1;
        long nextCheck = 0;
        long lastProgress = SystemClock.elapsedRealtime();
        while (!session.cancelled) {
            long now = SystemClock.elapsedRealtime();
            if (now >= nextCheck) {
                if (unavailableForMonitor()) throw new IllegalStateException(CALL_ERROR);
                if (!inputRouted(session, record.getRoutedDevice()) || !outputRouted(session, track.getRoutedDevice())) {
                    throw new IllegalStateException(ROUTE_ERROR);
                }
                if (Build.VERSION.SDK_INT >= 29) {
                    AudioRecordingConfiguration config = record.getActiveRecordingConfiguration();
                    if (config != null && config.isClientSilenced()) {
                        throw new IllegalStateException("麦克风正由其他应用使用，返听已停止。");
                    }
                }
                nextCheck = now + 100;
            }
            int desiredVolume = session.volume;
            if (desiredVolume != appliedVolume) {
                synchronized (session) {
                    if (session.cancelled) break;
                    track.setVolume(desiredVolume / 100f);
                }
                appliedVolume = desiredVolume;
            }
            if (offset == available) {
                available = record.read(buffer, 0, buffer.length, AudioRecord.READ_NON_BLOCKING);
                offset = 0;
                if (available < 0) throw new IllegalStateException("USB 麦克风读取失败，返听已停止。");
            }
            if (offset < available && !session.cancelled) {
                int written = track.write(buffer, offset, available - offset, AudioTrack.WRITE_NON_BLOCKING);
                if (written < 0) throw new IllegalStateException("耳机输出失败，返听已停止。");
                if (written > 0) {
                    offset += written;
                    lastProgress = now;
                    continue;
                }
            }
            if (now - lastProgress > 1000) throw new IllegalStateException("返听音频流中断，请检查 USB 和耳机连接。");
            SystemClock.sleep(3);
        }
    }
}
