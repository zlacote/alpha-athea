package iatheiya.ayana.engine

import android.content.Context
import android.system.Os
import iatheiya.ayana.util.AyanaLog
import java.io.BufferedInputStream
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.nio.charset.StandardCharsets

/**
 * Extracts the bundled Debian rootfs archive from assets into private app
 * storage on first launch and keeps shell/bridge integration files up to date.
 *
 * Symlinks are preserved verbatim (unprefixed) because libayanart.so resolves
 * them strictly inside the container root via openat2(RESOLVE_IN_ROOT).
 * On-disk permissions follow execution-model section 3.2 (>= 0600 files,
 * >= 0700 directories) so virtual root never loses access under the app UID.
 */
internal class RootfsInstaller(private val context: Context) {

    val rootfsDir: File = File(context.filesDir, "rootfs")

    val containerHomeDir: File = File(rootfsDir, "root")

    val attachmentsDir: File = File(containerHomeDir, ".ayana/attachments")

    private val markerFile: File = File(context.filesDir, MARKER_NAME)

    @Synchronized
    fun ensureReady() {
        if (!markerFile.exists() || !File(rootfsDir, "usr/bin/bash").exists()) {
            val t0 = System.currentTimeMillis()
            AyanaLog.log("rootfs", "extracting Debian rootfs into ${rootfsDir.absolutePath}")
            deleteTree(rootfsDir)
            if (!rootfsDir.mkdirs() && !rootfsDir.isDirectory) {
                throw IOException("cannot create rootfs directory: ${rootfsDir.absolutePath}")
            }
            context.assets.open(ROOTFS_ASSET).use { raw ->
                extractTar(raw, rootfsDir)
            }
            writeTextAtomic(File(rootfsDir, "etc/hosts"), "127.0.0.1 localhost\n::1 localhost\n")
            ensureStandardDirs()
            markerFile.writeText("ok\n")
            AyanaLog.log("rootfs", "extracted rootfs in ${System.currentTimeMillis() - t0} ms")
        } else {
            ensureStandardDirs()
        }
        ensureWorldReadable(File(rootfsDir, "etc/hosts"))
        ensureWorldReadable(File(rootfsDir, "etc/resolv.conf"))
        syncBashrc()
        syncAptSpaceHook()
        syncAyanaCtl()
        syncAndroidBridge()
    }

    fun writeResolvConf(nameserverIp: String) {
        val content = "# Managed by Ayana (Android DnsResolver proxy)\nnameserver $nameserverIp\n"
        writeTextAtomic(File(rootfsDir, "etc/resolv.conf"), content)
    }

    fun writeBridgeEndpoint(port: Int, token: String) {
        val content = "$port\n$token\n"
        writeTextAtomic(File(rootfsDir, "etc/ayana/bridge"), content, MODE_0600)
    }

    private fun ensureStandardDirs() {
        val dirs = listOf(
            File(rootfsDir, "root"),
            attachmentsDir,
            File(rootfsDir, "etc/ayana"),
            File(rootfsDir, "etc/apt/apt.conf.d"),
            File(rootfsDir, "usr/local/bin"),
            File(rootfsDir, "usr/local/libexec"),
            File(rootfsDir, "tmp"),
            File(rootfsDir, "dev/shm"),
            File(rootfsDir, "var/lib/apt/lists/partial"),
            File(rootfsDir, "var/cache/apt/archives/partial"),
        )
        for (dir in dirs) {
            if (!dir.isDirectory) dir.mkdirs()
        }
        runCatching { Os.chmod(File(rootfsDir, "tmp").path, 0x3ff) } // 01777
        runCatching { Os.chmod(File(rootfsDir, "dev/shm").path, 0x3ff) } // 01777
    }

    private fun syncBashrc() {
        val bytes = context.assets.open(BASHRC_ASSET).use { it.readBytes() }
        val target = File(rootfsDir, "etc/ayana/bashrc")
        writeBytesIfChanged(target, bytes, 0x1a4) // 0644
    }

