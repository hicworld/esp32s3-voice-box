package com.esp32voice.console;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InterruptedIOException;
import java.net.SocketTimeoutException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Arrays;
import java.util.concurrent.TimeUnit;

/** App-only, unencrypted flash update through the ESP32-S3 UART ROM loader. */
final class Esp32RomFlasher {
    interface Transport {
        int read(byte[] buffer, int timeoutMs) throws IOException;
        void write(byte[] buffer, int timeoutMs) throws IOException;
        void setDtr(boolean asserted) throws IOException;
        void setRts(boolean asserted) throws IOException;
    }

    interface Progress {
        void update(String phase, int percent);
    }

    /** The application bytes passed verification, but automatic restart failed. */
    static final class RestartRequired extends IOException {
        private static final long serialVersionUID = 1L;

        RestartRequired(IOException cause) {
            super("固件已写入并校验。请松开 BOOT，再按 RST/EN 启动。", cause);
        }
    }

    private static final int APP_OFFSET = 0x10000;
    private static final int APP_CAPACITY = 0x100000;
    private static final int TABLE_OFFSET = 0x8000;
    private static final int FLASH_SIZE = 2 * 1024 * 1024;
    private static final int SECTOR = 4096;
    private static final int BLOCK = 1024;
    private static final int CHIP_ID = 9;
    private static final int FLASH_BEGIN = 0x02;
    private static final int FLASH_DATA = 0x03;
    private static final int FLASH_END = 0x04;
    private static final int SYNC = 0x08;
    private static final int SPI_SET_PARAMS = 0x0b;
    private static final int SPI_ATTACH = 0x0d;
    private static final int SPI_FLASH_MD5 = 0x13;
    private static final int GET_SECURITY_INFO = 0x14;
    private static final int SLIP_END = 0xc0;
    private static final int SLIP_ESCAPE = 0xdb;
    private static final int SLIP_END_ESCAPE = 0xdc;
    private static final int SLIP_ESCAPE_ESCAPE = 0xdd;
    private static final int HEADER = 8;
    private static final int STATUS = 4;
    private static final String BOOT_HELP = "按住 BOOT，点按 RST/EN，再松开 BOOT 后重试。";

    private final Transport serial;
    private final Progress progress;
    private final byte[] received = new byte[512];
    private final byte[] frame = new byte[128];
    private int readPosition;
    private int readLength;
    private int frameLength;
    private boolean inFrame;
    private boolean escaped;
    private boolean discarded;
    private long jobDeadline;

    Esp32RomFlasher(Transport transport, Progress progress) {
        this.serial = transport;
        this.progress = progress;
    }

