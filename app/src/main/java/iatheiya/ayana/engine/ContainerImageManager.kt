package iatheiya.ayana.engine

import iatheiya.ayana.util.AyanaLog
import iatheiya.ayana.util.writeTextAtomic
import java.io.BufferedInputStream
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.io.IOException
import java.io.InputStream
import java.net.HttpURLConnection
import java.net.URL
import java.net.URLEncoder
import java.security.MessageDigest
import java.util.zip.GZIPInputStream
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive

/** Parsed OCI image reference (e.g. `debian:trixie-slim` or `ghcr.io/org/app:1.0`). */
internal data class OciImageRef(
    val registry: String,
    val repository: String,
    val tag: String,
) {
    val canonical: String get() = "$registry/$repository:$tag"

    companion object {
        const val DEFAULT_REGISTRY = "registry-1.docker.io"

        fun parse(raw: String): OciImageRef? {
            val trimmed = raw.trim()
            if (trimmed.isEmpty() || trimmed.any { it.isWhitespace() }) return null

            val lastSlash = trimmed.lastIndexOf('/')
            val lastColon = trimmed.lastIndexOf(':')
            val hasTag = lastColon > lastSlash
            val namePart = if (hasTag) trimmed.substring(0, lastColon) else trimmed
            val tag = if (hasTag) trimmed.substring(lastColon + 1) else "latest"
            if (namePart.isEmpty() || tag.isEmpty()) return null

            val firstSlash = namePart.indexOf('/')
            val registry: String
            val repo: String
            if (firstSlash < 0) {
                registry = DEFAULT_REGISTRY
                repo = "library/$namePart"
            } else {
                val firstComp = namePart.substring(0, firstSlash)
                if ('.' in firstComp || ':' in firstComp || firstComp == "localhost") {
                    registry = firstComp
                    repo = namePart.substring(firstSlash + 1)
                } else {
                    registry = DEFAULT_REGISTRY
                    repo = namePart
                }
            }
            if (repo.isEmpty() || ".." in repo) return null
            return OciImageRef(registry = registry, repository = repo, tag = tag)
        }
    }
}

/** Parsed HTTP `WWW-Authenticate: Bearer ...` challenge from an OCI registry. */
internal data class BearerChallenge(
    val realm: String,
    val service: String?,
    val scope: String?,
)

@Serializable
internal data class InstalledImage(
    val id: String,
    val reference: String,
    val architecture: String = "arm64",
    val digest: String = "",
    val rootfsPath: String,
    val installedAtMs: Long = 0L,
    val bundled: Boolean = false,
)

@Serializable
internal data class ContainerImageIndex(
    val activeId: String? = null,
    val items: List<InstalledImage> = emptyList(),
)

/**
 * Manages installed container rootfs images and pulls arm64 OCI images from
 * OCI Distribution v2 registries (Docker Hub, GHCR, Quay) with universal Bearer
 * challenge auth, cross-host redirect auth stripping, and strict SHA-256 layer
 * verification (execution-model sections 6 & 7).
 */
internal class ContainerImageManager(private val imagesDir: File) {

    private val json = Json { ignoreUnknownKeys = true; prettyPrint = true }
    private val indexFile: File get() = File(imagesDir, "manifest.json")

    fun loadIndex(): ContainerImageIndex {
        if (!indexFile.isFile) return ContainerImageIndex()
        val raw = runCatching { indexFile.readText() }.getOrNull() ?: return ContainerImageIndex()
        return try {
            json.decodeFromString(ContainerImageIndex.serializer(), raw)
        } catch (e: Exception) {
            val backup = File(imagesDir, "manifest.json.corrupt")
            runCatching { indexFile.copyTo(backup, overwrite = true) }
            AyanaLog.error("images", "corrupt image manifest backed up to ${backup.name}", e)
            ContainerImageIndex()
        }
    }

    fun saveIndex(index: ContainerImageIndex) {
        imagesDir.mkdirs()
        indexFile.writeTextAtomic(json.encodeToString(ContainerImageIndex.serializer(), index))
    }