    /**
     * Installs an apt pre-invoke storage guard (execution-model section 6)
     * without modifying any Debian package file.
     */
    /**
     * Installs the in-container /usr/local/bin/ayanactl CLI that talks to the
     * keeper via the generated /proc/ayana/ctl VFD without exposing /.ayana/.
     */
    private fun syncAyanaCtl() {
        val script = (
            "#!/bin/sh\n" +
                "set -eu\n" +
                "CTL=\"/proc/ayana/ctl\"\n" +
                "if [ \$# -eq 0 ] || [ \"\$1\" = \"help\" ] || [ \"\$1\" = \"-h\" ] || [ \"\$1\" = \"--help\" ]; then\n" +
                "  printf 'Usage: ayanactl <command> [args...]\\n'\n" +
                "  printf '  status                    Show keeper, tables, cache, and snapshot telemetry\\n'\n" +
                "  printf '  cache stats               Show persistent patch cache file count and bytes\\n'\n" +
                "  printf '  cache clear               Clear cached .sites files from the hidden cache\\n'\n" +
                "  printf '  snapshot save [full|inc]  Save a container snapshot (default: full)\\n'\n" +
                "  printf '  snapshot list             List saved container snapshots\\n'\n" +
                "  printf '  snapshot verify <gen>     Verify header, RLE, and 64-bit page hashes\\n'\n" +
                "  printf '  snapshot plan <gen>       Show which processes a restore would resume, and why not\\n'\n" +
                "  printf '  snapshot enable|disable   Let new sessions be resumed after the app was killed\\n'\n" +
                "  printf '  snapshot delete <gen|all> Delete a saved snapshot generation or all\\n'\n" +
                "  printf '  pageout                   Ring doorbell pageout across container processes\\n'\n" +
                "  printf '  boundary stop [pid]       Arm stop boundary on container process(es) (skips caller chain)\\n'\n" +
                "  printf '  boundary resume [pid]     Clear stop boundary on container process(es)\\n'\n" +
                "  exit 0\n" +
                "fi\n" +
                "if [ \"\$1\" = \"status\" ] && [ \$# -eq 1 ]; then\n" +
                "  exec cat \"\$CTL\"\n" +
                "fi\n" +
                "cmd=\"\$*\"\n" +
                "exec 3<>\"\$CTL\"\n" +
                "if printf '%s\\n' \"\$cmd\" >&3 2>/dev/null; then\n" +
                "  cat <&3\n" +
                "  exec 3<&-\n" +
                "else\n" +
                "  cat <&3 >&2\n" +
                "  exec 3<&-\n" +
                "  exit 1\n" +
                "fi\n"
            ).toByteArray(StandardCharsets.UTF_8)
        val ctlFile = File(rootfsDir, "usr/local/bin/ayanactl")
        writeBytesIfChanged(ctlFile, script, 0x1ed) // 0755
    }


