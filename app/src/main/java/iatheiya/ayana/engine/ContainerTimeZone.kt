package iatheiya.ayana.engine

import java.io.File
import java.io.RandomAccessFile
import java.nio.file.Files
import java.nio.file.Path
import java.nio.file.Paths

/**
 * Keeps the clock of the container in the phone's time zone. A zone the user has chosen in the
 * container is left alone: [setFile] remembers what was set from here, and only that is replaced.
 *
 * The rules come from the container's own zoneinfo. A name it does not know (Android still uses some
 * old ones) is taken from Android's bundle, which has the same files one after another.
 */
internal class ContainerTimeZone(
    private val rootfs: File,
    private val setFile: File,
    private val bundles: List<String> = ANDROID_BUNDLES,
) {
    fun follow(zone: String) {
        if (!ZONE_NAME.matches(zone)) return
        val link = File(rootfs, "etc/localtime").toPath()
        val name = File(rootfs, "etc/timezone")
        val before = runCatching { setFile.readText().trim() }.getOrDefault(IMAGE_ZONE)
        if (!isZone(link, before) || (name.isFile && name.readText().trim() != before)) return

        val next = Files.createTempFile(link.parent, ".localtime", null)
        Files.delete(next)
        if (File(rootfs, "$ZONEINFO/$zone").isFile) {
            Files.createSymbolicLink(next, Paths.get("/$ZONEINFO/$zone"))
        } else {
            next.toFile().writeBytes(fromAndroid(zone) ?: return)
        }
        if (!next.toFile().renameTo(link.toFile())) {
            Files.deleteIfExists(next)
            return
        }
        writeWhole(name, "$zone\n")
        writeWhole(setFile, "$zone\n")
    }

    /** Whoever reads the file sees the old text or the new one, never a part. */
    private fun writeWhole(file: File, text: String) {
        val next = File(file.path + ".next")
        next.writeText(text)
        if (!next.renameTo(file)) next.delete()
    }

    private fun isZone(link: Path, zone: String): Boolean = when {
        Files.isSymbolicLink(link) -> zoneOf(Files.readSymbolicLink(link)) == zone
        Files.isRegularFile(link) -> fromAndroid(zone)?.contentEquals(Files.readAllBytes(link)) == true
        else -> true
    }

    /** The zone a link in etc names, written from the root or from there (`../usr/share/...`). */
    private fun zoneOf(target: Path): String? {
        val whole = Paths.get("/etc").resolve(target).normalize().toString()
        return whole.removePrefix("/$ZONEINFO/").takeIf { it != whole }
    }

    /** Header: "tzdata" and the version, 12 bytes, then where the index, the data and the end of the index are. */
    private fun fromAndroid(zone: String): ByteArray? {
        for (path in bundles) {
            val found = runCatching {
                RandomAccessFile(path, "r").use { f ->
                    val mark = ByteArray(MARK.length).also(f::readFully)
                    if (String(mark, Charsets.US_ASCII) != MARK) return@use null
                    f.seek(12)
                    val index = f.readInt()
                    val data = f.readInt()
                    val entry = ByteArray(NAME_BYTES)
                    var at = index
                    while (at + NAME_BYTES + 12 <= data) {
                        f.seek(at.toLong())
                        f.readFully(entry)
                        val start = f.readInt()
                        val length = f.readInt()
                        if (String(entry, Charsets.US_ASCII).trimEnd('\u0000') == zone) {
                            if (start < 0 || length <= 0 || data.toLong() + start + length > f.length()) return@use null
                            f.seek(data.toLong() + start)
                            return@use ByteArray(length).also(f::readFully)
                        }
                        at += NAME_BYTES + 12
                    }
                    null
                }
            }.getOrNull()
            if (found != null) return found
        }
        return null
    }

    companion object {
        private const val ZONEINFO = "usr/share/zoneinfo"
        private const val IMAGE_ZONE = "Etc/UTC"
        private const val NAME_BYTES = 40
        private const val MARK = "tzdata"
        private val ZONE_NAME = Regex("[A-Za-z0-9+_-]+(/[A-Za-z0-9+_-]+){0,2}")

        val ANDROID_BUNDLES: List<String> =
            (9 downTo 1).map { "/apex/com.android.tzdata/etc/tz/versioned/$it/tzdata" } +
                "/apex/com.android.tzdata/etc/tz/tzdata" + "/system/usr/share/zoneinfo/tzdata"
    }
}