    /** Records the bundled default Debian rootfs if the catalog does not list it yet. */
    fun ensureBundledRegistered(rootfsDir: File, nowMs: Long = System.currentTimeMillis()): ContainerImageIndex {
        val current = loadIndex()
        val existing = current.items.firstOrNull { it.id == DEFAULT_IMAGE_ID }
        if (existing != null && existing.rootfsPath == rootfsDir.absolutePath) {
            return current
        }
        val entry = InstalledImage(
            id = DEFAULT_IMAGE_ID,
            reference = DEFAULT_IMAGE_REF,
            architecture = "arm64",
            rootfsPath = rootfsDir.absolutePath,
            installedAtMs = nowMs,
            bundled = true,
        )
        val updated = current.items.filterNot { it.id == DEFAULT_IMAGE_ID } + entry
        val next = current.copy(
            activeId = current.activeId ?: DEFAULT_IMAGE_ID,
            items = updated,
        )
        saveIndex(next)
        return next
    }

    fun activeImage(): InstalledImage? {
        val idx = loadIndex()
        val target = idx.activeId ?: return idx.items.firstOrNull()
        return idx.items.firstOrNull { it.id == target } ?: idx.items.firstOrNull()
    }

    fun setActiveImage(imageId: String): Boolean {
        val idx = loadIndex()
        if (idx.items.none { it.id == imageId }) return false
        saveIndex(idx.copy(activeId = imageId))
        return true
    }

    fun removeImage(imageId: String): Boolean {
        val idx = loadIndex()
        val target = idx.items.firstOrNull { it.id == imageId } ?: return false
        if (target.bundled) return false
        File(target.rootfsPath).deleteRecursively()
        val remaining = idx.items.filterNot { it.id == imageId }
        val nextActive = if (idx.activeId == imageId) remaining.firstOrNull()?.id else idx.activeId
        saveIndex(ContainerImageIndex(activeId = nextActive, items = remaining))
        return true
    }

    /**
     * Pulls an arm64 OCI image by reference, verifies each layer's SHA-256
     * digest, and extracts layers into [destRootfs] using [extractTar].
     */
    fun pullOciImage(
        rawReference: String,
        destRootfs: File,
        extractTar: (InputStream, File) -> Unit,
        onProgress: (String) -> Unit = {},
    ): InstalledImage {
        val ref = OciImageRef.parse(rawReference)
            ?: throw IllegalArgumentException("invalid OCI image reference: $rawReference")
        onProgress("Resolving ${ref.canonical}")
        val tokenHolder = arrayOf<String?>(null)
        val manifestObj = fetchArm64Manifest(ref, tokenHolder)
        val layers = extractLayerDigests(manifestObj)
        if (layers.isEmpty()) throw IOException("no layers in OCI manifest for ${ref.canonical}")

        destRootfs.mkdirs()
        val tmpDir = File(imagesDir, ".pull-tmp").apply { mkdirs() }
        try {
            for ((index, layer) in layers.withIndex()) {
                onProgress("Downloading layer ${index + 1}/${layers.size}")
                val blobFile = File(tmpDir, "layer_$index.blob")
                downloadAndVerifyBlob(ref, tokenHolder, layer.first, blobFile)
                onProgress("Extracting layer ${index + 1}/${layers.size}")
                FileInputStream(blobFile).use { fis ->
                    val bis = BufferedInputStream(fis, 65536)
                    val stream: InputStream = if (isGzipStream(bis)) GZIPInputStream(bis) else bis
                    extractTar(stream, destRootfs)
                }
                blobFile.delete()
            }
        } finally {
            tmpDir.deleteRecursively()
        }

        val id = sanitizeImageId("${ref.repository}_${ref.tag}")
        val installed = InstalledImage(
            id = id,
            reference = rawReference.trim(),
            architecture = "arm64",
            digest = layers.last().first,
            rootfsPath = destRootfs.absolutePath,
            installedAtMs = System.currentTimeMillis(),
            bundled = false,
        )
        val cur = loadIndex()
        saveIndex(cur.copy(items = cur.items.filterNot { it.id == id } + installed))
        AyanaLog.log("images", "installed OCI image ${ref.canonical} into ${destRootfs.absolutePath}")
        return installed
    }

