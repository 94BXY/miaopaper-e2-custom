package com.zxg.miaopaperflash;

import android.annotation.SuppressLint;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothGatt;
import android.bluetooth.BluetoothGattCallback;
import android.bluetooth.BluetoothGattCharacteristic;
import android.bluetooth.BluetoothGattDescriptor;
import android.bluetooth.BluetoothGattService;
import android.bluetooth.BluetoothProfile;
import android.bluetooth.BluetoothStatusCodes;
import android.content.Context;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;

import java.io.IOException;
import java.io.InterruptedIOException;
import java.util.ArrayDeque;
import java.util.Arrays;
import java.util.Calendar;
import java.util.Locale;
import java.util.TimeZone;
import java.util.UUID;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.BooleanSupplier;

/**
 * 阅读器固件 BLE 内容传输客户端（电子书 0x10..0x12 / 锁屏图 0x30..0x32 / 对时 0xDD）。
 *
 * <p>严格对齐 firmware/e2_e2s_mp 的 Miaopaper 兼容 GATT 服务（0x221F/0x331F 与 0x1F10/0x1F1F），
 * 仅在需要操作时短连接并在完成后释放链路，避免长期占用蓝牙。
 */
@SuppressLint("MissingPermission")
final class ReaderTransfer {
    private static final String TAG = "XFER";
    private static final Handler MAIN_HANDLER = new Handler(Looper.getMainLooper());

    private static final UUID SVC_MAIN = UUID.fromString("0000221f-0000-1000-8000-00805f9b34fb");
    private static final UUID CHR_MAIN = UUID.fromString("0000331f-0000-1000-8000-00805f9b34fb");
    private static final UUID SVC_RXTX = UUID.fromString("00001f10-0000-1000-8000-00805f9b34fb");
    private static final UUID CHR_RXTX = UUID.fromString("00001f1f-0000-1000-8000-00805f9b34fb");
    private static final UUID CCCD = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb");

    static final int LOCK_IMAGE_BYTES = 4000;
    static final int ENC_ASCII = 0;
    static final int ENC_GB2312 = 1;

    private static final int OP_BOOK_BEGIN = 0x10;
    private static final int OP_BOOK_DATA = 0x11;
    private static final int OP_BOOK_END = 0x12;
    private static final int OP_CATALOG_COMPACT = 0x1A;
    private static final int OP_LOCK_BEGIN = 0x30;
    private static final int OP_LOCK_DATA = 0x31;
    private static final int OP_LOCK_END = 0x32;
    private static final int OP_OTA_INFO = 0x50;
    private static final int OP_PROBE_STOCK_INFO = 0x60;
    private static final int OP_PROBE_STOCK_READ = 0x61;
    private static final int OP_PROBE_BK_DIR = 0x62;
    private static final int OP_PROBE_STOCK_BURST = 0x63;
    private static final int OP_SD_FILE_BEGIN = 0x65;
    private static final int OP_SD_FILE_DATA  = 0x66;
    private static final int OP_SD_FILE_END   = 0x67;
    private static final int OP_FONT_BEGIN = 0x16;
    private static final int OP_FONT_DATA  = 0x17;
    private static final int OP_FONT_END   = 0x18;
    private static final int OP_WIFI_CTRL  = 0x6D;

    public static final int DIR_MUSIC       = 0;
    public static final int DIR_VOCAB       = 1;
    public static final int DIR_VOCAB_AUDIO = 2;
    public static final int DIR_TTS         = 3;
    private static final int OP_SET_TIME = 0xDD;

    private static final int ST_OK = 0x00;
    private static final int ST_SLOTS_FULL = 0x01;
    private static final int ST_NO_SPACE = 0x02;
    private static final int ST_BAD_PARAM = 0xFD;
    private static final int ST_BUSY = 0xFE;
    private static final int ST_FAIL = 0xFF;

    private static final long IO_TIMEOUT_MS = 5_000;
    private static final long CONNECT_TIMEOUT_MS = 10_000;
    private static final long FALLBACK_TIMEOUT_MS = 16_000;
    private static final long WINDOW_TIMEOUT_MS = 4_000;
    private static final long RECONNECT_COOLDOWN_MS = 500;

    private static volatile long lastCloseMs = 0L;

    interface Listener {
        void onStage(String title, String detail, Float progress);
    }

