package com.zxg.miaopaperflash

import android.annotation.SuppressLint
import android.bluetooth.BluetoothDevice
import android.content.Context
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.net.NetworkRequest
import android.net.wifi.WifiNetworkSpecifier
import android.os.Build
import java.io.IOException
import java.io.InterruptedIOException
import java.net.HttpURLConnection
import java.net.URL
import java.util.Calendar
import java.util.Locale
import java.util.TimeZone
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicReference

/**
 * 固件按需 SoftAP + HTTP 上传客户端（对应固件 main/mp_wifi.c）。
 *
 * 流程：BLE 0x6D cmd=1 开启设备热点 -> Android 连接该热点 -> HTTP 上传 -> 释放热点 ->
 * BLE 0x6D cmd=2 关闭设备热点（失败则设备空闲 3 分钟自动关闭）。
 * 仅用于非刷机类内容（书/字库/锁屏图/媒体/语音模型/对时）；刷机始终走 BLE。
 */
object WifiTransfer {
    interface Listener {
        fun onStage(title: String, detail: String, progress: Float?)
    }

    private class ApConn(
        val ap: ReaderTransfer.WifiAp,
        val network: Network,
        val cm: ConnectivityManager,
        val callback: ConnectivityManager.NetworkCallback,
    )

    private fun withAp(
        context: Context,
        device: BluetoothDevice,
        listener: Listener,
        block: (ApConn) -> String,
    ): String {
        val bleListener = object : ReaderTransfer.Listener {
            override fun onStage(title: String, detail: String, progress: Float?) {
                listener.onStage(title, detail, progress)
            }
        }
        listener.onStage("开启设备 WiFi…", "", null)
        val ap = ReaderTransfer.startWifiAp(context, device, bleListener)
        listener.onStage("连接设备热点…", ap.ssid, null)
        val conn = connectAp(context, ap)
        try {
            return block(conn)
        } finally {
            try {
                conn.cm.unregisterNetworkCallback(conn.callback)
            } catch (_: Exception) {
            }
            ReaderTransfer.stopWifiAp(context, device)
        }
    }

