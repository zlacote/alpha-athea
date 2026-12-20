package iatheiya.ayana.engine

import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class ContainerImageManagerTest {

    @get:Rule
    val tmp = TemporaryFolder()

    @Test
    fun `OciImageRef parses official, user, and custom registry references`() {
        val deb = OciImageRef.parse("debian:trixie-slim")
        assertNotNull(deb)
        assertEquals("registry-1.docker.io", deb!!.registry)
        assertEquals("library/debian", deb.repository)
        assertEquals("trixie-slim", deb.tag)

        val alp = OciImageRef.parse("alpine")
        assertNotNull(alp)
        assertEquals("library/alpine", alp!!.repository)
        assertEquals("latest", alp.tag)

        val ghcr = OciImageRef.parse("ghcr.io/iatheiya/dev:1.2")
        assertNotNull(ghcr)
        assertEquals("ghcr.io", ghcr!!.registry)
        assertEquals("iatheiya/dev", ghcr.repository)
        assertEquals("1.2", ghcr.tag)
    }

    @Test
    fun `OciImageRef rejects blank or traversal references`() {
        assertNull(OciImageRef.parse(""))
        assertNull(OciImageRef.parse("   "))
        assertNull(OciImageRef.parse("debian/../../etc:latest"))
        assertNull(OciImageRef.parse("debian:"))
    }

    @Test
    fun `parseBearerChallenge parses Docker Hub and GHCR WWW-Authenticate headers`() {
        val docker = ContainerImageManager.parseBearerChallenge(
            "Bearer realm=\"https://auth.docker.io/token\",service=\"registry.docker.io\",scope=\"repository:library/debian:pull\"",
        )
        assertNotNull(docker)
        assertEquals("https://auth.docker.io/token", docker!!.realm)
        assertEquals("registry.docker.io", docker.service)
        assertEquals("repository:library/debian:pull", docker.scope)

        val ghcr = ContainerImageManager.parseBearerChallenge(
            "Bearer realm=\"https://ghcr.io/token\",service=\"ghcr.io\",scope=\"repository:iatheiya/dev:pull\"",
        )
        assertNotNull(ghcr)
        assertEquals("https://ghcr.io/token", ghcr!!.realm)

        val unquoted = ContainerImageManager.parseBearerChallenge(
            "Bearer realm=https://quay.io/v2/auth,service=quay.io,scope=repository:org/app:pull",
        )
        assertNotNull(unquoted)
        assertEquals("https://quay.io/v2/auth", unquoted!!.realm)
        assertEquals("quay.io", unquoted.service)

        assertNull(ContainerImageManager.parseBearerChallenge("Basic realm=\"test\""))
        assertNull(ContainerImageManager.parseBearerChallenge("Bearer realm=\"http://insecure.local/token\""))
    }

    @Test
    fun `isValidSha256Digest enforces prefix, length, and hex characters`() {
        assertTrue(ContainerImageManager.isValidSha256Digest("sha256:" + "0123456789abcdef".repeat(4)))
        assertFalse(ContainerImageManager.isValidSha256Digest("sha512:" + "a".repeat(64)))
        assertFalse(ContainerImageManager.isValidSha256Digest("sha256:" + "g".repeat(64)))
        assertFalse(ContainerImageManager.isValidSha256Digest("sha256:short"))
    }

    @Test
    fun `corrupt manifest is backed up instead of silently lost`() {
        val imagesDir = tmp.newFolder("images-corrupt")
        File(imagesDir, "manifest.json").writeText("{not valid json")
        val mgr = ContainerImageManager(imagesDir)

        val idx = mgr.loadIndex()
        assertTrue(idx.items.isEmpty())
        val backup = File(imagesDir, "manifest.json.corrupt")
        assertTrue(backup.isFile)
        assertEquals("{not valid json", backup.readText())
    }

    @Test
    fun `image catalog registers bundled rootfs, switches active, and protects bundled delete`() {
        val imagesDir = tmp.newFolder("images")
        val rootfsDir = tmp.newFolder("rootfs")
        val mgr = ContainerImageManager(imagesDir)

        val idx1 = mgr.ensureBundledRegistered(rootfsDir, nowMs = 1000L)
        assertEquals(ContainerImageManager.DEFAULT_IMAGE_ID, idx1.activeId)
        assertEquals(1, idx1.items.size)
        assertTrue(idx1.items.single().bundled)
        assertFalse(mgr.removeImage(ContainerImageManager.DEFAULT_IMAGE_ID))

        val extraRoot = tmp.newFolder("alpine-root")
        File(extraRoot, "marker").writeText("ok")
        val custom = InstalledImage(
            id = "alpine-latest",
            reference = "alpine:latest",
            rootfsPath = extraRoot.absolutePath,
            installedAtMs = 2000L,
            bundled = false,
        )
        mgr.saveIndex(idx1.copy(items = idx1.items + custom))
        assertTrue(mgr.setActiveImage("alpine-latest"))
        assertEquals("alpine-latest", mgr.activeImage()?.id)

        assertTrue(mgr.removeImage("alpine-latest"))
        assertFalse(extraRoot.exists())
        assertEquals(ContainerImageManager.DEFAULT_IMAGE_ID, mgr.activeImage()?.id)
    }
}