    private fun fetchArm64Manifest(ref: OciImageRef, tokenHolder: Array<String?>): JsonObject {
        val accept = listOf(
            "application/vnd.oci.image.index.v1+json",
            "application/vnd.docker.distribution.manifest.list.v2+json",
            "application/vnd.oci.image.manifest.v1+json",
            "application/vnd.docker.distribution.manifest.v2+json",
        ).joinToString(", ")
        val url = "https://${ref.registry}/v2/${ref.repository}/manifests/${ref.tag}"
        val root = json.parseToJsonElement(httpGetTextWithAuth(url, tokenHolder, accept)).jsonObject
        val manifests = root["manifests"] as? JsonArray ?: return root
        val arm64Digest = manifests.firstNotNullOfOrNull { el ->
            val m = el.jsonObject
            val plat = m["platform"]?.jsonObject
            val os = plat?.get("os")?.jsonPrimitive?.contentOrNull
            val arch = plat?.get("architecture")?.jsonPrimitive?.contentOrNull
            if (os == "linux" && arch == "arm64") m["digest"]?.jsonPrimitive?.contentOrNull else null
        } ?: throw IOException("no linux/arm64 manifest found for ${ref.canonical}")

        val subUrl = "https://${ref.registry}/v2/${ref.repository}/manifests/$arm64Digest"
        val subAccept = "application/vnd.oci.image.manifest.v1+json, application/vnd.docker.distribution.manifest.v2+json"
        return json.parseToJsonElement(httpGetTextWithAuth(subUrl, tokenHolder, subAccept)).jsonObject
    }

    private fun extractLayerDigests(manifest: JsonObject): List<Pair<String, String>> {
        val layers = manifest["layers"]?.jsonArray ?: return emptyList()
        return layers.mapNotNull { el ->
            val obj = el.jsonObject
            val digest = obj["digest"]?.jsonPrimitive?.contentOrNull ?: return@mapNotNull null
            val mediaType = obj["mediaType"]?.jsonPrimitive?.contentOrNull ?: ""
            digest to mediaType
        }
    }

    private fun downloadAndVerifyBlob(
        ref: OciImageRef,
        tokenHolder: Array<String?>,
        expectedDigest: String,
        target: File,
    ) {
        if (!isValidSha256Digest(expectedDigest)) {
            throw IOException("unsupported or invalid layer digest: $expectedDigest")
        }
        val url = "https://${ref.registry}/v2/${ref.repository}/blobs/$expectedDigest"
        val conn = openAuthorizedConnection(url, tokenHolder, "*/*")
        try {
            val code = conn.responseCode
            if (code !in 200..299) throw IOException("blob HTTP $code for $expectedDigest")
            val sha = MessageDigest.getInstance("SHA-256")
            val buf = ByteArray(65536)
            conn.inputStream.use { input ->
                FileOutputStream(target).use { out ->
                    while (true) {
                        val n = input.read(buf)
                        if (n < 0) break
                        sha.update(buf, 0, n)
                        out.write(buf, 0, n)
                    }
                }
            }
            val actual = "sha256:" + sha.digest().joinToString("") { "%02x".format(it) }
            if (actual != expectedDigest) {
                target.delete()
                throw IOException("digest mismatch: expected $expectedDigest, got $actual")
            }
        } finally {
            conn.disconnect()
        }
    }

    private fun httpGetTextWithAuth(url: String, tokenHolder: Array<String?>, accept: String): String {
        val conn = openAuthorizedConnection(url, tokenHolder, accept)
        return try {
            val code = conn.responseCode
            if (code !in 200..299) throw IOException("HTTP $code for $url")
            conn.inputStream.bufferedReader().use { it.readText() }
        } finally {
            conn.disconnect()
        }
    }

    private fun openAuthorizedConnection(
        initialUrl: String,
        tokenHolder: Array<String?>,
        accept: String,
    ): HttpURLConnection {
        var authRetried = false
        while (true) {
            val conn = openFollowingRedirects(initialUrl, tokenHolder[0], accept)
            val code = conn.responseCode
            if (code == 401 && !authRetried) {
                val hdr = conn.getHeaderField("WWW-Authenticate")
                conn.disconnect()
                val challenge = hdr?.let { parseBearerChallenge(it) }
                    ?: throw IOException("HTTP 401 without supported Bearer challenge for $initialUrl")
                tokenHolder[0] = requestBearerToken(challenge)
                authRetried = true
                continue
            }
            return conn
        }
    }