    /** 上传电子书到阅读器（自动对时、清理残槽、窗口流控传输）。 */
    static void uploadBook(Context context, BluetoothDevice device,
                           byte[] titleBytes, byte[] bookData, int enc,
                           Listener listener) throws IOException {
        if (titleBytes == null || titleBytes.length < 2 || titleBytes.length > 19) {
            throw new IOException("书名长度无效");
        }
        if (bookData == null || bookData.length < 16 || bookData.length > 7 * 1024 * 1024) {
            throw new IOException("电子书体积超出支持范围");
        }
        AppLog.i(TAG, "开始传书 addr=" + AppLog.maskAddress(device.getAddress())
                + " titleLen=" + titleBytes.length + " bytes=" + bookData.length + " enc=" + enc);

        listener.onStage("连接阅读器…", "", null);
        Session s = openSession(context, device);
        try {
            checkUnlockedBestEffort(s);
            syncTimeBestEffort(s);
            compactCatalogBestEffort(s);

            listener.onStage("准备传输…", "", 0f);
            byte[] beginPkt = new byte[6 + titleBytes.length];
            beginPkt[0] = (byte) OP_BOOK_BEGIN;
            beginPkt[1] = (byte) titleBytes.length;
            System.arraycopy(titleBytes, 0, beginPkt, 2, titleBytes.length);
            int total = bookData.length;
            beginPkt[2 + titleBytes.length] = (byte) ((total >>> 16) & 0xFF);
            beginPkt[3 + titleBytes.length] = (byte) ((total >>> 8) & 0xFF);
            beginPkt[4 + titleBytes.length] = (byte) (total & 0xFF);
            beginPkt[5 + titleBytes.length] = (byte) (enc == ENC_GB2312 ? ENC_GB2312 : ENC_ASCII);

            s.clearNotifications();
            s.writeMain(beginPkt, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
            byte[] ack = s.awaitNotify(OP_BOOK_BEGIN, 6_000);
            if (ack == null || ack.length < 2) {
                AppLog.w(TAG, "OP_BOOK_BEGIN 无响应");
                throw new IOException("设备无响应");
            }
            int st = ack[1] & 0xFF;
            if (st != ST_OK) {
                AppLog.w(TAG, "OP_BOOK_BEGIN 被拒 st=0x" + String.format(Locale.US, "%02X", st));
                throw new IOException(bookStatusError(st));
            }
            AppLog.i(TAG, "OP_BOOK_BEGIN 已允许，开始流式传输");

            streamBookData(s, bookData, listener);

            listener.onStage("保存书籍…", "", 1f);
            s.clearNotifications();
            s.writeMain(new byte[]{(byte) OP_BOOK_END}, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
            byte[] endAck = s.awaitNotify(OP_BOOK_END, 12_000);
            if (endAck == null || endAck.length < 6) {
                AppLog.w(TAG, "OP_BOOK_END 等待确认超时");
                throw new IOException("等待保存确认超时");
            }
            int endSt = endAck[1] & 0xFF;
            int written = ((endAck[3] & 0xFF) << 16)
                    | ((endAck[4] & 0xFF) << 8)
                    | (endAck[5] & 0xFF);
            AppLog.i(TAG, "OP_BOOK_END st=0x" + String.format(Locale.US, "%02X", endSt)
                    + " written=" + written + "/" + total);
            if (endSt != ST_OK || written != total) {
                throw new IOException("校验失败（已收 " + written + " / " + total + " B）");
            }
        } finally {
            s.close();
        }
    }

    /** 上传 4000 字节锁屏图片到阅读器（逐包确认，零丢包）；slot 0..9 指定壁纸槽。 */
    static void uploadLockImage(Context context, BluetoothDevice device,
                                byte[] lockData, Listener listener) throws IOException {
        uploadLockImage(context, device, lockData, listener, 0);
    }

    static void uploadLockImage(Context context, BluetoothDevice device,
                                byte[] lockData, Listener listener, int slot) throws IOException {
        if (lockData == null || lockData.length != LOCK_IMAGE_BYTES) {
            throw new IOException("锁屏图大小必须为 4000 B");
        }
        if (slot < 0 || slot > 9) slot = 0;
        AppLog.i(TAG, "开始传锁屏图 addr=" + AppLog.maskAddress(device.getAddress())
                + " bytes=" + lockData.length + " slot=" + (slot + 1));
        long startMs = SystemClock.elapsedRealtime();

        listener.onStage("连接阅读器…", "", null);
        Session s = openSession(context, device);
        try {
            checkUnlockedBestEffort(s);
            syncTimeBestEffort(s);

            listener.onStage("传输锁屏图…", "0 / 4000 B", 0f);
            s.clearNotifications();
            byte[] begin = new byte[]{
                    (byte) OP_LOCK_BEGIN,
                    0x00,
                    (byte) ((LOCK_IMAGE_BYTES >>> 8) & 0xFF),
                    (byte) (LOCK_IMAGE_BYTES & 0xFF),
                    (byte) slot,
            };
            s.writeMain(begin, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
            byte[] bAck = s.awaitNotify(OP_LOCK_BEGIN, 5_000);
            if (bAck == null || bAck.length < 2) {
                AppLog.w(TAG, "OP_LOCK_BEGIN 无响应");
                throw new IOException("设备无响应");
            }
            int st = bAck[1] & 0xFF;
            if (st != ST_OK) {
                AppLog.w(TAG, "OP_LOCK_BEGIN 被拒 st=0x" + String.format(Locale.US, "%02X", st));
                throw new IOException(lockStatusError(st));
            }

            // 头部 3 B（0x31 + off u16 BE），按 MTU 安全切分，逐包确认。
            int chunkMax = Math.max(16, Math.min(200, s.mtu - 6));
            AppLog.i(TAG, "OP_LOCK_BEGIN 已允许 chunkMax=" + chunkMax + " mtu=" + s.mtu);
            int off = 0;
            while (off < LOCK_IMAGE_BYTES) {
                if (Thread.currentThread().isInterrupted()) {
                    throw new InterruptedIOException("已取消");
                }
                int take = Math.min(chunkMax, LOCK_IMAGE_BYTES - off);
                byte[] pkt = new byte[3 + take];
                pkt[0] = (byte) OP_LOCK_DATA;
                pkt[1] = (byte) ((off >>> 8) & 0xFF);
                pkt[2] = (byte) (off & 0xFF);
                System.arraycopy(lockData, off, pkt, 3, take);

                s.clearNotifications();
                s.writeMain(pkt, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
                byte[] dAck = s.awaitNotify(OP_LOCK_DATA, 5_000);
                if (dAck == null || dAck.length < 2 || (dAck[1] & 0xFF) != ST_OK) {
                    int dst = (dAck != null && dAck.length >= 2) ? (dAck[1] & 0xFF) : ST_FAIL;
                    AppLog.w(TAG, "OP_LOCK_DATA 失败 off=" + off + " st=0x" + String.format(Locale.US, "%02X", dst));
                    throw new IOException("写入锁屏图失败：" + lockStatusError(dst));
                }
                off += take;
                listener.onStage(
                        "传输锁屏图…",
                        off + " / " + LOCK_IMAGE_BYTES + " B",
                        (float) off / LOCK_IMAGE_BYTES
                );
            }

            listener.onStage("应用锁屏图…", "", 1f);
            s.clearNotifications();
            s.writeMain(new byte[]{(byte) OP_LOCK_END}, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
            byte[] eAck = s.awaitNotify(OP_LOCK_END, 6_000);
            if (eAck == null || eAck.length < 2 || (eAck[1] & 0xFF) != ST_OK) {
                int est = (eAck != null && eAck.length >= 2) ? (eAck[1] & 0xFF) : ST_FAIL;
                AppLog.w(TAG, "OP_LOCK_END 失败 st=0x" + String.format(Locale.US, "%02X", est));
                throw new IOException("保存锁屏图失败：" + lockStatusError(est));
            }
            AppLog.i(TAG, String.format(Locale.US, "锁屏图应用成功 耗时=%.2f s",
                    (SystemClock.elapsedRealtime() - startMs) / 1000f));
        } finally {
            s.close();
        }
    }

    static final class StockProbeResult {
        final String bkFiles;
        final String projectName;
        final long stockAddress;
        final long stockSize;
        final byte[] stockFirmware;

        StockProbeResult(String bkFiles, String projectName, long stockAddress,
                         long stockSize, byte[] stockFirmware) {
            this.bkFiles = bkFiles;
            this.projectName = projectName;
            this.stockAddress = stockAddress;
            this.stockSize = stockSize;
            this.stockFirmware = stockFirmware;
        }
    }

    /** 只读探测 /sdcard/bk 目录与原厂槽信息（不下载整包固件，约 1 秒）。 */
    static StockProbeResult probeStockSummary(Context context, BluetoothDevice device,
                                          Listener listener) throws IOException {
        return probeStockInternal(context, device, false, listener);
    }

    /** 只读导出原厂槽固件（含 /sdcard/bk 目录），用于提取 ES8311/I2S 音频引脚。 */
    static StockProbeResult dumpStockFirmware(Context context, BluetoothDevice device,
                                            Listener listener) throws IOException {
        return probeStockInternal(context, device, true, listener);
    }

    private static StockProbeResult probeStockInternal(Context context, BluetoothDevice device,
                                                       boolean downloadBin,
                                                       Listener listener) throws IOException {
        listener.onStage("连接阅读器…", "", null);
        Session s = openSession(context, device);
        try {
            listener.onStage("读取 /sdcard/bk 词库目录…", "", null);
            s.clearNotifications();
            s.writeMain(new byte[]{(byte) OP_PROBE_BK_DIR}, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
            byte[] bkAck = s.awaitNotify(OP_PROBE_BK_DIR, 5_000);
            String bkList = "(读取失败或无 /sdcard/bk)";
            if (bkAck != null && bkAck.length >= 2 && (bkAck[1] & 0xFF) == ST_OK) {
                bkList = new String(bkAck, 2, bkAck.length - 2, java.nio.charset.StandardCharsets.UTF_8).trim();
                if (bkList.isEmpty()) bkList = "(目录为空)";
            }

            listener.onStage("读取原厂槽信息…", "", null);
            s.clearNotifications();
            s.writeMain(new byte[]{(byte) OP_PROBE_STOCK_INFO}, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
            byte[] infoAck = s.awaitNotify(OP_PROBE_STOCK_INFO, 5_000);
            if (infoAck == null || infoAck.length < 26 || (infoAck[1] & 0xFF) != ST_OK) {
                throw new IOException("原厂槽信息读取失败（请确认已刷入 1.4.0+ 固件）");
            }
            long addr = ((infoAck[2] & 0xFFL) << 24) | ((infoAck[3] & 0xFFL) << 16)
                    | ((infoAck[4] & 0xFFL) << 8) | (infoAck[5] & 0xFFL);
            long size = ((infoAck[6] & 0xFFL) << 24) | ((infoAck[7] & 0xFFL) << 16)
                    | ((infoAck[8] & 0xFFL) << 8) | (infoAck[9] & 0xFFL);
            int pEnd = 10;
            while (pEnd < 26 && infoAck[pEnd] != 0) pEnd++;
            String proj = new String(infoAck, 10, pEnd - 10, java.nio.charset.StandardCharsets.US_ASCII);

            byte[] bin = null;
            if (downloadBin) {
                if (size <= 0 || size > 0x200000L) {
                    throw new IOException("原厂槽大小异常: " + size);
                }
                int total = (int) size;
                bin = new byte[total];
                int burstSize = 8192;
                int off = 0;
                long startMs = SystemClock.elapsedRealtime();
                while (off < total) {
                    if (Thread.currentThread().isInterrupted()) {
                        throw new InterruptedIOException("已取消");
                    }
                    int want = Math.min(burstSize, total - off);
                    byte[] pkt = new byte[]{
                            (byte) OP_PROBE_STOCK_BURST,
                            (byte) ((off >>> 24) & 0xFF),
                            (byte) ((off >>> 16) & 0xFF),
                            (byte) ((off >>> 8) & 0xFF),
                            (byte) (off & 0xFF),
                            (byte) ((want >>> 8) & 0xFF),
                            (byte) (want & 0xFF)
                    };
                    s.clearNotifications();
                    s.writeMain(pkt, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
                    int got = 0;
                    while (true) {
                        byte[] ntf = s.awaitNotify(OP_PROBE_STOCK_BURST, 8_000);
                        if (ntf == null || ntf.length < 2) {
                            throw new IOException("高速读取超时 off=" + (off + got));
                        }
                        if (ntf.length == 2 && (ntf[1] & 0xFF) != ST_OK) {
                            throw new IOException("设备拒绝突发读取 st=0x" + Integer.toHexString(ntf[1] & 0xFF));
                        }
                        int rel = ((ntf[1] & 0xFF) << 8) | (ntf[2] & 0xFF);
                        if (rel == 0xFFFF) {
                            break;
                        }
                        int dlen = ntf.length - 3;
                        if (rel + dlen <= want && off + rel + dlen <= total) {
                            System.arraycopy(ntf, 3, bin, off + rel, dlen);
                            got += dlen;
                        }
                    }
                    if (got != want) {
                        AppLog.w(TAG, "burst 缺包 off=" + off + " got=" + got + "/" + want + " 重试本段");
                        continue;
                    }
                    off += want;
                    float secs = Math.max(0.1f, (SystemClock.elapsedRealtime() - startMs) / 1000f);
                    float kbps = (off / 1024f) / secs;
                    listener.onStage(
                            "高速导出原厂固件…",
                            String.format(Locale.US, "%d / %d KB (%.1f KB/s)", off / 1024, total / 1024, kbps),
                            (float) off / total
                    );
                }
            }
            return new StockProbeResult(bkList, proj, addr, size, bin);
        } finally {
            s.close();
        }
    }

    /** 上传自定义音频（/sdcard/music/）或词书（/sdcard/vocab/）文件到 E2 SD 卡（BLE 0x65..0x67）。 */
    public static void uploadCustomFile(
            Context context,
            BluetoothDevice device,
            int dirId,
            String fileName,
            byte[] data,
            String stageTitle,
            Listener listener
    ) throws IOException {
        if (data == null || data.length == 0) {
            throw new IOException("文件内容为空");
        }
        // 截断超长中文文件名时必须保留后缀（.ima / .wav / .txt / .csv）且不截断 UTF-8 字符
        int dot = fileName.lastIndexOf('.');
        String ext = (dot > 0 && fileName.length() - dot <= 6) ? fileName.substring(dot) : "";
        String base = (dot > 0 && fileName.length() - dot <= 6) ? fileName.substring(0, dot) : fileName;
        byte[] extBytes = ext.getBytes(java.nio.charset.StandardCharsets.UTF_8);
        int maxBaseBytes = Math.max(4, 48 - extBytes.length);
        StringBuilder safeBase = new StringBuilder();
        int used = 0;
        for (int i = 0; i < base.length(); i++) {
            String ch = base.substring(i, i + 1);
            int cb = ch.getBytes(java.nio.charset.StandardCharsets.UTF_8).length;
            if (used + cb > maxBaseBytes) break;
            safeBase.append(ch);
            used += cb;
        }
        if (safeBase.length() == 0) safeBase.append("file");
        String safeFileName = safeBase.toString() + ext;
        byte[] nameBytes = safeFileName.getBytes(java.nio.charset.StandardCharsets.UTF_8);
        Session s = openSession(context, device);
        try {
            listener.onStage("建立连接", "准备写入 " + fileName, 0f);
            byte[] begin = new byte[6 + nameBytes.length];
            begin[0] = (byte) OP_SD_FILE_BEGIN;
            begin[1] = (byte) (dirId & 0xFF);
            begin[2] = (byte) ((data.length >>> 24) & 0xFF);
            begin[3] = (byte) ((data.length >>> 16) & 0xFF);
            begin[4] = (byte) ((data.length >>> 8) & 0xFF);
            begin[5] = (byte) (data.length & 0xFF);
            System.arraycopy(nameBytes, 0, begin, 6, nameBytes.length);

            s.clearNotifications();
            s.writeMain(begin, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
            byte[] ack = s.awaitNotify(OP_SD_FILE_BEGIN, 5_000);
            if (ack == null || ack.length < 2 || (ack[1] & 0xFF) != ST_OK) {
                throw new IOException("设备拒绝接收文件（请确认已刷入 v1.5.1+ 固件）");
            }

            int total = data.length;
            int chunkMax = Math.max(16, Math.min(241, s.mtu - 6));
            int windowBytes = 8192;
            int sent = 0;
            int acked = 0;
            int seq = 0;
            long startMs = SystemClock.elapsedRealtime();
            long lastUiMs = 0L;

            while (sent < total) {
                if (Thread.currentThread().isInterrupted()) {
                    throw new InterruptedIOException("已取消");
                }
                // 先异步排干已到达的流控 ACK，避免窗口满时白等一轮往返
                while (true) {
                    byte[] a = s.pollNotify(OP_SD_FILE_DATA);
                    if (a == null) break;
                    if (a.length >= 6 && (a[1] & 0xFF) == ST_OK) {
                        int w = ((a[2] & 0xFF) << 24) | ((a[3] & 0xFF) << 16) |
                                ((a[4] & 0xFF) << 8) | (a[5] & 0xFF);
                        if (w > acked) acked = w;
                    }
                }
                while (sent - acked >= windowBytes) {
                    byte[] a = s.awaitNotify(OP_SD_FILE_DATA, 8_000);
                    if (a == null || a.length < 6 || (a[1] & 0xFF) != ST_OK) {
                        throw new IOException("传输流控超时 written=" + acked + "/" + total);
                    }
                    int w = ((a[2] & 0xFF) << 24) | ((a[3] & 0xFF) << 16) |
                            ((a[4] & 0xFF) << 8) | (a[5] & 0xFF);
                    if (w > acked) acked = w;
                }
                int take = Math.min(chunkMax, total - sent);
                byte[] pkt = new byte[3 + take];
                pkt[0] = (byte) OP_SD_FILE_DATA;
                pkt[1] = (byte) ((seq >>> 8) & 0xFF);
                pkt[2] = (byte) (seq & 0xFF);
                System.arraycopy(data, sent, pkt, 3, take);
                s.writeMain(pkt, BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE);
                sent += take;
                seq++;

                long now = SystemClock.elapsedRealtime();
                if (now - lastUiMs >= 150L || sent == total) {
                    lastUiMs = now;
                    float secs = Math.max(0.1f, (now - startMs) / 1000f);
                    float kbps = (sent / 1024f) / secs;
                    listener.onStage(
                            stageTitle,
                            String.format(Locale.US, "%d / %d KB (%.1f KB/s)", sent / 1024, (total + 1023) / 1024, kbps),
                            (float) sent / total
                    );
                }
            }

            while (acked < total) {
                byte[] a = s.awaitNotify(OP_SD_FILE_DATA, 8_000);
                if (a == null || a.length < 6 || (a[1] & 0xFF) != ST_OK) {
                    break;
                }
                acked = ((a[2] & 0xFF) << 24) | ((a[3] & 0xFF) << 16) |
                        ((a[4] & 0xFF) << 8) | (a[5] & 0xFF);
            }

            listener.onStage("正在校验并保存…", fileName, 1f);
            s.clearNotifications();
            s.writeMain(new byte[]{(byte) OP_SD_FILE_END}, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
            byte[] endAck = s.awaitNotify(OP_SD_FILE_END, 8_000);
            if (endAck == null || endAck.length < 2 || (endAck[1] & 0xFF) != ST_OK) {
                throw new IOException("保存文件失败");
            }
        } finally {
            s.close();
        }
    }

    private static void streamBookData(Session s, byte[] data, Listener listener) throws IOException {
        int total = data.length;
        int chunkMax = Math.max(16, Math.min(243, s.mtu - 4));
        // 固件收包队列深 64 并配 4 KiB SD 写缓冲：将窗口放宽到 8 KiB，充分发挥 DLE/2M PHY 吞吐。
        int windowBytes = Math.min(8192, Math.max(chunkMax * 8, chunkMax * 32));
        AppLog.i(TAG, "传书流控参数 mtu=" + s.mtu + " chunkMax=" + chunkMax + " windowBytes=" + windowBytes);

        int sent = 0;
        int acked = 0;
        long startMs = SystemClock.elapsedRealtime();
        long lastUiMs = 0L;

        while (sent < total) {
            if (Thread.currentThread().isInterrupted()) {
                throw new InterruptedIOException("已取消");
            }
            acked = drainBookWatermarks(s, acked, sent, chunkMax);

            if ((sent - acked) >= windowBytes) {
                byte[] ntf = s.awaitNotify(OP_BOOK_DATA, WINDOW_TIMEOUT_MS);
                if (ntf == null) {
                    AppLog.w(TAG, "传书水位超时 sent=" + sent + " acked=" + acked);
                    throw new IOException("传输超时，设备未确认进度");
                }
                int w = parseU24Watermark(ntf);
                if (w == 0 && sent > chunkMax) {
                    AppLog.w(TAG, "设备主动中止接收书籍 sent=" + sent + " acked=" + acked);
                    throw new IOException("设备中止了接收，请重试");
                }
                if (w > acked) {
                    acked = w;
                }
                continue;
            }

            int take = Math.min(chunkMax, total - sent);
            byte[] pkt = new byte[1 + take];
            pkt[0] = (byte) OP_BOOK_DATA;
            System.arraycopy(data, sent, pkt, 1, take);
            s.writeMain(pkt, BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE);
            sent += take;

            long now = SystemClock.elapsedRealtime();
            if (now - lastUiMs >= 150L || sent == total) {
                lastUiMs = now;
                float secs = Math.max(0.1f, (now - startMs) / 1000f);
                float kbps = (Math.max(acked, sent / 2) / 1024f) / secs;
                String detail = String.format("%d / %d KB (%.1f KB/s)",
                        sent / 1024, (total + 1023) / 1024, kbps);
                listener.onStage("传输电子书", detail, (float) sent / total);
            }
        }

        // 等待末尾几包被固件写入完成（最多 1.5 s），最终以 0x12 返回为准。
        long drainEnd = SystemClock.elapsedRealtime() + 1_500;
        while (acked < total) {
            long rem = drainEnd - SystemClock.elapsedRealtime();
            if (rem <= 0) break;
            byte[] ntf = s.awaitNotify(OP_BOOK_DATA, Math.min(rem, 250L));
            if (ntf == null) continue;
            int w = parseU24Watermark(ntf);
            if (w == 0) {
                throw new IOException("设备中止了接收，请重试");
            }
            if (w > acked) {
                acked = w;
            }
        }
        long elapsedMs = Math.max(100L, SystemClock.elapsedRealtime() - startMs);
        float avgKbps = (total / 1024f) / (elapsedMs / 1000f);
        AppLog.i(TAG, String.format(Locale.US, "传书流发送结束 total=%d B acked=%d 耗时=%.2f s 均速=%.1f KB/s",
                total, acked, elapsedMs / 1000f, avgKbps));
    }

    private static int drainBookWatermarks(Session s, int curAcked, int sent, int chunkMax) throws IOException {
        int acked = curAcked;
        while (true) {
            byte[] ntf = s.pollNotify(OP_BOOK_DATA);
            if (ntf == null) return acked;
            int w = parseU24Watermark(ntf);
            if (w == 0 && sent > chunkMax) {
                throw new IOException("设备中止了接收，请重试");
            }
            if (w > acked) {
                acked = w;
            }
        }
    }

    private static int parseU24Watermark(byte[] ntf) {
        if (ntf == null || ntf.length < 4) return 0;
        return ((ntf[1] & 0xFF) << 16) | ((ntf[2] & 0xFF) << 8) | (ntf[3] & 0xFF);
    }

    /** 探测新固件锁屏状态（老固件无 0x50 响应时静默跳过）。 */
    private static void checkUnlockedBestEffort(Session s) throws IOException {
        try {
            s.clearNotifications();
            s.writeMain(new byte[]{(byte) OP_OTA_INFO}, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
            byte[] rsp = s.awaitNotify(OP_OTA_INFO, 800);
            if (rsp != null && rsp.length >= 9 && (rsp[1] & 0xFF) == ST_OK) {
                boolean locked = ((rsp[8] & 0xFF) & (1 << 3)) != 0;
                AppLog.i(TAG, "锁屏预检 0x50 locked=" + locked);
                if (locked) {
                    throw new IOException("阅读器已锁屏，请先解锁");
                }
            } else {
                AppLog.i(TAG, "锁屏预检 0x50 无响应或不支持，继续传输");
            }
        } catch (IOException e) {
            if (e.getMessage() != null && e.getMessage().contains("锁屏")) {
                throw e;
            }
            // 旧版固件可能未实现 0x50，忽略继续
        }
    }

    /** 连接时顺手向 0x1F1F 写入本地时间 0xDD，无应答且失败不影响传输。 */
    private static void syncTimeBestEffort(Session s) {
        if (s.rxtxChr == null) return;
        try {
            long nowMs = System.currentTimeMillis();
            int offsetSec = TimeZone.getDefault().getOffset(nowMs) / 1000;
            long localUnix = (nowMs / 1000L) + offsetSec;
            Calendar cal = Calendar.getInstance();
            int year = cal.get(Calendar.YEAR);
            int month = cal.get(Calendar.MONTH) + 1;
            int day = cal.get(Calendar.DAY_OF_MONTH);
            int dow = cal.get(Calendar.DAY_OF_WEEK); // 1=Sun, 2=Mon .. 7=Sat
            int week = (dow == Calendar.SUNDAY) ? 7 : (dow - 1);

            byte[] pkt = new byte[10];
            pkt[0] = (byte) OP_SET_TIME;
            pkt[1] = (byte) ((localUnix >>> 24) & 0xFF);
            pkt[2] = (byte) ((localUnix >>> 16) & 0xFF);
            pkt[3] = (byte) ((localUnix >>> 8) & 0xFF);
            pkt[4] = (byte) (localUnix & 0xFF);
            pkt[5] = (byte) ((year >>> 8) & 0xFF);
            pkt[6] = (byte) (year & 0xFF);
            pkt[7] = (byte) month;
            pkt[8] = (byte) day;
            pkt[9] = (byte) week;
            s.writeRxTx(pkt);
        } catch (IOException ignored) {
        }
    }

    private static void compactCatalogBestEffort(Session s) {
        try {
            s.clearNotifications();
            s.writeMain(new byte[]{(byte) OP_CATALOG_COMPACT}, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
            s.awaitNotify(OP_CATALOG_COMPACT, 1_500);
        } catch (IOException ignored) {
        }
    }

    private static String bookStatusError(int st) {
        switch (st) {
            case ST_SLOTS_FULL: return "书库目录已满，请先删书";
            case ST_NO_SPACE: return "存储空间不足";
            case ST_BAD_PARAM: return "书名或文件参数无效";
            case ST_BUSY: return "设备忙，请稍后重试";
            case ST_FAIL: return "写入被拒绝（请确认阅读器已解锁）";
            default: return String.format("设备拒绝（0x%02X）", st & 0xFF);
        }
    }

    private static String lockStatusError(int st) {
        switch (st) {
            case ST_BAD_PARAM: return "图片尺寸不符";
            case ST_BUSY: return "设备忙，请稍后重试";
            case ST_FAIL: return "写入被拒绝（请确认阅读器已解锁）";
            default: return String.format("错误码 0x%02X", st & 0xFF);
        }
    }

    private static void awaitCooldown() throws InterruptedIOException {
        long closedAt = lastCloseMs;
        if (closedAt == 0L) return;
        long remain = RECONNECT_COOLDOWN_MS - (SystemClock.elapsedRealtime() - closedAt);
        if (remain > 0L) sleepInterruptedly(remain);
    }

    private static void sleepInterruptedly(long ms) throws InterruptedIOException {
        try {
            Thread.sleep(ms);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            throw new InterruptedIOException("已取消");
        }
    }

    private static Session openSession(Context context, BluetoothDevice device) throws IOException {
        AppLog.i(TAG, "打开传输 BLE 会话 addr=" + AppLog.maskAddress(device.getAddress()));
        awaitCooldown();
        try {
            return openSingle(context, device, false, CONNECT_TIMEOUT_MS);
        } catch (InterruptedIOException e) {
            throw e;
        } catch (IOException first) {
            if (Thread.currentThread().isInterrupted()) throw first;
            /* 状态 19（对端主动断开）常见于设备刚释放旧连接：先原地直连重试一次。 */
            if (first.getMessage() != null && first.getMessage().contains("状态 19")) {
                AppLog.w(TAG, "状态 19 断开，直连重试一次");
                sleepInterruptedly(500L);
                awaitCooldown();
                try {
                    return openSingle(context, device, false, CONNECT_TIMEOUT_MS);
                } catch (InterruptedIOException e) {
                    throw e;
                } catch (IOException second) {
                    AppLog.w(TAG, "状态 19 重试仍失败: " + second.getMessage());
                    first = second;
                }
            }
            AppLog.w(TAG, "直连失败，改用 autoConnect 重试: " + first.getMessage());
            sleepInterruptedly(300L);
            awaitCooldown();
            return openSingle(context, device, true, FALLBACK_TIMEOUT_MS);
        }
    }

    private static Session openSingle(Context context, BluetoothDevice device,
                                      boolean autoConnect, long timeoutMs) throws IOException {
        AppLog.i(TAG, "尝试传输 GATT 建链 autoConnect=" + autoConnect + " timeoutMs=" + timeoutMs);
        Session s = new Session();
        boolean ok = false;
        try {
            s.connect(context, device, autoConnect, timeoutMs);
            ok = true;
            return s;
        } catch (RuntimeException e) {
            AppLog.e(TAG, "传输 GATT 建链发生运行时异常", e);
            throw new IOException("蓝牙连接失败", e);
        } finally {
            if (!ok) s.close();
        }
    }

    private static final class Session {
        private enum Stage { CONNECT, DISCOVER, MTU, CCCD, WRITE }

        private final ArrayDeque<byte[]> notifies = new ArrayDeque<>();
        private BluetoothGatt gatt;
        private BluetoothGattCharacteristic mainChr;
        BluetoothGattCharacteristic rxtxChr;
        private Stage pending;
        private long deadline;
        private IOException failure;
        private boolean closed;
        private boolean connected;
        private boolean disconnectedAck;
        int mtu = 23;

        void connect(Context context, BluetoothDevice device,
                     boolean autoConnect, long timeoutMs) throws IOException {
            openGattOnMain(context, device, autoConnect, timeoutMs);
            synchronized (this) {
                perform(Stage.DISCOVER, 8_000, () -> gatt.discoverServices());
                BluetoothGattService svc = gatt.getService(SVC_MAIN);
                if (svc == null) {
                    throw new IOException("未找到阅读器服务，请确认已开启阅读器蓝牙");
                }
                mainChr = svc.getCharacteristic(CHR_MAIN);
                if (mainChr == null) {
                    throw new IOException("未找到阅读器数据通道");
                }
                BluetoothGattService rxSvc = gatt.getService(SVC_RXTX);
                if (rxSvc != null) {
                    rxtxChr = rxSvc.getCharacteristic(CHR_RXTX);
                }
                BluetoothGattDescriptor cccd = mainChr.getDescriptor(CCCD);
                if (cccd == null) {
                    throw new IOException("缺少通知描述符");
                }
                if (!gatt.setCharacteristicNotification(mainChr, true)) {
                    throw new IOException("无法启用通知");
                }
                try {
                    perform(Stage.MTU, IO_TIMEOUT_MS, () -> gatt.requestMtu(247));
                } catch (IOException e) {
                    AppLog.w(TAG, "MTU 协商降级至 " + mtu + ": " + e.getMessage());
                    failure = null;
                }
                perform(Stage.CCCD, IO_TIMEOUT_MS, () -> writeCccd(cccd));
                gatt.requestConnectionPriority(BluetoothGatt.CONNECTION_PRIORITY_HIGH);
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                    gatt.setPreferredPhy(BluetoothDevice.PHY_LE_2M_MASK,
                            BluetoothDevice.PHY_LE_2M_MASK,
                            BluetoothDevice.PHY_OPTION_NO_PREFERRED);
                }
                AppLog.i(TAG, "传输 GATT 就绪 mtu=" + mtu + " rxtx=" + (rxtxChr != null));
            }
        }

        private void openGattOnMain(Context context, BluetoothDevice device,
                                    boolean autoConnect, long timeoutMs) throws IOException {
            synchronized (this) {
                checkLive();
                pending = Stage.CONNECT;
                deadline = SystemClock.elapsedRealtime() + timeoutMs;
            }
            CountDownLatch latch = new CountDownLatch(1);
            AtomicReference<RuntimeException> err = new AtomicReference<>();
            Runnable task = () -> {
                try {
                    synchronized (Session.this) {
                        if (closed || failure != null) return;
                        gatt = device.connectGatt(context, autoConnect, callback,
                                BluetoothDevice.TRANSPORT_LE);
                        if (gatt == null) {
                            fail(new IOException("无法发起蓝牙连接"));
                        }
                    }
                } catch (RuntimeException e) {
                    err.set(e);
                } finally {
                    latch.countDown();
                }
            };
            if (Looper.myLooper() == Looper.getMainLooper()) {
                task.run();
            } else {
                if (!MAIN_HANDLER.post(task)) {
                    throw new IOException("主线程任务投递失败");
                }
                try {
                    if (!latch.await(IO_TIMEOUT_MS, TimeUnit.MILLISECONDS)) {
                        throw new IOException("发起连接超时");
                    }
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    throw new InterruptedIOException("已取消");
                }
            }
            if (err.get() != null) throw err.get();
            synchronized (this) {
                awaitStage(Stage.CONNECT);
            }
        }

        synchronized void writeMain(byte[] payload, int writeType) throws IOException {
            perform(Stage.WRITE, IO_TIMEOUT_MS, () -> writeChr(mainChr, payload, writeType));
        }

        synchronized void writeRxTx(byte[] payload) throws IOException {
            if (rxtxChr == null) return;
            perform(Stage.WRITE, IO_TIMEOUT_MS,
                    () -> writeChr(rxtxChr, payload, BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE));
        }

        synchronized void clearNotifications() {
            notifies.clear();
        }

        synchronized byte[] pollNotify(int expectedOp) throws IOException {
            checkLive();
            while (!notifies.isEmpty()) {
                byte[] p = notifies.pollFirst();
                if (p != null && p.length > 0 && (p[0] & 0xFF) == expectedOp) {
                    return p;
                }
            }
            return null;
        }

        synchronized byte[] awaitNotify(int expectedOp, long timeoutMs) throws IOException {
            long end = SystemClock.elapsedRealtime() + timeoutMs;
            while (true) {
                byte[] hit = pollNotify(expectedOp);
                if (hit != null) return hit;
                long rem = end - SystemClock.elapsedRealtime();
                if (rem <= 0) return null;
                try {
                    wait(rem);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    throw new InterruptedIOException("已取消");
                }
            }
        }

        private void perform(Stage stage, long timeoutMs, BooleanSupplier action) throws IOException {
            checkLive();
            pending = stage;
            deadline = SystemClock.elapsedRealtime() + timeoutMs;
            if (!action.getAsBoolean()) {
                pending = null;
                throw new IOException("蓝牙写入失败");
            }
            awaitStage(stage);
        }

        private void awaitStage(Stage stage) throws IOException {
            while (pending == stage) {
                checkLive();
                long rem = deadline - SystemClock.elapsedRealtime();
                if (rem <= 0) {
                    pending = null;
                    throw new IOException("蓝牙响应超时");
                }
                try {
                    wait(rem);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    pending = null;
                    throw new InterruptedIOException("已取消");
                }
            }
            checkLive();
        }

        private void checkLive() throws IOException {
            if (failure != null) throw failure;
            if (closed) throw new IOException("连接已关闭");
        }

        private void finish(Stage stage, int status) {
            if (pending != stage) return;
            pending = null;
            if (status != BluetoothGatt.GATT_SUCCESS) {
                fail(new IOException("GATT 错误 " + status));
                return;
            }
            notifyAll();
        }

        private void fail(IOException e) {
            if (failure == null) failure = e;
            pending = null;
            notifyAll();
        }

        @SuppressWarnings("deprecation")
        private boolean writeCccd(BluetoothGattDescriptor desc) {
            byte[] val = BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE;
            if (Build.VERSION.SDK_INT >= 33) {
                return gatt.writeDescriptor(desc, val) == BluetoothStatusCodes.SUCCESS;
            }
            desc.setValue(val);
            return gatt.writeDescriptor(desc);
        }

        @SuppressWarnings("deprecation")
        private boolean writeChr(BluetoothGattCharacteristic chr, byte[] payload, int writeType) {
            if (Build.VERSION.SDK_INT >= 33) {
                return gatt.writeCharacteristic(chr, payload, writeType) == BluetoothStatusCodes.SUCCESS;
            }
            chr.setWriteType(writeType);
            chr.setValue(payload);
            return gatt.writeCharacteristic(chr);
        }

        void close() {
            BluetoothGatt toClose;
            synchronized (this) {
                if (closed) return;
                closed = true;
                pending = null;
                toClose = gatt;
                notifyAll();
                if (toClose != null && connected) {
                    try {
                        toClose.disconnect();
                    } catch (RuntimeException ignored) {
                    }
                    long end = SystemClock.elapsedRealtime() + 500;
                    while (!disconnectedAck) {
                        long rem = end - SystemClock.elapsedRealtime();
                        if (rem <= 0) break;
                        try {
                            wait(rem);
                        } catch (InterruptedException e) {
                            Thread.currentThread().interrupt();
                            break;
                        }
                    }
                }
                gatt = null;
            }
            if (toClose != null) {
                try {
                    toClose.close();
                } catch (RuntimeException ignored) {
                }
            }
            lastCloseMs = SystemClock.elapsedRealtime();
        }

        private final BluetoothGattCallback callback = new BluetoothGattCallback() {
            @Override
            public void onConnectionStateChange(BluetoothGatt g, int status, int newState) {
                synchronized (Session.this) {
                    AppLog.i(TAG, "传输 GATT 状态变化 status=" + status + " newState=" + newState + " closed=" + closed);
                    if (newState == BluetoothProfile.STATE_CONNECTED && status == BluetoothGatt.GATT_SUCCESS) {
                        connected = true;
                        finish(Stage.CONNECT, BluetoothGatt.GATT_SUCCESS);
                    } else if (newState == BluetoothProfile.STATE_DISCONNECTED) {
                        connected = false;
                        disconnectedAck = true;
                        if (!closed) {
                            fail(new IOException("连接已断开"));
                        } else {
                            notifyAll();
                        }
                    } else if (status != BluetoothGatt.GATT_SUCCESS) {
                        fail(new IOException("连接失败（状态 " + status + "）"));
                    }
                }
            }

            @Override
            public void onServicesDiscovered(BluetoothGatt g, int status) {
                synchronized (Session.this) {
                    finish(Stage.DISCOVER, status);
                }
            }

            @Override
            public void onMtuChanged(BluetoothGatt g, int newMtu, int status) {
                synchronized (Session.this) {
                    if (status == BluetoothGatt.GATT_SUCCESS && newMtu >= 23) {
                        mtu = newMtu;
                    }
                    finish(Stage.MTU, status);
                }
            }

            @Override
            public void onDescriptorWrite(BluetoothGatt g, BluetoothGattDescriptor d, int status) {
                synchronized (Session.this) {
                    finish(Stage.CCCD, status);
                }
            }

            @Override
            public void onCharacteristicWrite(BluetoothGatt g, BluetoothGattCharacteristic c, int status) {
                synchronized (Session.this) {
                    finish(Stage.WRITE, status);
                }
            }

            @Override
            public void onCharacteristicChanged(BluetoothGatt g, BluetoothGattCharacteristic c, byte[] value) {
                if (value != null) pushNotify(value);
            }

            @SuppressWarnings("deprecation")
            @Override
            public void onCharacteristicChanged(BluetoothGatt g, BluetoothGattCharacteristic c) {
                if (Build.VERSION.SDK_INT < 33) {
                    byte[] val = c.getValue();
                    if (val != null) pushNotify(val);
                }
            }

            private void pushNotify(byte[] raw) {
                synchronized (Session.this) {
                    notifies.addLast(Arrays.copyOf(raw, raw.length));
                    notifyAll();
                }
            }
        };
    }

    /* ---------------- 字库 / 对时 / 按需 WiFi 控制（0x6D） ---------------- */

    static final class WifiAp {
        final String ssid;
        final String password;
        final String host;
        final int port;

        WifiAp(String ssid, String password, String host, int port) {
            this.ssid = ssid;
            this.password = password;
            this.host = host;
            this.port = port;
        }
    }

    static void syncTime(Context context, BluetoothDevice device, Listener listener) throws IOException {
        listener.onStage("连接阅读器…", "", null);
        Session s = openSession(context, device);
        try {
            checkUnlockedBestEffort(s);
            syncTimeBestEffort(s);
        } finally {
            s.close();
        }
    }

    static void uploadFont(Context context, BluetoothDevice device, byte[] fontData,
                           Listener listener) throws IOException {
        if (fontData == null || fontData.length != 261696) {
            throw new IOException("字库大小必须为 261696 B");
        }
        listener.onStage("连接阅读器…", "", null);
        Session s = openSession(context, device);
        try {
            checkUnlockedBestEffort(s);
            syncTimeBestEffort(s);
            int total = fontData.length;
            s.clearNotifications();
            byte[] begin = new byte[]{
                    (byte) OP_FONT_BEGIN,
                    (byte) ((total >>> 16) & 0xFF),
                    (byte) ((total >>> 8) & 0xFF),
                    (byte) (total & 0xFF),
            };
            s.writeMain(begin, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
            byte[] ack = s.awaitNotify(OP_FONT_BEGIN, 6_000);
            if (ack == null || ack.length < 2) {
                throw new IOException("设备无响应");
            }
            int st = ack[1] & 0xFF;
            if (st != ST_OK) {
                throw new IOException(st == ST_BUSY ? "设备正忙" : "设备拒绝字库上传（0x" + String.format(Locale.US, "%02X", st) + "）");
            }
            streamChunks(s, fontData, OP_FONT_DATA, "传输字库", listener);
            s.clearNotifications();
            s.writeMain(new byte[]{(byte) OP_FONT_END}, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
            byte[] endAck = s.awaitNotify(OP_FONT_END, 12_000);
            if (endAck == null || endAck.length < 2) {
                throw new IOException("等待保存确认超时");
            }
            if ((endAck[1] & 0xFF) != ST_OK) {
                throw new IOException("字库保存失败");
            }
        } finally {
            s.close();
        }
    }

    private static void streamChunks(Session s, byte[] data, int opData, String label,
                                     Listener listener) throws IOException {
        int total = data.length;
        int chunkMax = Math.max(16, Math.min(243, s.mtu - 4));
        int windowBytes = Math.min(8192, Math.max(chunkMax * 8, chunkMax * 32));
        int sent = 0;
        int acked = 0;
        long startMs = SystemClock.elapsedRealtime();
        long lastUiMs = 0L;
        while (sent < total) {
            if (Thread.currentThread().isInterrupted()) {
                throw new InterruptedIOException("已取消");
            }
            while (true) {
                byte[] ntf = s.pollNotify(opData);
                if (ntf == null) break;
                int w = parseU24Watermark(ntf);
                if (w == 0 && sent > chunkMax) throw new IOException("设备中止了接收，请重试");
                if (w > acked) acked = w;
            }
            if ((sent - acked) >= windowBytes) {
                byte[] ntf = s.awaitNotify(opData, WINDOW_TIMEOUT_MS);
                if (ntf == null) throw new IOException("传输超时，设备未确认进度");
                int w = parseU24Watermark(ntf);
                if (w == 0 && sent > chunkMax) throw new IOException("设备中止了接收，请重试");
                if (w > acked) acked = w;
                continue;
            }
            int take = Math.min(chunkMax, total - sent);
            byte[] pkt = new byte[1 + take];
            pkt[0] = (byte) opData;
            System.arraycopy(data, sent, pkt, 1, take);
            s.writeMain(pkt, BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE);
            sent += take;
            long now = SystemClock.elapsedRealtime();
            if (now - lastUiMs >= 150L || sent == total) {
                lastUiMs = now;
                float secs = Math.max(0.1f, (now - startMs) / 1000f);
                float kbps = (Math.max(acked, sent / 2) / 1024f) / secs;
                listener.onStage(label,
                        String.format(Locale.US, "%d / %d KB (%.1f KB/s)",
                                sent / 1024, (total + 1023) / 1024, kbps),
                        (float) sent / total);
            }
        }
        long drainEnd = SystemClock.elapsedRealtime() + 1_500;
        while (acked < total) {
            long rem = drainEnd - SystemClock.elapsedRealtime();
            if (rem <= 0) break;
            byte[] ntf = s.awaitNotify(opData, Math.min(rem, 250L));
            if (ntf == null) continue;
            int w = parseU24Watermark(ntf);
            if (w == 0) throw new IOException("设备中止了接收，请重试");
            if (w > acked) acked = w;
        }
    }

    static WifiAp startWifiAp(Context context, BluetoothDevice device, Listener listener) throws IOException {
        listener.onStage("连接阅读器…", "", null);
        Session s = openSession(context, device);
        try {
            checkUnlockedBestEffort(s);
            s.clearNotifications();
            s.writeMain(new byte[]{(byte) OP_WIFI_CTRL, 0x01}, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
            byte[] r = s.awaitNotify(OP_WIFI_CTRL, 12_000);
            if (r == null || r.length < 10) {
                throw new IOException("设备未响应 WiFi 开启请求（固件需 1.6.3+）");
            }
            int st = r[1] & 0xFF;
            if (st != ST_OK) {
                if (st == 0xFB) throw new IOException("设备已锁屏，请先解锁后再用 WiFi 上传");
                if (st == ST_BUSY) throw new IOException("设备正忙，请稍后再试");
                throw new IOException("开启设备 WiFi 失败（0x" + String.format(Locale.US, "%02X", st) + "）");
            }
            if ((r[2] & 0xFF) != 1) {
                throw new IOException("设备 WiFi 未启动");
            }
            String host = (r[3] & 0xFF) + "." + (r[4] & 0xFF) + "." + (r[5] & 0xFF) + "." + (r[6] & 0xFF);
            int port = ((r[7] & 0xFF) << 8) | (r[8] & 0xFF);
            int pos = 9;
            int sl = r[pos++] & 0xFF;
            if (pos + sl >= r.length) throw new IOException("设备 WiFi 响应格式错误");
            String ssid = new String(r, pos, sl, java.nio.charset.StandardCharsets.UTF_8);
            pos += sl;
            int pl = r[pos++] & 0xFF;
            if (pos + pl > r.length) throw new IOException("设备 WiFi 响应格式错误");
            String pass = new String(r, pos, pl, java.nio.charset.StandardCharsets.UTF_8);
            return new WifiAp(ssid, pass, host, port);
        } finally {
            s.close();
        }
    }

    static void stopWifiAp(Context context, BluetoothDevice device) {
        try {
            Session s = openSession(context, device);
            try {
                s.writeMain(new byte[]{(byte) OP_WIFI_CTRL, 0x02}, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
                Thread.sleep(200);
            } finally {
                s.close();
            }
        } catch (Exception e) {
            AppLog.w(TAG, "关闭设备 WiFi 失败（将依赖设备空闲自动关闭）: " + e.getMessage());
        }
    }
}
