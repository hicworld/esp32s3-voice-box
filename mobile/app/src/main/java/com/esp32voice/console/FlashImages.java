package com.esp32voice.console;

import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Arrays;
import java.util.Locale;

/** Validates an application-only update before any UART operation. */
final class FlashImages {
    static final int FACTORY_OFFSET = 0x10000;
    static final int FACTORY_SIZE = 0x100000;
    static final int FLASH_SECTOR = 0x1000;
    private static final int HEADER_BYTES = 24;
    private static final int SEGMENT_HEADER_BYTES = 8;
    private static final int DESCRIPTION_BYTES = 256;
    private static final int PROJECT_NAME_OFFSET = 48;
    private static final int SHA_BYTES = 32;
    private static final byte[] PROJECT_NAME = "esp32s3_usb_voice_diy".getBytes(StandardCharsets.US_ASCII);

    final int[] offsets;
    final byte[][] images;
    final String label;

    private FlashImages(byte[] image, String name) {
        offsets = new int[] {FACTORY_OFFSET};
        images = new byte[][] {image};
        label = name;
    }

    /** The caller owns the stream and must match the target partition table before writing. */
    static FlashImages read(InputStream source, String name) throws IOException {
        String label = validateName(name);
        if (source == null) throw new IOException("无法读取所选固件文件。");
        byte[] image = readBounded(source);
        validateImage(image);
        return new FlashImages(image, label);
    }

    private static String validateName(String name) throws IOException {
        if (name == null || name.length() > 180 || !name.toLowerCase(Locale.ROOT).endsWith(".bin")
                || name.length() == 4 || name.indexOf('/') >= 0 || name.indexOf('\\') >= 0) {
            throw new IOException("请选择本项目单独的应用固件 .bin 文件。");
        }
        for (int i = 0; i < name.length(); i++) {
            char character = name.charAt(i);
            if (Character.isISOControl(character) || Character.getType(character) == Character.FORMAT) {
                throw new IOException("固件文件名含无效字符。");
            }
        }
        return name;
    }

    private static byte[] readBounded(InputStream source) throws IOException {
        byte[] bytes = new byte[FACTORY_SIZE];
        int length = 0;
        while (length < bytes.length) {
            int count = source.read(bytes, length, bytes.length - length);
            if (count < 0) break;
            if (count == 0) {
                int next = source.read();
                if (next < 0) break;
                bytes[length++] = (byte) next;
            } else {
                length += count;
            }
        }
        if (length == bytes.length && source.read() >= 0) {
            throw new IOException("固件超过变声盒的 1 MiB 应用分区。");
        }
        return length == bytes.length ? bytes : Arrays.copyOf(bytes, length);
    }

    private static void validateImage(byte[] image) throws IOException {
        if (image.length < HEADER_BYTES + SEGMENT_HEADER_BYTES + DESCRIPTION_BYTES + 1 + SHA_BYTES) {
            throw new IOException("固件文件不完整，请重新复制。");
        }
        int paddedLength = (image.length + FLASH_SECTOR - 1) & -FLASH_SECTOR;
        if (paddedLength > FACTORY_SIZE) throw new IOException("固件擦写范围超出应用分区。");
        int segments = image[1] & 0xff;
        if ((image[0] & 0xff) != 0xe9 || image[12] != 9 || image[13] != 0
                || segments < 1 || segments > 16) {
            throw new IOException("所选文件不是有效的 ESP32-S3 固件镜像。");
        }
        if (image[23] != 1) throw new IOException("固件缺少 SHA-256 校验，请重新编译应用镜像。");

        int hashedLength = image.length - SHA_BYTES;
        int cursor = HEADER_BYTES;
        int checksum = 0xef;
        for (int segment = 0; segment < segments; segment++) {
            if (cursor > hashedLength - SEGMENT_HEADER_BYTES) throw new IOException("固件段头不完整。");
            long address = unsignedInt(image, cursor);
            long size = unsignedInt(image, cursor + 4);
            cursor += SEGMENT_HEADER_BYTES;
            if ((size & 3) != 0 || size > hashedLength - cursor || address + size > 0x100000000L) {
                throw new IOException("固件段长度或地址无效。");
            }
            int end = cursor + (int) size;
            if (segment == 0) validateDescription(image, cursor, address, size);
            while (cursor < end) checksum ^= image[cursor++] & 0xff;
        }

        // The checksum is the final byte of a 16-byte block, followed by the digest.
        int checksumOffset = cursor | 15;
        if (checksumOffset + 1 != hashedLength) {
            throw new IOException("固件长度与镜像声明不符，请选择原始应用 .bin 文件。");
        }
        for (int i = cursor; i < checksumOffset; i++) {
            if (image[i] != 0) throw new IOException("固件的校验填充无效。");
        }
        if (checksum != (image[checksumOffset] & 0xff)) throw new IOException("固件段校验失败，请重新复制。");
        try {
            MessageDigest sha256 = MessageDigest.getInstance("SHA-256");
            sha256.update(image, 0, hashedLength);
            if (!MessageDigest.isEqual(sha256.digest(), Arrays.copyOfRange(image, hashedLength, image.length))) {
                throw new IOException("固件 SHA-256 校验失败，请重新复制。");
            }
        } catch (NoSuchAlgorithmException error) {
            throw new IOException("无法执行固件 SHA-256 校验。", error);
        }
    }

    private static void validateDescription(byte[] image, int offset, long address, long size) throws IOException {
        if (size < DESCRIPTION_BYTES || address < 0x3c000000L || address + size > 0x3e000000L
                || unsignedInt(image, offset) != 0xabcd5432L) {
            throw new IOException("请选择变声盒的应用 .bin 文件，整片镜像和引导程序无法用于此更新。");
        }
        int start = offset + PROJECT_NAME_OFFSET;
        for (int i = 0; i < PROJECT_NAME.length; i++) {
            if (image[start + i] != PROJECT_NAME[i]) throw new IOException("此固件不属于 ESP32 变声盒项目。");
        }
        if (image[start + PROJECT_NAME.length] != 0) throw new IOException("此固件不属于 ESP32 变声盒项目。");
    }

    private static long unsignedInt(byte[] image, int offset) {
        return (image[offset] & 0xffL) | (image[offset + 1] & 0xffL) << 8
                | (image[offset + 2] & 0xffL) << 16 | (image[offset + 3] & 0xffL) << 24;
    }
}