    /** Transport must be open at 115200 baud, 8 data bits, no parity, one stop bit. */
    synchronized void flash(int[] offsets, byte[][] images, byte[] expectedPartitionTable) throws IOException {
        if (offsets == null || offsets.length != 1 || offsets[0] != APP_OFFSET ||
                images == null || images.length != 1 || images[0] == null ||
                images[0].length < 24 || images[0].length > APP_CAPACITY) {
            throw new IOException("仅支持写入 0x10000 的单个 ESP32-S3 应用镜像。");
        }
        if (expectedPartitionTable == null || expectedPartitionTable.length < 32 ||
                expectedPartitionTable.length > SECTOR || expectedPartitionTable.length % 32 != 0) {
            throw new IOException("缺少用于核对盒子布局的分区表。");
        }
        byte[] image = images[0].clone();
        byte[] table = expectedPartitionTable.clone();
        if (unsigned(image[0]) != 0xe9 || littleEndian(image).getShort(12) != CHIP_ID) {
            throw new IOException("文件不是 ESP32-S3 应用镜像。");
        }
        int blocks = (image.length + BLOCK - 1) / BLOCK;
        int eraseEnd = APP_OFFSET + (blocks * BLOCK + SECTOR - 1) / SECTOR * SECTOR;
        validateLayout(table, eraseEnd);
        byte[] expectedTableMd5 = digest(table);
        byte[] expectedImageMd5 = digest(image);

        jobDeadline = System.nanoTime() + TimeUnit.MINUTES.toNanos(5);
        readPosition = readLength = frameLength = 0;
        inFrame = escaped = discarded = false;
        update("connect", 0);
        connect();
        update("check", 5);
        try {
            checkSecurity();
            command(SPI_ATTACH, words(0, 0), 0, 0, 3000);
            command(SPI_SET_PARAMS, words(0, FLASH_SIZE, 65536, SECTOR, 256, 0xffff), 0, 0, 3000);
            if (!MessageDigest.isEqual(expectedTableMd5, flashMd5(TABLE_OFFSET, table.length))) {
                throw new IOException("盒子的分区表与此固件不匹配。");
            }
        } catch (IOException failure) {
            String detail = failure.getMessage();
            throw new IOException((detail != null ? detail : "烧录前检查失败。") +
                    " 请松开 BOOT，再按 RST/EN 返回原固件。", failure);
        }

        update("erase", 8);
        try {
            int wordAlignedSize = (image.length + 3) & ~3;
            // ROM rounds the erase up to sectors. Each transmitted block is 1 KiB.
            command(FLASH_BEGIN, words(wordAlignedSize, blocks, BLOCK, APP_OFFSET, 0), 0, 0, 35000);
            update("write", 10);
            int lastPercent = 10;
            byte[] payload = new byte[16 + BLOCK];
            ByteBuffer header = littleEndian(payload);
            header.putInt(0, BLOCK);
            for (int sequence = 0; sequence < blocks; sequence++) {
                header.putInt(4, sequence);
                int start = sequence * BLOCK;
                int count = Math.min(BLOCK, image.length - start);
                System.arraycopy(image, start, payload, 16, count);
                Arrays.fill(payload, 16 + count, payload.length, (byte) 0xff);
                int checksum = 0xef;
                for (int i = 16; i < payload.length; i++) checksum ^= unsigned(payload[i]);
                // Do not retry a lost ACK: the ROM response has no block sequence number.
                command(FLASH_DATA, payload, checksum, 0, 3000);
                int percent = 10 + (sequence + 1) * 85 / blocks;
                if (percent != lastPercent) {
                    update("write", percent);
                    lastPercent = percent;
                }
            }
            update("verify", 96);
            if (!MessageDigest.isEqual(expectedImageMd5, flashMd5(APP_OFFSET, image.length))) {
                throw new IOException("Flash 回读校验与应用镜像不一致。");
            }
        } catch (IOException failure) {
            throw new IOException("应用写入或校验未完成。" + BOOT_HELP + " " + failure.getMessage(), failure);
        }

        update("restart", 99);
        restart();
        update("done", 100);
    }

    private static void validateLayout(byte[] table, int eraseEnd) throws IOException {
        ByteBuffer entries = littleEndian(table);
        boolean factory = false;
        for (int at = 0; at + 32 <= table.length; at += 32) {
            int magic = entries.getShort(at) & 0xffff;
            if (magic == 0xffff || magic == 0xebeb) break;
            if (magic != 0x50aa) throw new IOException("预期分区表格式无效。");
            long start = Integer.toUnsignedLong(entries.getInt(at + 4));
            long size = Integer.toUnsignedLong(entries.getInt(at + 8));
            long end = start + size;
            if (size == 0 || end > FLASH_SIZE) throw new IOException("预期分区表地址超出 2 MB Flash。");
            boolean isFactory = table[at + 2] == 0 && table[at + 3] == 0 && start == APP_OFFSET;
            if (isFactory) {
                if (factory || eraseEnd > end || (entries.getInt(at + 28) & 1) != 0) {
                    throw new IOException("应用镜像和擦除范围必须完整落在未加密的工厂应用分区。");
                }
                factory = true;
            } else if (start < eraseEnd && end > APP_OFFSET) {
                throw new IOException("应用擦除范围与其他分区重叠。");
            }
        }
        if (!factory) throw new IOException("分区表缺少 0x10000 工厂应用分区。");
    }

