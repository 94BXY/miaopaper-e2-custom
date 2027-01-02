package com.zxg.miaopaperflash;

import android.content.Context;
import android.util.Log;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.PrintWriter;
import java.io.StringReader;
import java.io.StringWriter;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.ArrayDeque;
import java.util.Date;
import java.util.Locale;

/**
 * 全局诊断日志采集器：
 * 1) 线程安全写入内存环形缓冲，并同步持久化至应用私有 files/logs/app.log；
 * 2) 超过 256 KB 自动轮转至 app.prev.log（两份合计上限约 512 KB）；
 * 3) 自动记录未捕获异常堆栈，便于闪退重启或刷机卡死后一键导出分享。
 */
public final class AppLog {
    private static final String LOGCAT_PREFIX = "Reader/";
    private static final String SHARE_DIR_NAME = "shared_logs";
    private static final String LOG_FILE_NAME = "app.log";
    private static final String PREV_LOG_FILE_NAME = "app.prev.log";
    static final long MAX_FILE_BYTES = 256 * 1024L;
    static final int MAX_MEMORY_LINES = 400;
    private static final int MAX_STACK_LINES = 40;

    private static final ArrayDeque<String> MEMORY_LINES = new ArrayDeque<>(MAX_MEMORY_LINES);
    private static final SimpleDateFormat LINE_TIME_FMT =
            new SimpleDateFormat("yyyy-MM-dd HH:mm:ss.SSS", Locale.US);
    private static final SimpleDateFormat EXPORT_NAME_FMT =
            new SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US);

    private static File logDir;
    private static File logFile;
    private static File prevLogFile;
    private static boolean initialized;
    private static boolean crashHookInstalled;

    private AppLog() {}

    /** 初始化日志持久化目录与未捕获异常钩子（幂等，重复调用仅在首次生效）。 */
    public static synchronized void init(Context context) {
        if (context == null) return;
        if (!crashHookInstalled) {
            crashHookInstalled = true;
            final Thread.UncaughtExceptionHandler previous =
                    Thread.getDefaultUncaughtExceptionHandler();
            Thread.setDefaultUncaughtExceptionHandler((thread, throwable) -> {
                try {
                    e("CRASH", "未捕获异常导致进程崩溃 thread=" + thread.getName(), throwable);
                } catch (Throwable ignored) {
                }
                if (previous != null) {
                    previous.uncaughtException(thread, throwable);
                }
            });
        }
        if (initialized) return;
        File baseDir = context.getApplicationContext().getFilesDir();
        initDirectory(new File(baseDir, "logs"));
    }

    /** 指定日志存储目录并写入会话启动标记（供 init 与单元测试复用）。 */
    static synchronized void initDirectory(File dir) {
        if (initialized) return;
        logDir = dir;
        if (logDir != null && (logDir.exists() || logDir.mkdirs())) {
            logFile = new File(logDir, LOG_FILE_NAME);
            prevLogFile = new File(logDir, PREV_LOG_FILE_NAME);
        }
        initialized = true;
        writeRecord("I", "APP", "==== App 启动 ====", null);
    }

    public static void i(String tag, String msg) {
        writeRecord("I", tag, msg, null);
    }

    public static void w(String tag, String msg) {
        writeRecord("W", tag, msg, null);
    }

    public static void w(String tag, String msg, Throwable tr) {
        writeRecord("W", tag, msg, tr);
    }

    public static void e(String tag, String msg) {
        writeRecord("E", tag, msg, null);
    }

    public static void e(String tag, String msg, Throwable tr) {
        writeRecord("E", tag, msg, tr);
    }

    /** 对蓝牙 MAC 地址做前段脱敏（保留末两段如 **:**:**:**:AB:CD）。 */
    public static String maskAddress(String address) {
        if (address == null || address.isEmpty()) return "unknown";
        String[] parts = address.split(":");
        if (parts.length == 6) {
            return "**:**:**:**:" + parts[4] + ":" + parts[5];
        }
        int len = address.length();
        if (len <= 4) return "***";
        return "***" + address.substring(len - 4);
    }

    /** 将字节数组前 maxBytes 个字节转为小写十六进制字符串。 */
    public static String shortHex(byte[] data, int maxBytes) {
        if (data == null) return "null";
        int count = Math.min(data.length, Math.max(0, maxBytes));
        StringBuilder sb = new StringBuilder(count * 2);
        for (int i = 0; i < count; i++) {
            int v = data[i] & 0xFF;
            sb.append("0123456789abcdef".charAt((v >>> 4) & 0x0F));
            sb.append("0123456789abcdef".charAt(v & 0x0F));
        }
        return sb.toString();
    }

    /** 将诊断头与完整本地日志合并写入 cache/shared_logs/e2s_log_YYYYMMDD_HHmmss.txt。 */
    public static synchronized File exportToShareFile(Context context, String diagnosticHeader)
            throws IOException {
        if (context == null) {
            throw new IOException("Context 为空，无法导出日志");
        }
        File shareDir = new File(context.getCacheDir(), SHARE_DIR_NAME);
        return exportToShareDirectory(shareDir, diagnosticHeader);
    }

    /** 将诊断头与轮转日志文件合并导出到指定共享目录（方便单元测试直接验证）。 */
    static synchronized File exportToShareDirectory(File shareDir, String diagnosticHeader)
            throws IOException {
        if (!shareDir.exists() && !shareDir.mkdirs()) {
            throw new IOException("无法创建日志导出目录");
        }
        // 清理旧导出文件，避免反复导出占用缓存空间
        File[] stale = shareDir.listFiles();
        if (stale != null) {
            for (File f : stale) {
                if (f.isFile() && f.getName().endsWith(".txt")) {
                    //noinspection ResultOfMethodCallIgnored
                    f.delete();
                }
            }
        }

        String fileName = "e2s_log_" + EXPORT_NAME_FMT.format(new Date()) + ".txt";
        File outFile = new File(shareDir, fileName);

        try (FileOutputStream fos = new FileOutputStream(outFile, false)) {
            if (diagnosticHeader != null && !diagnosticHeader.isEmpty()) {
                fos.write(diagnosticHeader.getBytes(StandardCharsets.UTF_8));
                if (!diagnosticHeader.endsWith("\n")) {
                    fos.write('\n');
                }
            }
            fos.write("\n=== 运行日志 ===\n".getBytes(StandardCharsets.UTF_8));

            boolean wroteDisk = false;
            if (prevLogFile != null && prevLogFile.isFile() && prevLogFile.length() > 0L) {
                copyFileBytes(prevLogFile, fos);
                wroteDisk = true;
            }
            if (logFile != null && logFile.isFile() && logFile.length() > 0L) {
                copyFileBytes(logFile, fos);
                wroteDisk = true;
            }
            if (!wroteDisk) {
                if (MEMORY_LINES.isEmpty()) {
                    fos.write("(暂无运行日志)\n".getBytes(StandardCharsets.UTF_8));
                } else {
                    for (String line : MEMORY_LINES) {
                        fos.write(line.getBytes(StandardCharsets.UTF_8));
                    }
                }
            }
            fos.flush();
        }
        return outFile;
    }

    private static void copyFileBytes(File src, FileOutputStream dst) throws IOException {
        byte[] buf = new byte[8192];
        try (FileInputStream fis = new FileInputStream(src)) {
            int n;
            while ((n = fis.read(buf)) >= 0) {
                if (n > 0) {
                    dst.write(buf, 0, n);
                }
            }
        }
    }

    private static synchronized void writeRecord(String level, String tag, String msg, Throwable tr) {
        String safeTag = (tag == null || tag.isEmpty()) ? "APP" : tag;
        String safeMsg = (msg == null) ? "" : msg;
        String threadName = Thread.currentThread().getName();

        mirrorToLogcat(level, safeTag, safeMsg, tr);

        StringBuilder line = new StringBuilder(128);
        line.append(LINE_TIME_FMT.format(new Date()))
                .append(" [").append(level).append('/').append(safeTag).append("] ")
                .append('[').append(threadName).append("] ")
                .append(safeMsg).append('\n');

        if (tr != null) {
            appendStackTrace(line, tr);
        }

        String text = line.toString();
        if (MEMORY_LINES.size() >= MAX_MEMORY_LINES) {
            MEMORY_LINES.pollFirst();
        }
        MEMORY_LINES.addLast(text);

        appendToDiskLocked(text);
    }

    private static void mirrorToLogcat(String level, String tag, String msg, Throwable tr) {
        String logcatTag = LOGCAT_PREFIX + tag;
        try {
            switch (level) {
                case "E":
                    if (tr != null) Log.e(logcatTag, msg, tr);
                    else Log.e(logcatTag, msg);
                    break;
                case "W":
                    if (tr != null) Log.w(logcatTag, msg, tr);
                    else Log.w(logcatTag, msg);
                    break;
                default:
                    Log.i(logcatTag, msg);
                    break;
            }
        } catch (Throwable ignored) {
            // 兼容脱离 Android 运行时的 JVM 单元测试
        }
    }

    private static void appendStackTrace(StringBuilder out, Throwable tr) {
        StringWriter sw = new StringWriter();
        PrintWriter pw = new PrintWriter(sw);
        tr.printStackTrace(pw);
        pw.flush();
        try (BufferedReader reader = new BufferedReader(new StringReader(sw.toString()))) {
            int count = 0;
            String stackLine;
            while ((stackLine = reader.readLine()) != null) {
                if (count >= MAX_STACK_LINES) {
                    out.append("    ... (堆栈超过 ").append(MAX_STACK_LINES).append(" 行已截断)\n");
                    break;
                }
                out.append("    ").append(stackLine).append('\n');
                count++;
            }
        } catch (IOException ignored) {
        }
    }

    private static void appendToDiskLocked(String text) {
        if (logFile == null) return;
        try {
            if (logDir != null && !logDir.exists()) {
                //noinspection ResultOfMethodCallIgnored
                logDir.mkdirs();
            }
            rotateIfNeededLocked();
            try (FileOutputStream fos = new FileOutputStream(logFile, true)) {
                fos.write(text.getBytes(StandardCharsets.UTF_8));
                fos.flush();
            }
        } catch (IOException ignored) {
        }
    }

    private static void rotateIfNeededLocked() {
        if (logFile == null || !logFile.exists() || logFile.length() < MAX_FILE_BYTES) {
            return;
        }
        if (prevLogFile != null) {
            if (prevLogFile.exists()) {
                //noinspection ResultOfMethodCallIgnored
                prevLogFile.delete();
            }
            if (!logFile.renameTo(prevLogFile)) {
                //noinspection ResultOfMethodCallIgnored
                logFile.delete();
            }
        } else {
            //noinspection ResultOfMethodCallIgnored
            logFile.delete();
        }
    }

    /** 仅供 JVM 单元测试重置静态状态使用。 */
    static synchronized void resetForTest() {
        MEMORY_LINES.clear();
        logDir = null;
        logFile = null;
        prevLogFile = null;
        initialized = false;
    }
}