    @SuppressLint("MissingPermission")
    private fun connectAp(context: Context, ap: ReaderTransfer.WifiAp): ApConn {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) {
            throw IOException("WiFi 上传需要 Android 10 及以上系统")
        }
        val cm = context.getSystemService(Context.CONNECTIVITY_SERVICE) as? ConnectivityManager
            ?: throw IOException("无法获取网络服务")
        val specifier = WifiNetworkSpecifier.Builder()
            .setSsid(ap.ssid)
            .setWpa2Passphrase(ap.password)
            .build()
        val request = NetworkRequest.Builder()
            .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
            .removeCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
            .setNetworkSpecifier(specifier)
            .build()
        val latch = CountDownLatch(1)
        val result = AtomicReference<Network?>()
        val failed = AtomicReference<String?>()
        val callback = object : ConnectivityManager.NetworkCallback() {
            override fun onAvailable(network: Network) {
                result.set(network)
                latch.countDown()
            }

            override fun onUnavailable() {
                failed.set("连接设备热点失败，请在系统弹窗中允许连接")
                latch.countDown()
            }
        }
        try {
            cm.requestNetwork(request, callback)
        } catch (e: SecurityException) {
            throw IOException("缺少 WiFi 权限，请允许「附近设备/WiFi」权限后重试")
        }
        if (!latch.await(30, TimeUnit.SECONDS)) {
            try {
                cm.unregisterNetworkCallback(callback)
            } catch (_: Exception) {
            }
            throw IOException("连接设备热点超时")
        }
        val network = result.get()
        if (network == null) {
            try {
                cm.unregisterNetworkCallback(callback)
            } catch (_: Exception) {
            }
            throw IOException(failed.get() ?: "连接设备热点失败")
        }
        return ApConn(ap, network, cm, callback)
    }

    private fun open(conn: ApConn, method: String, path: String): HttpURLConnection {
        val url = URL("http://${conn.ap.host}:${conn.ap.port}$path")
        val c = conn.network.openConnection(url) as HttpURLConnection
        c.requestMethod = method
        c.connectTimeout = 10_000
        c.readTimeout = 60_000
        c.useCaches = false
        return c
    }

    private fun readResponse(c: HttpURLConnection): String {
        val stream = if (c.responseCode in 200..299) c.inputStream else c.errorStream
        val body = stream?.bufferedReader(Charsets.UTF_8)?.use { it.readText() } ?: ""
        if (c.responseCode !in 200..299) {
            val st = Regex("\"st\"\\s*:\\s*(\\d+)").find(body)?.groupValues?.get(1)
            val msg = when (st) {
                "251" -> "设备已锁屏，请先解锁"
                "254" -> "设备正忙"
                "2", "1" -> "设备存储空间不足/槽位已满"
                "253" -> "参数无效"
                else -> "设备返回 HTTP ${c.responseCode}"
            }
            throw IOException(msg + if (body.isNotBlank()) "（$body）" else "")
        }
        return body
    }

    private fun request(
        conn: ApConn,
        method: String,
        path: String,
        body: ByteArray?,
        label: String,
        listener: Listener,
    ): String {
        val c = open(conn, method, path)
        try {
            if (body != null) {
                c.doOutput = true
                c.setRequestProperty("Content-Type", "application/octet-stream")
                c.setFixedLengthStreamingMode(body.size)
                val total = body.size
                c.outputStream.use { out ->
                    var off = 0
                    val start = System.currentTimeMillis()
                    var lastUi = 0L
                    while (off < total) {
                        if (Thread.currentThread().isInterrupted) {
                            throw InterruptedIOException("已取消")
                        }
                        val n = minOf(8192, total - off)
                        out.write(body, off, n)
                        off += n
                        val now = System.currentTimeMillis()
                        if (now - lastUi >= 120L || off == total) {
                            lastUi = now
                            val secs = maxOf(0.1f, (now - start) / 1000f)
                            val kbps = (off / 1024f) / secs
                            listener.onStage(
                                label,
                                String.format(Locale.US, "%d / %d KB (%.1f KB/s)", off / 1024, (total + 1023) / 1024, kbps),
                                off.toFloat() / total.coerceAtLeast(1),
                            )
                        }
                    }
                }
            } else if (method == "POST") {
                c.doOutput = true
                c.setFixedLengthStreamingMode(0)
                c.outputStream.use { }
            }
            val resp = readResponse(c)
            if (body != null && !resp.contains("\"ok\":true")) {
                throw IOException("设备未确认上传成功：$resp")
            }
            return resp
        } finally {
            c.disconnect()
        }
    }

    private fun percentEncode(bytes: ByteArray): String {
        val sb = StringBuilder(bytes.size * 3)
        for (b in bytes) {
            val v = b.toInt() and 0xFF
            val ch = v.toChar()
            if (ch in 'A'..'Z' || ch in 'a'..'z' || ch in '0'..'9' || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
                sb.append(ch)
            } else {
                sb.append('%').append(String.format("%02X", v))
            }
        }
        return sb.toString()
    }

    private fun percentEncode(text: String): String = percentEncode(text.toByteArray(Charsets.UTF_8))

    fun uploadBook(
        context: Context,
        device: BluetoothDevice,
        titleBytes: ByteArray,
        data: ByteArray,
        enc: Int,
        listener: Listener,
    ): String = withAp(context, device, listener) { conn ->
        val query = "title=${percentEncode(titleBytes)}&enc=${if (enc == ReaderTransfer.ENC_GB2312) "gb2312" else "ascii"}"
        request(conn, "POST", "/api/book?$query", data, "通过 WiFi 上传电子书", listener)
    }

    fun uploadLockImage(
        context: Context,
        device: BluetoothDevice,
        data: ByteArray,
        listener: Listener,
        slot: Int = 0,
    ): String = withAp(context, device, listener) { conn ->
        val s = slot.coerceIn(0, 9)
        request(conn, "POST", "/api/lock?slot=$s", data, "通过 WiFi 上传锁屏图", listener)
    }

    fun uploadFont(
        context: Context,
        device: BluetoothDevice,
        data: ByteArray,
        listener: Listener,
    ): String = withAp(context, device, listener) { conn ->
        request(conn, "POST", "/api/font", data, "通过 WiFi 上传字库", listener)
    }

    fun uploadMedia(
        context: Context,
        device: BluetoothDevice,
        dirId: Int,
        fileName: String,
        data: ByteArray,
        listener: Listener,
    ): String = withAp(context, device, listener) { conn ->
        val dir = when (dirId) {
            ReaderTransfer.DIR_MUSIC -> "music"
            ReaderTransfer.DIR_VOCAB -> "vocab"
            ReaderTransfer.DIR_VOCAB_AUDIO -> "vocab_audio"
            ReaderTransfer.DIR_TTS -> "tts"
            else -> throw IOException("未知媒体目录 $dirId")
        }
        val path = "/api/media?dir=$dir&name=${percentEncode(fileName)}"
        request(conn, "POST", path, data, "通过 WiFi 上传 $fileName", listener)
    }

    fun syncTime(context: Context, device: BluetoothDevice, listener: Listener): String =
        withAp(context, device, listener) { conn ->
            val nowMs = System.currentTimeMillis()
            val offsetSec = TimeZone.getDefault().getOffset(nowMs) / 1000
            val localUnix = (nowMs / 1000L) + offsetSec
            val cal = Calendar.getInstance()
            val year = cal.get(Calendar.YEAR)
            val month = cal.get(Calendar.MONTH) + 1
            val day = cal.get(Calendar.DAY_OF_MONTH)
            val dow = cal.get(Calendar.DAY_OF_WEEK)
            val week = if (dow == Calendar.SUNDAY) 7 else dow - 1
            val path = "/api/time?unix=$localUnix&year=$year&month=$month&day=$day&week=$week"
            request(conn, "POST", path, null, "同步时间", listener)
        }

    fun fetchStatus(context: Context, device: BluetoothDevice, listener: Listener): String =
        withAp(context, device, listener) { conn ->
            request(conn, "GET", "/api/status", null, "读取设备状态", listener)
        }

    fun fetchBooks(context: Context, device: BluetoothDevice, listener: Listener): String =
        withAp(context, device, listener) { conn ->
            request(conn, "GET", "/api/books", null, "读取书籍列表", listener)
        }
}