    private void checkSecurity() throws IOException {
        byte[] info = command(GET_SECURITY_INFO, new byte[0], 0, 20, 3000);
        ByteBuffer fields = littleEndian(info);
        if (fields.getInt(12) != CHIP_ID) throw new IOException("UART 连接的芯片不是 ESP32-S3。");
        int flags = fields.getInt(0);
        if ((flags & 0x05) != 0 || (Integer.bitCount(unsigned(info[4])) & 1) != 0) {
            throw new IOException("设备已启用安全启动、安全下载或 Flash 加密，不能写入普通应用镜像。");
        }
    }

    private void connect() throws IOException {
        byte[] sync = new byte[36];
        Arrays.fill(sync, (byte) 0x55);
        sync[0] = 0x07;
        sync[1] = 0x07;
        sync[2] = 0x12;
        sync[3] = 0x20;
        if (trySync(sync)) return; // Allows the user to enter ROM manually before starting.

        try {
            serial.setDtr(false);
            serial.setRts(true);
            sleep(100);
            serial.setDtr(true);
            serial.setRts(false);
            sleep(50);
            serial.setDtr(false);
        } catch (IOException failure) {
            try {
                serial.setDtr(false);
                serial.setRts(false);
            } catch (IOException cleanup) {
                failure.addSuppressed(cleanup);
            }
            throw new IOException("无法自动进入下载模式。" + BOOT_HELP, failure);
        }
        for (int attempt = 0; attempt < 5; attempt++) {
            if (trySync(sync)) return;
        }
        throw new IOException("ESP32-S3 下载模式未响应。请确认连接的是 UART 口。" + BOOT_HELP);
    }

    private boolean trySync(byte[] data) throws IOException {
        try {
            command(SYNC, data, 0, 0, 450);
            return true;
        } catch (SocketTimeoutException ignored) {
            return false;
        }
    }

    private void restart() throws IOException {
        try {
            // The ROM can reset before sending a reply. The app has already passed MD5.
            send(FLASH_END, words(0), 0, deadline(2000));
            sleep(100);
        } catch (IOException failure) {
            if (Thread.currentThread().isInterrupted()) throw new RestartRequired(failure);
            try {
                serial.setDtr(false);
                serial.setRts(true);
                try {
                    sleep(100);
                } finally {
                    serial.setRts(false);
                }
            } catch (IOException resetFailure) {
                failure.addSuppressed(resetFailure);
                throw new RestartRequired(failure);
            }
        }
    }

    private byte[] flashMd5(int offset, int size) throws IOException {
        byte[] ascii = command(SPI_FLASH_MD5, words(offset, size, 0, 0), 0, 32, 12000);
        byte[] result = new byte[16];
        for (int i = 0; i < result.length; i++) {
            int high = hexDigit(ascii[2 * i]);
            int low = hexDigit(ascii[2 * i + 1]);
            if (high < 0 || low < 0) throw new IOException("芯片返回的 Flash 校验值格式无效。");
            result[i] = (byte) ((high << 4) | low);
        }
        return result;
    }

    private static int hexDigit(byte value) {
        if (value >= '0' && value <= '9') return value - '0';
        if (value >= 'a' && value <= 'f') return value - 'a' + 10;
        if (value >= 'A' && value <= 'F') return value - 'A' + 10;
        return -1;
    }

    private static byte[] digest(byte[] data) throws IOException {
        try {
            return MessageDigest.getInstance("MD5").digest(data);
        } catch (NoSuchAlgorithmException failure) {
            throw new IOException("系统无法计算固件校验值。", failure);
        }
    }

