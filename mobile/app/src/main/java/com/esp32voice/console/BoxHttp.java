package com.esp32voice.console;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.Proxy;
import java.net.SocketTimeoutException;
import java.net.URI;
import java.net.URISyntaxException;
import java.net.URL;
import java.nio.charset.StandardCharsets;

final class BoxHttp {
    private static final int RESPONSE_LIMIT = 32768;

    record Result(int status, String body) {}

    private BoxHttp() {}

    static String normalizeAddress(String value) {
        if (value == null || value.length() > 80) return "";
        String address = value.trim();
        if (!address.contains("://")) address = "http://" + address;
        try {
            URI uri = new URI(address);
            String host = uri.getHost();
            String path = uri.getRawPath();
            int port = uri.getPort();
            if (!"http".equalsIgnoreCase(uri.getScheme()) || !isLocalIpv4(host)
                    || uri.getRawUserInfo() != null || uri.getRawQuery() != null
                    || uri.getRawFragment() != null || (!path.isEmpty() && !path.equals("/"))
                    || port == 0 || port > 65535) {
                return "";
            }
            return "http://" + host + (port < 0 || port == 80 ? "" : ":" + port);
        } catch (URISyntaxException error) {
            return "";
        }
    }

    private static boolean isLocalIpv4(String host) {
        if (host == null || !host.matches("(?:0|[1-9][0-9]{0,2})(?:\\.(?:0|[1-9][0-9]{0,2})){3}")) {
            return false;
        }
        String[] parts = host.split("\\.");
        int[] octets = new int[4];
        for (int i = 0; i < octets.length; ++i) {
            octets[i] = Integer.parseInt(parts[i]);
            if (octets[i] > 255) return false;
        }
        int first = octets[0];
        int second = octets[1];
        return first == 10 || (first == 172 && second >= 16 && second <= 31)
                || (first == 192 && second == 168) || (first == 169 && second == 254)
                || (first == 100 && second >= 64 && second <= 127);
    }

    static Result send(String address, String method, byte[] body) {
        HttpURLConnection connection = null;
        try {
            String route = body == null ? "/api/state" : "/api/control";
            connection = (HttpURLConnection) new URL(address + route).openConnection(Proxy.NO_PROXY);
            connection.setInstanceFollowRedirects(false);
            connection.setConnectTimeout(1200);
            connection.setReadTimeout(1700);
            connection.setUseCaches(false);
            connection.setRequestMethod(method);
            connection.setRequestProperty("Accept", "application/json");
            if (body != null) {
                connection.setDoOutput(true);
                connection.setRequestProperty("Content-Type", "application/json");
                connection.setFixedLengthStreamingMode(body.length);
                try (OutputStream output = connection.getOutputStream()) {
                    output.write(body);
                }
            }
            int status = connection.getResponseCode();
            if (status < 200 || status == 204 || status == 205 || (status >= 300 && status < 400)
                    || status > 599) {
                return error(502, "请检查地址是否指向 ESP32 变声盒。");
            }
            try (InputStream input = status >= 400 ? connection.getErrorStream() : connection.getInputStream()) {
                if (input == null) return error(status, "设备没有返回状态。");
                ByteArrayOutputStream buffer = new ByteArrayOutputStream();
                byte[] chunk = new byte[2048];
                int count;
                while ((count = input.read(chunk)) != -1) {
                    if (buffer.size() + count > RESPONSE_LIMIT) return error(502, "设备响应过大。");
                    buffer.write(chunk, 0, count);
                }
                return new Result(status, new String(buffer.toByteArray(), StandardCharsets.UTF_8));
            }
        } catch (SocketTimeoutException error) {
            return error(504, "盒子响应超时，请确认手机与盒子接入同一局域网。");
        } catch (IOException error) {
            return error(502, "无法连接盒子，请检查局域网连接和设备 IP。");
        } finally {
            if (connection != null) connection.disconnect();
        }
    }

    static Result error(int status, String message) {
        return new Result(status, "{\"error\":\"" + message + "\"}");
    }
}