    /**
     * Installs /usr/local/bin/android to invoke Android system commands and
     * platform probes (`android info`) through the authenticated Android app
     * loopback bridge (with direct execution fallback when no bridge is configured).
     */
    private fun syncAndroidBridge() {
        val script = (
            "#!/bin/bash\n" +
                "set -eu\n" +
                "ANDROID_PATH=\"/system/bin:/system/xbin:/vendor/bin:/product/bin:/system_ext/bin\"\n" +
                "if [ \$# -eq 0 ] || [ \"\$1\" = \"-h\" ] || [ \"\$1\" = \"--help\" ]; then\n" +
                "  printf 'Usage: android <command> [args...]\\n'\n" +
                "  printf '       android info\\n'\n" +
                "  printf '       android --list\\n'\n" +
                "  printf 'Run an Android system command or query Android host info.\\n'\n" +
                "  exit 0\n" +
                "fi\n" +
                "BRIDGE_PORT=\"\${AYANA_BRIDGE_PORT:-}\"\n" +
                "BRIDGE_TOKEN=\"\${AYANA_BRIDGE_TOKEN:-}\"\n" +
                "if [ -z \"\$BRIDGE_PORT\" ] || [ -z \"\$BRIDGE_TOKEN\" ]; then\n" +
                "  if [ -r /etc/ayana/bridge ]; then\n" +
                "    {\n" +
                "      IFS= read -r BRIDGE_PORT || true\n" +
                "      IFS= read -r BRIDGE_TOKEN || true\n" +
                "    } < /etc/ayana/bridge\n" +
                "  fi\n" +
                "fi\n" +
                "if [ -n \"\$BRIDGE_PORT\" ] && [ -n \"\$BRIDGE_TOKEN\" ]; then\n" +
                "  exec 4>&2 2>/dev/null\n" +
                "  if ! exec 3<>/dev/tcp/127.0.0.1/\"\$BRIDGE_PORT\"; then\n" +
                "    exec 2>&4 4>&-\n" +
                "    printf 'android: bridge unavailable on 127.0.0.1:%s\\n' \"\$BRIDGE_PORT\" >&2\n" +
                "    exit 126\n" +
                "  fi\n" +
                "  exec 2>&4 4>&-\n" +
                "  printf 'AYANA-BRIDGE 1 %s\\nCMD %d\\n' \"\$BRIDGE_TOKEN\" \"\$#\" >&3\n" +
                "  for arg in \"\$@\"; do\n" +
                "    printf '%s' \"\$arg\" | base64 -w0 >&3\n" +
                "    printf '\\n' >&3\n" +
                "  done\n" +
                "  rc=1\n" +
                "  got_x=0\n" +
                "  while IFS=' ' read -r tag payload <&3; do\n" +
                "    case \"\$tag\" in\n" +
                "      O)\n" +
                "        if [ -n \"\${payload:-}\" ]; then\n" +
                "          printf '%s' \"\$payload\" | base64 -d\n" +
                "        fi\n" +
                "        ;;\n" +
                "      E)\n" +
                "        if [ -n \"\${payload:-}\" ]; then\n" +
                "          printf '%s' \"\$payload\" | base64 -d >&2\n" +
                "        fi\n" +
                "        ;;\n" +
                "      X)\n" +
                "        rc=\"\${payload:-1}\"\n" +
                "        got_x=1\n" +
                "        break\n" +
                "        ;;\n" +
                "    esac\n" +
                "  done\n" +
                "  exec 3<&-\n" +
                "  if [ \"\$got_x\" -eq 0 ]; then\n" +
                "    printf 'android: bridge closed without result\\n' >&2\n" +
                "    exit 126\n" +
                "  fi\n" +
                "  exit \"\$rc\"\n" +
                "fi\n" +
                "if [ \"\$1\" = \"--list\" ] && [ \$# -eq 1 ]; then\n" +
                "  for d in /system/bin /system/xbin /vendor/bin /product/bin /system_ext/bin; do\n" +
                "    if [ -d \"\$d\" ] && [ -r \"\$d\" ]; then\n" +
                "      for f in \"\$d\"/*; do\n" +
                "        if [ -x \"\$f\" ] && [ ! -d \"\$f\" ]; then\n" +
                "          printf '%s\\n' \"\${f##*/}\"\n" +
                "        fi\n" +
                "      done\n" +
                "    fi\n" +
                "  done | sort -u\n" +
                "  exit 0\n" +
                "fi\n" +
                "cmd=\"\$1\"\n" +
                "shift\n" +
                "target=\"\"\n" +
                "case \"\$cmd\" in\n" +
                "  */*)\n" +
                "    if [ -x \"\$cmd\" ] && [ ! -d \"\$cmd\" ]; then\n" +
                "      target=\"\$cmd\"\n" +
                "    fi\n" +
                "    ;;\n" +
                "  *)\n" +
                "    for d in /system/bin /system/xbin /vendor/bin /product/bin /system_ext/bin; do\n" +
                "      if [ -x \"\$d/\$cmd\" ] && [ ! -d \"\$d/\$cmd\" ]; then\n" +
                "        target=\"\$d/\$cmd\"\n" +
                "        break\n" +
                "      fi\n" +
                "    done\n" +
                "    ;;\n" +
                "esac\n" +
                "if [ -z \"\$target\" ]; then\n" +
                "  printf 'android: %s: not found in %s\\n' \"\$cmd\" \"\$ANDROID_PATH\" >&2\n" +
                "  exit 127\n" +
                "fi\n" +
                "unset LD_LIBRARY_PATH LD_PRELOAD LD_AUDIT\n" +
                "export ANDROID_ROOT=\"/system\" ANDROID_DATA=\"/data\" ANDROID_STORAGE=\"/storage\"\n" +
                "export PATH=\"\$ANDROID_PATH\"\n" +
                "exec \"\$target\" \"\$@\"\n"
            ).toByteArray(StandardCharsets.UTF_8)
        val bridgeFile = File(rootfsDir, "usr/local/bin/android")
        writeBytesIfChanged(bridgeFile, script, 0x1ed) // 0755
    }

