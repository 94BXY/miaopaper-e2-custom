package com.zxg.miaopaperflash

import android.content.Context
import android.media.MediaCodec
import android.media.MediaExtractor
import android.media.MediaFormat
import android.net.Uri
import java.io.ByteArrayOutputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * 使用安卓内置 MediaExtractor + MediaCodec 将 MP3/M4A/AAC/OGG/FLAC/WAV
 * 离线转码为适合 E2 扬声器与蓝牙传输的 16000 Hz 16-bit 单声道 PCM WAV。
 */
object AudioConverter {

    private const val TARGET_RATE = 16000

    private val IMA_IDX_TBL = intArrayOf(
        -1, -1, -1, -1, 2, 4, 6, 8,
        -1, -1, -1, -1, 2, 4, 6, 8
    )

    private val IMA_STEP_TBL = intArrayOf(
        7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
        19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
        50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
        130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
        337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
        876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
        2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
        5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
        15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
    )

    /** 解码并压缩为 4:1 IMA-ADPCM (.ima，16kHz 单声道，仅 8 KB/秒 = 每分钟 480 KB)。 */
    fun toMono16kIma(context: Context, uri: Uri): ByteArray {
        val wav = toMono16kWav(context, uri)
        val pcmLen = wav.size - 44
        val samples = pcmLen / 2
        val bb = ByteBuffer.wrap(wav, 44, pcmLen).order(ByteOrder.LITTLE_ENDIAN)
        val out = ByteBuffer.allocate(16 + (samples + 1) / 2).order(ByteOrder.LITTLE_ENDIAN)
        out.put("IMA4".toByteArray(Charsets.US_ASCII))
        out.putInt(TARGET_RATE)
        out.putInt(samples)
        out.putInt(0)

        var pred = 0
        var idx = 0
        var loNibble = 0
        var hasLo = false

        for (i in 0 until samples) {
            val sample = bb.short.toInt()
            val step = IMA_STEP_TBL[idx]
            var diff = sample - pred
            var nibble = 0
            if (diff < 0) {
                nibble = 8
                diff = -diff
            }
            var vpdiff = step shr 3
            if (diff >= step) {
                nibble = nibble or 4
                diff -= step
                vpdiff += step
            }
            if (diff >= (step shr 1)) {
                nibble = nibble or 2
                diff -= step shr 1
                vpdiff += step shr 1
            }
            if (diff >= (step shr 2)) {
                nibble = nibble or 1
                vpdiff += step shr 2
            }
            pred = if ((nibble and 8) != 0) pred - vpdiff else pred + vpdiff
            if (pred > 32767) pred = 32767
            if (pred < -32768) pred = -32768
            idx += IMA_IDX_TBL[nibble]
            if (idx < 0) idx = 0
            if (idx > 88) idx = 88

            if (!hasLo) {
                loNibble = nibble and 0x0F
                hasLo = true
            } else {
                out.put(((loNibble) or ((nibble and 0x0F) shl 4)).toByte())
                hasLo = false
            }
        }
        if (hasLo) {
            out.put(loNibble.toByte())
        }
        return out.array()
    }