    private byte[] command(int op, byte[] payload, int checksum, int responseLength, int timeout) throws IOException {
        long deadline = deadline(timeout);
        send(op, payload, checksum, deadline);
        for (;;) {
            int length = readFrame(deadline);
            if (length < HEADER + STATUS || frame[0] != 1 || unsigned(frame[1]) != op) continue;
            int dataLength = unsigned(frame[2]) | (unsigned(frame[3]) << 8);
            if (dataLength != length - HEADER) continue;
            int statusAt = length - STATUS;
            if (frame[statusAt] != 0) {
                throw new IOException(String.format("ESP32-S3 拒绝命令 0x%02X（错误 0x%02X）。",
                        op, unsigned(frame[statusAt + 1])));
            }
            if (dataLength != responseLength + STATUS) {
                throw new IOException(String.format("命令 0x%02X 的 ROM 响应长度无效。", op));
            }
            return Arrays.copyOfRange(frame, HEADER, statusAt);
        }
    }

    private void send(int op, byte[] data, int checksum, long deadline) throws IOException {
        byte[] raw = new byte[HEADER + data.length];
        littleEndian(raw).put((byte) 0).put((byte) op).putShort((short) data.length)
                .putInt(checksum).put(data);
        ByteArrayOutputStream encoded = new ByteArrayOutputStream(raw.length + 8);
        encoded.write(SLIP_END);
        for (byte value : raw) {
            int next = unsigned(value);
            if (next == SLIP_END || next == SLIP_ESCAPE) {
                encoded.write(SLIP_ESCAPE);
                encoded.write(next == SLIP_END ? SLIP_END_ESCAPE : SLIP_ESCAPE_ESCAPE);
            } else {
                encoded.write(next);
            }
        }
        encoded.write(SLIP_END);
        serial.write(encoded.toByteArray(), remaining(deadline));
    }

    private int readFrame(long deadline) throws IOException {
        for (;;) {
            int value = readByte(deadline);
            if (value == SLIP_END) {
                int finished = inFrame && !discarded && !escaped ? frameLength : 0;
                inFrame = true;
                frameLength = 0;
                discarded = escaped = false;
                if (finished > 0) return finished;
                continue;
            }
            if (!inFrame || discarded) continue;
            if (escaped) {
                escaped = false;
                if (value == SLIP_END_ESCAPE) value = SLIP_END;
                else if (value == SLIP_ESCAPE_ESCAPE) value = SLIP_ESCAPE;
                else {
                    discarded = true;
                    continue;
                }
            } else if (value == SLIP_ESCAPE) {
                escaped = true;
                continue;
            }
            if (frameLength == frame.length) discarded = true;
            else frame[frameLength++] = (byte) value;
        }
    }

    private int readByte(long deadline) throws IOException {
        remaining(deadline);
        while (readPosition >= readLength) {
            readLength = serial.read(received, Math.min(remaining(deadline), 200));
            readPosition = 0;
            if (readLength < 0 || readLength > received.length) throw new IOException("UART 连接已断开。");
        }
        return unsigned(received[readPosition++]);
    }

    private long deadline(int timeoutMs) {
        return Math.min(jobDeadline, System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(timeoutMs));
    }

    private static int remaining(long deadline) throws IOException {
        if (Thread.currentThread().isInterrupted()) throw new InterruptedIOException("烧录任务已中断。");
        long remaining = deadline - System.nanoTime();
        if (remaining <= 0) throw new SocketTimeoutException("等待 ESP32-S3 ROM 串口响应超时。");
        return (int) ((remaining + 999999) / 1000000);
    }

    private static void sleep(int milliseconds) throws IOException {
        try {
            Thread.sleep(milliseconds);
        } catch (InterruptedException failure) {
            Thread.currentThread().interrupt();
            throw new InterruptedIOException("烧录任务已中断。");
        }
    }

    private static ByteBuffer littleEndian(byte[] bytes) {
        return ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN);
    }

    private static byte[] words(int... values) {
        ByteBuffer result = littleEndian(new byte[4 * values.length]);
        for (int value : values) result.putInt(value);
        return result.array();
    }

    private static int unsigned(byte value) {
        return value & 0xff;
    }

    private void update(String phase, int percent) {
        if (progress != null) progress.update(phase, percent);
    }
}