    private fun syncAptSpaceHook() {
        val hookScript = (
            "#!/bin/sh\n" +
                "avail_kb=\$(df -Pk / 2>/dev/null | awk 'NR==2 {print \$4}')\n" +
                "if [ -n \"\$avail_kb\" ] && [ \"\$avail_kb\" -lt 65536 ]; then\n" +
                "  echo \"Ayana: low storage (\${avail_kb} KB free); free space before installing packages.\" >&2\n" +
                "  exit 1\n" +
                "fi\n" +
                "exit 0\n"
            ).toByteArray(StandardCharsets.UTF_8)
        val scriptFile = File(rootfsDir, "usr/local/libexec/ayana-space-check")
        writeBytesIfChanged(scriptFile, hookScript, 0x1ed) // 0755

        val conf = "DPkg::Pre-Invoke { \"/usr/local/libexec/ayana-space-check\"; };\n"
            .toByteArray(StandardCharsets.UTF_8)
        val confFile = File(rootfsDir, "etc/apt/apt.conf.d/99ayana-space")
        writeBytesIfChanged(confFile, conf, 0x1a4) // 0644
    }

    private fun writeBytesIfChanged(target: File, bytes: ByteArray, mode: Int) {
        target.parentFile?.mkdirs()
        if (!target.exists() || !target.readBytes().contentEquals(bytes)) {
            val tmp = File(target.parentFile, ".${target.name}.tmp")
            tmp.writeBytes(bytes)
            runCatching { Os.chmod(tmp.path, mode) }
            if (!tmp.renameTo(target)) {
                target.writeBytes(bytes)
                runCatching { Os.chmod(target.path, mode) }
                tmp.delete()
            }
        }
    }

    fun extractTarStream(raw: InputStream, dest: File) {
        extractTar(raw, dest)
    }

    private fun ensureWorldReadable(file: File) {
        if (file.isFile) runCatching { Os.chmod(file.path, MODE_0644) }
    }