    fun toMono16kWav(context: Context, uri: Uri): ByteArray {
        val extractor = MediaExtractor()
        extractor.setDataSource(context, uri, null)
        var trackIdx = -1
        var format: MediaFormat? = null
        for (i in 0 until extractor.trackCount) {
            val f = extractor.getTrackFormat(i)
            val mime = f.getString(MediaFormat.KEY_MIME) ?: continue
            if (mime.startsWith("audio/")) {
                trackIdx = i
                format = f
                break
            }
        }
        if (trackIdx < 0 || format == null) {
            extractor.release()
            throw IllegalArgumentException("未在文件中找到音频轨道")
        }

        extractor.selectTrack(trackIdx)
        val mime = format.getString(MediaFormat.KEY_MIME)!!
        var srcRate = if (format.containsKey(MediaFormat.KEY_SAMPLE_RATE)) format.getInteger(MediaFormat.KEY_SAMPLE_RATE) else 44100
        var srcChannels = if (format.containsKey(MediaFormat.KEY_CHANNEL_COUNT)) format.getInteger(MediaFormat.KEY_CHANNEL_COUNT) else 2

        val codec = MediaCodec.createDecoderByType(mime)
        codec.configure(format, null, null, 0)
        codec.start()

        val pcmOut = ByteArrayOutputStream(256 * 1024)
        val info = MediaCodec.BufferInfo()
        var sawInputEos = false
        var sawOutputEos = false

        var posFrac = 0.0
        var prevSample = 0
        var hasPrev = false

        try {
            while (!sawOutputEos) {
                if (!sawInputEos) {
                    val inIdx = codec.dequeueInputBuffer(10_000)
                    if (inIdx >= 0) {
                        val inBuf = codec.getInputBuffer(inIdx)!!
                        val sampleSize = extractor.readSampleData(inBuf, 0)
                        if (sampleSize < 0) {
                            codec.queueInputBuffer(inIdx, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
                            sawInputEos = true
                        } else {
                            codec.queueInputBuffer(inIdx, 0, sampleSize, extractor.sampleTime, 0)
                            extractor.advance()
                        }
                    }
                }

                val outIdx = codec.dequeueOutputBuffer(info, 10_000)
                if (outIdx >= 0) {
                    val outBuf = codec.getOutputBuffer(outIdx)
                    if (outBuf != null && info.size > 0) {
                        outBuf.position(info.offset)
                        outBuf.limit(info.offset + info.size)
                        val chunk = ByteArray(info.size)
                        outBuf.get(chunk)

                        val bb = ByteBuffer.wrap(chunk).order(ByteOrder.LITTLE_ENDIAN)
                        val totalShorts = chunk.size / 2
                        val ch = srcChannels.coerceAtLeast(1)
                        val frames = totalShorts / ch
                        val step = srcRate.toDouble() / TARGET_RATE.toDouble()

                        val mono = ShortArray(frames)
                        for (i in 0 until frames) {
                            var acc = 0
                            for (c in 0 until ch) {
                                acc += bb.short.toInt()
                            }
                            mono[i] = (acc / ch).coerceIn(-32768, 32767).toShort()
                        }

                        var idx = posFrac
                        while (idx < frames.toDouble()) {
                            val i0 = idx.toInt()
                            val sample = if (i0 == 0 && hasPrev && idx < 0.0) {
                                prevSample
                            } else {
                                mono[i0.coerceIn(0, frames - 1)].toInt()
                            }
                            pcmOut.write(sample and 0xFF)
                            pcmOut.write((sample shr 8) and 0xFF)
                            idx += step
                        }
                        if (frames > 0) {
                            prevSample = mono[frames - 1].toInt()
                            hasPrev = true
                            posFrac = idx - frames.toDouble()
                        }
                    }
                    codec.releaseOutputBuffer(outIdx, false)
                    if ((info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) {
                        sawOutputEos = true
                    }
                } else if (outIdx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                    val of = codec.outputFormat
                    if (of.containsKey(MediaFormat.KEY_SAMPLE_RATE)) {
                        srcRate = of.getInteger(MediaFormat.KEY_SAMPLE_RATE)
                    }
                    if (of.containsKey(MediaFormat.KEY_CHANNEL_COUNT)) {
                        srcChannels = of.getInteger(MediaFormat.KEY_CHANNEL_COUNT)
                    }
                }
            }
        } finally {
            try { codec.stop() } catch (_: Throwable) {}
            try { codec.release() } catch (_: Throwable) {}
            try { extractor.release() } catch (_: Throwable) {}
        }

        val pcm = pcmOut.toByteArray()
        if (pcm.isEmpty()) {
            throw IllegalArgumentException("解码失败：未输出音频数据")
        }
        return wrapWavHeader(pcm, TARGET_RATE, 1, 16)
    }

    private fun wrapWavHeader(pcm: ByteArray, sampleRate: Int, channels: Int, bits: Int): ByteArray {
        val byteRate = sampleRate * channels * bits / 8
        val blockAlign = channels * bits / 8
        val out = ByteBuffer.allocate(44 + pcm.size).order(ByteOrder.LITTLE_ENDIAN)
        out.put("RIFF".toByteArray(Charsets.US_ASCII))
        out.putInt(36 + pcm.size)
        out.put("WAVE".toByteArray(Charsets.US_ASCII))
        out.put("fmt ".toByteArray(Charsets.US_ASCII))
        out.putInt(16)
        out.putShort(1) // PCM
        out.putShort(channels.toShort())
        out.putInt(sampleRate)
        out.putInt(byteRate)
        out.putShort(blockAlign.toShort())
        out.putShort(bits.toShort())
        out.put("data".toByteArray(Charsets.US_ASCII))
        out.putInt(pcm.size)
        out.put(pcm)
        return out.array()
    }
}
