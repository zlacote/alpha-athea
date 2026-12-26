package iatheiya.ayana.engine

import android.content.Context
import android.system.Os
import iatheiya.ayana.BuildConfig
import iatheiya.ayana.util.AyanaLog
import java.io.BufferedInputStream
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.charset.StandardCharsets
import java.nio.file.Files
import java.nio.file.Paths
import java.util.TimeZone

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

    private val timeZone = ContainerTimeZone(rootfsDir, File(context.filesDir, "container-zone"))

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
            markerFile.writeText(MARKER_DONE)
            AyanaLog.log("rootfs", "extracted rootfs in ${System.currentTimeMillis() - t0} ms")
        } else {
            ensureStandardDirs()
            if (markerFile.readText() != MARKER_DONE) { // unpacked by a version that forgot owners and setuid
                runCatching { context.assets.open(ROOTFS_ASSET).use { extractTar(it, rootfsDir, onlyAccess = true) } }
                    .onSuccess { markerFile.writeText(MARKER_DONE) }
                    .onFailure { AyanaLog.log("rootfs", "owners of files not restored: ${it.message}") }
            }
        }
        ensureWorldReadable(File(rootfsDir, "etc/hosts"))
        ensureWorldReadable(File(rootfsDir, "etc/resolv.conf"))
        syncAyanaFiles()
        runCatching { timeZone.follow(TimeZone.getDefault().id) }
            .onFailure { AyanaLog.log("rootfs", "time zone not set: ${it.message}") }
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
            File(rootfsDir, "var/lib/apt/lists/partial"),
            File(rootfsDir, "var/cache/apt/archives/partial"),
        )
        for (dir in dirs) {
            makeDirs(dir)
        }
        runCatching { Os.chmod(File(rootfsDir, "tmp").path, 0x3ff) } // 01777
    }

    /** The files Ayana adds to the container, each kept as the app has it. */
    private fun syncAyanaFiles() {
        for ((asset, path, mode) in AYANA_FILES) {
            val bytes = context.assets.open(asset).use { it.readBytes() }
            writeBytesIfChanged(File(rootfsDir, path), bytes, mode)
        }
        writeBytesIfChanged(File(rootfsDir, "etc/ayana/version"), "${BuildConfig.VERSION_NAME}\n".toByteArray(), MODE_0644)
        val apt = "DPkg::Pre-Invoke { \"/usr/local/libexec/ayana-space-check\"; };\n" +
            "APT::Update::Pre-Invoke { \"/usr/local/libexec/ayana-apt-lists\"; };\n"
        writeBytesIfChanged(File(rootfsDir, "etc/apt/apt.conf.d/99ayana"), apt.toByteArray(), MODE_0644)
        // The names programs look for; a file of the user's own by that name stays.
        for (name in OTHER_NAMES) {
            val link = File(rootfsDir, "usr/local/bin/$name").toPath()
            runCatching { Files.createSymbolicLink(link, Paths.get("ayana")) }
        }
        // What earlier versions added under other names. A file of the user's own by that name stays.
        for ((path, mark) in FORMER_FILES) {
            val file = File(rootfsDir, path)
            if (file.isFile && runCatching { mark in file.readText() }.getOrDefault(false)) file.delete()
        }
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

    /** With [onlyAccess] nothing is unpacked: files that are there get the owner and mode that were not kept. */
    private fun extractTar(raw: InputStream, dest: File, onlyAccess: Boolean = false) {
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
            val uid = parseOctal(header, 108, 8).toInt()
            val gid = parseOctal(header, 116, 8).toInt()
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
            if (onlyAccess) {
                val isDir = type == '5'
                if (isDir || type == '0' || type == '\u0000' || type == '1') addAccess(target, mode, uid, gid, isDir)
                skipBytes(input, size + pad512(size))
                continue
            }
            val parent = target.parentFile
            if (parent != null) makeDirs(parent)

            when (type) {
                '5' -> {
                    if (!target.isDirectory && !target.mkdirs()) {
                        throw IOException("mkdir failed: ${target.path}")
                    }
                    setAccess(target, mode, uid, gid, isDir = true)
                    skipBytes(input, size + pad512(size))
                }
                '2' -> {
                    removeEntry(target)
                    // The kernel follows links by itself: none may lead into Ayana's own folder.
                    if (".ayana" !in link.split('/')) Os.symlink(link, target.path)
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
                            setAccess(target, mode, uid, gid, isDir = false)
                        }
                    }
                    skipBytes(input, size + pad512(size))
                }
                '0', '\u0000', '7' -> {
                    removeEntry(target)
                    FileOutputStream(target).use { dstOut ->
                        copyStream(input, dstOut, size, copyBuf)
                    }
                    skipBytes(input, pad512(size))
                    setAccess(target, mode, uid, gid, isDir = false)
                }
                else -> {
                    skipBytes(input, size + pad512(size))
                }
            }
        }
    }

    /** Directories that anybody in the container may enter; Android would close them to all but the app. */
    private fun makeDirs(dir: File) {
        if (dir.isDirectory) return
        dir.parentFile?.let { makeDirs(it) }
        if (dir.mkdir()) runCatching { Os.chmod(dir.path, 0x1ed) } // 0755
    }

    /** The mode of a file, and what the disk cannot say about it, the way the runtime notes it down. */
    private fun setAccess(file: File, mode: Int, uid: Int, gid: Int, isDir: Boolean) {
        runCatching { Os.chmod(file.path, (mode and 0x1ff) or if (isDir) 0x1c0 else 0x180) } // | 0700 or 0600
        val record = accessRecord(mode, uid, gid, isDir)
        if (record != null) {
            runCatching { Os.setxattr(file.path, ACCESS_RECORD, record, 0) }
                .onFailure { AyanaLog.log("rootfs", "owner of ${file.name} not kept: ${it.message}") }
        } else {
            runCatching { Os.removexattr(file.path, ACCESS_RECORD) }
        }
    }

    private fun addAccess(file: File, mode: Int, uid: Int, gid: Int, isDir: Boolean) {
        val record = accessRecord(mode, uid, gid, isDir) ?: return
        val type = runCatching { Os.lstat(file.path).st_mode and 0xf000 }.getOrDefault(0)
        if (type != if (isDir) 0x4000 else 0x8000) return
        if (runCatching { Os.getxattr(file.path, ACCESS_RECORD) }.isFailure) {
            runCatching { Os.setxattr(file.path, ACCESS_RECORD, record, 0) }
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

    internal companion object {
        /** Owner and mode as `struct ayana_xattr_meta` of the runtime has them; null when the disk says it all. */
        fun accessRecord(mode: Int, uid: Int, gid: Int, isDir: Boolean): ByteArray? {
            val all = mode and 0xfff
            val onDisk = (all and 0x1ff) or if (isDir) 0x1c0 else 0x180
            if (uid == 0 && gid == 0 && all == onDisk) return null
            return ByteBuffer.allocate(32).order(ByteOrder.LITTLE_ENDIAN)
                .putInt(0x41594d44).putInt(7).putInt(uid).putInt(gid).putInt(all).array()
        }

        private const val ACCESS_RECORD = "user.ayana.meta"
        private const val MARKER_DONE = "ok access\n"
        const val ROOTFS_ASSET = "rootfs.tar"
        const val MARKER_NAME = "rootfs-trixie-v1.ok"
        const val IO_BUFFER_SIZE = 65536
        const val MODE_0644 = 0x1a4
        const val MODE_0600 = 0x180
        const val MODE_0755 = 0x1ed

        /** Asset, place in the container, and rights. */
        val AYANA_FILES = listOf(
            Triple("ayana-bashrc", "etc/ayana/bashrc", MODE_0644),
            Triple("ayana", "usr/local/bin/ayana", MODE_0755),
            Triple("ayana-space-check", "usr/local/libexec/ayana-space-check", MODE_0755),
            Triple("ayana-apt-lists", "usr/local/libexec/ayana-apt-lists", MODE_0755),
        )

        /** What the command `ayana` answers to besides its own name: how Linux programs reach a clipboard and so on. */
        val OTHER_NAMES = listOf("xclip", "xdg-open", "notify-send")

        /** Place, and words only Ayana's own file has. */
        val FORMER_FILES = listOf(
            "usr/local/bin/ayanactl" to "/proc/ayana/ctl",
            "usr/local/bin/android" to "AYANA-BRIDGE",
            "etc/apt/apt.conf.d/99ayana-space" to "ayana-space-check",
        )
    }
}
