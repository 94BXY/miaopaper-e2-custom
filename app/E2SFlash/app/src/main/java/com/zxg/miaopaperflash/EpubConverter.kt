package com.zxg.miaopaperflash

import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.nio.charset.StandardCharsets
import java.util.zip.ZipInputStream

/** 纯 Kotlin 轻量 EPUB -> UTF-8 TXT 转换器（零外部依赖，手机端离线完成）。 */
object EpubConverter {

    fun toPlainText(epubBytes: ByteArray): ByteArray {
        val entries = LinkedHashMap<String, ByteArray>()
        ZipInputStream(ByteArrayInputStream(epubBytes)).use { zis ->
            while (true) {
                val entry = zis.nextEntry ?: break
                if (!entry.isDirectory) {
                    val lower = entry.name.lowercase()
                    if (lower.endsWith(".xml") || lower.endsWith(".opf") ||
                        lower.endsWith(".xhtml") || lower.endsWith(".html") || lower.endsWith(".htm")
                    ) {
                        val bos = ByteArrayOutputStream()
                        val buf = ByteArray(8192)
                        while (true) {
                            val n = zis.read(buf)
                            if (n <= 0) break
                            bos.write(buf, 0, n)
                        }
                        entries[entry.name] = bos.toByteArray()
                    }
                }
                zis.closeEntry()
            }
        }

        val orderedHtml = resolveSpineFiles(entries)
        val out = StringBuilder(64 * 1024)
        for (path in orderedHtml) {
            val raw = entries[path] ?: continue
            val text = htmlToText(String(raw, StandardCharsets.UTF_8))
            if (text.isNotBlank()) {
                if (out.isNotEmpty()) out.append("\n\n")
                out.append(text.trim())
            }
        }
        val result = out.toString().trim()
        if (result.isEmpty()) {
            throw IllegalArgumentException("无法从 EPUB 提取正文文本")
        }
        return result.toByteArray(StandardCharsets.UTF_8)
    }

    private fun resolveSpineFiles(entries: Map<String, ByteArray>): List<String> {
        val containerXml = entries["META-INF/container.xml"]?.toString(StandardCharsets.UTF_8)
        val opfPath = containerXml?.let {
            Regex("""full-path\s*=\s*["']([^"']+)["']""", RegexOption.IGNORE_CASE)
                .find(it)?.groupValues?.getOrNull(1)
        } ?: entries.keys.firstOrNull { it.lowercase().endsWith(".opf") }

        if (opfPath != null && entries.containsKey(opfPath)) {
            val opfDir = opfPath.substringBeforeLast('/', "")
            val opf = entries[opfPath]!!.toString(StandardCharsets.UTF_8)
            val idToHref = HashMap<String, String>()
            val itemRx = Regex("""<item\b([^>]+)>""", RegexOption.IGNORE_CASE)
            val idRx = Regex("""\bid\s*=\s*["']([^"']+)["']""", RegexOption.IGNORE_CASE)
            val hrefRx = Regex("""\bhref\s*=\s*["']([^"']+)["']""", RegexOption.IGNORE_CASE)
            for (m in itemRx.findAll(opf)) {
                val attrs = m.groupValues[1]
                val id = idRx.find(attrs)?.groupValues?.getOrNull(1) ?: continue
                val href = hrefRx.find(attrs)?.groupValues?.getOrNull(1) ?: continue
                val full = if (opfDir.isEmpty()) href else "$opfDir/$href"
                idToHref[id] = full
            }
            val spineList = ArrayList<String>()
            val refRx = Regex("""<itemref\b[^>]*\bidref\s*=\s*["']([^"']+)["']""", RegexOption.IGNORE_CASE)
            for (m in refRx.findAll(opf)) {
                val id = m.groupValues[1]
                val target = idToHref[id] ?: continue
                if (entries.containsKey(target)) spineList.add(target)
            }
            if (spineList.isNotEmpty()) return spineList
        }

        return entries.keys
            .filter {
                val l = it.lowercase()
                l.endsWith(".xhtml") || l.endsWith(".html") || l.endsWith(".htm")
            }
            .sorted()
    }

    private fun htmlToText(html: String): String {
        var s = html
        s = s.replace(Regex("""<head[\s\S]*?</head>""", RegexOption.IGNORE_CASE), "")
        s = s.replace(Regex("""<script[\s\S]*?</script>""", RegexOption.IGNORE_CASE), "")
        s = s.replace(Regex("""<style[\s\S]*?</style>""", RegexOption.IGNORE_CASE), "")
        s = s.replace(Regex("""<br\s*/?>""", RegexOption.IGNORE_CASE), "\n")
        s = s.replace(Regex("""</(p|div|h[1-6]|li|tr|blockquote)>""", RegexOption.IGNORE_CASE), "\n")
        s = s.replace(Regex("""<[^>]+>"""), "")
        s = decodeEntities(s)
        s = s.replace("\r\n", "\n").replace('\r', '\n')
        s = s.replace(Regex("""[ \t]+\n"""), "\n")
        s = s.replace(Regex("""\n{3,}"""), "\n\n")
        return s
    }

    private fun decodeEntities(input: String): String {
        var s = input
            .replace("&nbsp;", " ")
            .replace("&amp;", "&")
            .replace("&lt;", "<")
            .replace("&gt;", ">")
            .replace("&quot;", "\"")
            .replace("&apos;", "'")
            .replace("&#39;", "'")
        s = Regex("""&#(\d+);""").replace(s) { m ->
            m.groupValues[1].toIntOrNull()?.let { cp ->
                if (cp in 32..0xFFFF) cp.toChar().toString() else ""
            } ?: ""
        }
        s = Regex("""&#x([0-9a-fA-F]+);""").replace(s) { m ->
            m.groupValues[1].toIntOrNull(16)?.let { cp ->
                if (cp in 32..0xFFFF) cp.toChar().toString() else ""
            } ?: ""
        }
        return s
    }
}