    private fun extractTar(raw: InputStream, dest: File) {
        val input = BufferedInputStream(raw, IO_BUFFER_SIZE)
        val header = ByteArray(512)
        val copyBuf = ByteArray(IO_BUFFER_SIZE)
        var longName: String? = null
        var longLink: String? = null
        var paxPath: String? = null
        var paxLink: String? = null

        while (readFully(input, header)) {
            if (isZeroBlock(header)) break

            var name = cstr(header, 0, 100)
            var link = cstr(header, 157, 100)
            if (cstr(header, 257, 5) == "ustar") {
                val prefix = cstr(header, 345, 155)
                if (prefix.isNotEmpty()) name = "$prefix/$name"
            }
            val size = parseOctal(header, 124, 12)
            val mode = parseOctal(header, 100, 8).toInt()
            val type = header[156].toInt().toChar()

            if (type == 'x' || type == 'g' || type == 'L' || type == 'K') {
                val data = ByteArray(size.toInt())
                if (!readFully(input, data)) throw IOException("truncated tar extended header")
                skipBytes(input, pad512(size))
                when (type) {
                    'L' -> longName = cstr(data, 0, data.size)
                    'K' -> longLink = cstr(data, 0, data.size)
                    'x' -> {
                        val parsed = parsePax(data)
                        if (parsed.first != null) paxPath = parsed.first
                        if (parsed.second != null) paxLink = parsed.second
                    }
                }
                continue
            }

            if (paxPath != null) name = paxPath else if (longName != null) name = longName
            if (paxLink != null) link = paxLink else if (longLink != null) link = longLink
            paxPath = null
            paxLink = null
            longName = null
            longLink = null

            val cleanName = sanitizeTarPath(name)
            if (cleanName == null) {
                skipBytes(input, size + pad512(size))
                continue
            }
            if (cleanName.isNotEmpty()) {
                val leafName = cleanName.substringAfterLast('/')
                if (leafName == ".wh..wh..opq" || leafName.startsWith(".wh.")) {
                    val parentDir = if ('/' in cleanName) File(dest, cleanName.substringBeforeLast('/')) else dest
                    val destCanon = runCatching { dest.canonicalPath }.getOrNull()
                    val parentCanon = runCatching { parentDir.canonicalPath }.getOrNull()
                    val safeParent = destCanon != null && parentCanon != null &&
                        (parentCanon == destCanon || parentCanon.startsWith("$destCanon/"))
                    if (safeParent) {
                        if (leafName == ".wh..wh..opq") {
                            parentDir.listFiles()?.forEach { child -> deleteTree(child) }
                        } else {
                            val victimName = leafName.removePrefix(".wh.")
                            if (victimName.isNotEmpty() && victimName != "." && victimName != "..") {
                                deleteTree(File(parentDir, victimName))
                            }
                        }
                    }
                    skipBytes(input, size + pad512(size))
                    continue
                }
            }
            val target = if (cleanName.isEmpty()) dest else File(dest, cleanName)
            val parent = target.parentFile
            if (parent != null && !parent.isDirectory) parent.mkdirs()

            when (type) {
                '5' -> {
                    if (!target.isDirectory && !target.mkdirs()) {
                        throw IOException("mkdir failed: ${target.path}")
                    }
                    runCatching { Os.chmod(target.path, (mode and 0x1ff) or 0x1c0) } // | 0700
                    skipBytes(input, size + pad512(size))
                }
                '2' -> {
                    removeEntry(target)
                    Os.symlink(link, target.path)
                    skipBytes(input, size + pad512(size))
                }
                '1' -> {
                    val cleanLink = sanitizeTarPath(link)
                    if (!cleanLink.isNullOrEmpty()) {
                        val src = File(dest, cleanLink)
                        if (src.isFile) {
                            removeEntry(target)
                            FileInputStream(src).use { srcIn ->
                                FileOutputStream(target).use { dstOut ->
                                    copyStream(srcIn, dstOut, -1L, copyBuf)
                                }
                            }
                            runCatching { Os.chmod(target.path, (mode and 0x1ff) or 0x180) } // | 0600
                        }
                    }
                    skipBytes(input, size + pad512(size))
                }
                '0', '\u0000', '7' -> {
                    if (isSymlink(target)) target.delete()
                    FileOutputStream(target).use { dstOut ->
                        copyStream(input, dstOut, size, copyBuf)
                    }
                    skipBytes(input, pad512(size))
                    runCatching { Os.chmod(target.path, (mode and 0x1ff) or 0x180) } // | 0600
                }
                else -> {
                    skipBytes(input, size + pad512(size))
                }
            }
        }
    }

    private fun removeEntry(file: File) {
        if (isSymlink(file) || file.exists()) file.delete()
    }

    private fun isSymlink(file: File): Boolean =
        runCatching { (Os.lstat(file.path).st_mode and 0xf000) == 0xa000 }.getOrDefault(false)

    private fun deleteTree(root: File) {
        if (!isSymlink(root) && root.isDirectory) {
            val kids = root.listFiles()
            if (kids != null) {
                for (k in kids) deleteTree(k)
            }
        }
        root.delete()
    }