    private fun openFollowingRedirects(
        startUrl: String,
        token: String?,
        accept: String,
    ): HttpURLConnection {
        val originHost = URL(startUrl).host
        var currentUrl = startUrl
        for (hop in 0 until MAX_REDIRECTS) {
            val u = URL(currentUrl)
            val sendAuth = token != null && u.host.equals(originHost, ignoreCase = true)
            val conn = u.openConnection() as HttpURLConnection
            conn.connectTimeout = HTTP_TIMEOUT_MS
            conn.readTimeout = HTTP_TIMEOUT_MS
            conn.instanceFollowRedirects = false
            conn.setRequestProperty("Accept", accept)
            if (sendAuth) {
                conn.setRequestProperty("Authorization", "Bearer $token")
            }
            val code = conn.responseCode
            if (code in 301..303 || code == 307 || code == 308) {
                val loc = conn.getHeaderField("Location")
                conn.disconnect()
                if (loc.isNullOrBlank()) throw IOException("HTTP $code redirect without Location")
                currentUrl = URL(u, loc).toString()
                continue
            }
            return conn
        }
        throw IOException("too many redirects for $startUrl")
    }

    private fun requestBearerToken(challenge: BearerChallenge): String {
        val params = ArrayList<String>(2)
        if (!challenge.service.isNullOrEmpty()) {
            params.add("service=${URLEncoder.encode(challenge.service, "UTF-8")}")
        }
        if (!challenge.scope.isNullOrEmpty()) {
            params.add("scope=${URLEncoder.encode(challenge.scope, "UTF-8")}")
        }
        val sep = if ('?' in challenge.realm) "&" else "?"
        val authUrl = if (params.isEmpty()) challenge.realm else "${challenge.realm}$sep${params.joinToString("&")}"
        val conn = openFollowingRedirects(authUrl, null, "application/json")
        val body = try {
            val code = conn.responseCode
            if (code !in 200..299) throw IOException("token endpoint HTTP $code")
            conn.inputStream.bufferedReader().use { it.readText() }
        } finally {
            conn.disconnect()
        }
        val obj = json.parseToJsonElement(body).jsonObject
        return obj["token"]?.jsonPrimitive?.contentOrNull
            ?: obj["access_token"]?.jsonPrimitive?.contentOrNull
            ?: throw IOException("missing token in OCI auth response")
    }

    private fun isGzipStream(stream: BufferedInputStream): Boolean {
        stream.mark(2)
        val b0 = stream.read()
        val b1 = stream.read()
        stream.reset()
        return b0 == 0x1f && b1 == 0x8b
    }

    private fun sanitizeImageId(raw: String): String =
        raw.replace(Regex("[^A-Za-z0-9._-]"), "_").trim('_').ifEmpty { "image" }

    companion object {
        const val DEFAULT_IMAGE_ID = "debian-trixie-slim"
        const val DEFAULT_IMAGE_REF = "debian:trixie-slim"
        private const val HTTP_TIMEOUT_MS = 15_000
        private const val MAX_REDIRECTS = 6

        fun isValidSha256Digest(digest: String): Boolean {
            if (!digest.startsWith("sha256:") || digest.length != 71) return false
            for (i in 7 until 71) {
                val c = digest[i]
                if (c !in '0'..'9' && c !in 'a'..'f' && c !in 'A'..'F') return false
            }
            return true
        }

        /** Parses `Bearer realm="...",service="...",scope="..."` headers (RFC 6750 / RFC 7235). */
        fun parseBearerChallenge(header: String): BearerChallenge? {
            val trimmed = header.trim()
            if (!trimmed.startsWith("Bearer ", ignoreCase = true)) return null
            val body = trimmed.substring(7)
            val attrs = HashMap<String, String>()
            val regex = Regex("([A-Za-z0-9_-]+)=(?:\"([^\"]*)\"|([^,\\s]+))")
            for (m in regex.findAll(body)) {
                val v = m.groupValues[2].ifEmpty { m.groupValues[3] }
                attrs[m.groupValues[1].lowercase()] = v
            }
            val realm = attrs["realm"]?.takeIf { it.startsWith("https://") } ?: return null
            return BearerChallenge(
                realm = realm,
                service = attrs["service"],
                scope = attrs["scope"],
            )
        }
    }
}