    private fun writeTextAtomic(target: File, text: String, mode: Int = MODE_0644) {
        target.parentFile?.mkdirs()
        val tmp = File(target.parentFile, ".${target.name}.tmp")
        tmp.writeText(text, StandardCharsets.UTF_8)
        runCatching { Os.chmod(tmp.path, mode) }
        if (!tmp.renameTo(target)) {
            target.writeText(text, StandardCharsets.UTF_8)
            runCatching { Os.chmod(target.path, mode) }
            tmp.delete()
        }
    }

    private fun sanitizeTarPath(raw: String): String? {
        var s = raw
        while (s.startsWith("./")) s = s.substring(2)
        while (s.startsWith("/")) s = s.substring(1)
        if (s == ".") s = ""
        while (s.endsWith("/")) s = s.substring(0, s.length - 1)
        if (s.isNotEmpty()) {
            for (part in s.split('/')) {
                if (part == "..") return null
            }
        }
        return s
    }

    private fun parsePax(data: ByteArray): Pair<String?, String?> {
        var path: String? = null
        var link: String? = null
        var i = 0
        while (i < data.size) {
            var sp = i
            while (sp < data.size && data[sp] != ' '.code.toByte()) sp++
            if (sp >= data.size) break
            val len = String(data, i, sp - i, StandardCharsets.US_ASCII).toIntOrNull() ?: break
            if (len <= 0 || i + len > data.size) break
            val recLen = len - (sp + 1 - i) - 1
            if (recLen > 0) {
                val rec = String(data, sp + 1, recLen, StandardCharsets.UTF_8)
                val eq = rec.indexOf('=')
                if (eq > 0) {
                    val key = rec.substring(0, eq)
                    val value = rec.substring(eq + 1)
                    if (key == "path") path = value
                    else if (key == "linkpath") link = value
                }
            }
            i += len
        }
        return path to link
    }

    private fun readFully(input: InputStream, buf: ByteArray): Boolean {
        var off = 0
        while (off < buf.size) {
            val n = input.read(buf, off, buf.size - off)
            if (n < 0) return false
            off += n
        }
        return true
    }

    private fun skipBytes(input: InputStream, count: Long) {
        var rem = count
        while (rem > 0L) {
            val skipped = input.skip(rem)
            if (skipped > 0L) {
                rem -= skipped
            } else {
                if (input.read() < 0) break
                rem--
            }
        }
    }

    private fun copyStream(input: InputStream, output: OutputStream, limit: Long, buf: ByteArray) {
        var rem = limit
        while (rem != 0L) {
            val toRead = if (rem > 0L && rem < buf.size) rem.toInt() else buf.size
            val n = input.read(buf, 0, toRead)
            if (n < 0) break
            output.write(buf, 0, n)
            if (rem > 0L) rem -= n.toLong()
        }
    }

    private fun isZeroBlock(buf: ByteArray): Boolean {
        for (b in buf) if (b != 0.toByte()) return false
        return true
    }

    private fun cstr(buf: ByteArray, off: Int, len: Int): String {
        var end = off
        val max = (off + len).coerceAtMost(buf.size)
        while (end < max && buf[end] != 0.toByte()) end++
        return String(buf, off, end - off, StandardCharsets.UTF_8)
    }

    private fun parseOctal(buf: ByteArray, off: Int, len: Int): Long {
        if (off < buf.size && (buf[off].toInt() and 0x80) != 0) {
            var v = 0L
            for (i in 1 until len) v = (v shl 8) or (buf[off + i].toLong() and 0xffL)
            return v
        }
        var v = 0L
        val end = (off + len).coerceAtMost(buf.size)
        for (i in off until end) {
            val c = buf[i].toInt().toChar()
            if (c in '0'..'7') v = (v shl 3) + (c - '0')
            else if (v != 0L) break
        }
        return v
    }

    private fun pad512(size: Long): Long = (512L - (size and 511L)) and 511L

    private companion object {
        const val ROOTFS_ASSET = "rootfs.tar"
        const val BASHRC_ASSET = "ayana-bashrc"
        const val MARKER_NAME = "rootfs-trixie-v1.ok"
        const val IO_BUFFER_SIZE = 65536
        const val MODE_0644 = 0x1a4
        const val MODE_0600 = 0x180
    }
}
