package iatheiya.ayana.engine

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class DnsPacketHelperTest {

    private fun buildQuery(vararg labels: String, qtype: Int = 1, qclass: Int = 1): ByteArray {
        val out = ArrayList<Byte>()
        // Header: TXID=0x1234, RD=1 AD=1 (0x0120), QDCOUNT=1, AN/NS/AR=0
        out.addAll(listOf(0x12, 0x34, 0x01, 0x20, 0, 1, 0, 0, 0, 0, 0, 0).map { it.toByte() })
        for (lbl in labels) {
            out.add(lbl.length.toByte())
            for (ch in lbl) out.add(ch.code.toByte())
        }
        out.add(0)
        out.add(((qtype ushr 8) and 0xff).toByte())
        out.add((qtype and 0xff).toByte())
        out.add(((qclass ushr 8) and 0xff).toByte())
        out.add((qclass and 0xff).toByte())
        return out.toByteArray()
    }

    @Test
    fun `rejects truncated dns packets shorter than 12 bytes`() {
        assertFalse(DnsPacketHelper.isValidQuery(ByteArray(11)))
        assertTrue(DnsPacketHelper.isValidQuery(ByteArray(12)))
    }

    @Test
    fun `parseQuestion decodes standard A and AAAA queries with EDNS0 trailing bytes`() {
        val qA = buildQuery("deb", "debian", "org", qtype = 1, qclass = 1) + ByteArray(11) // trailing OPT
        val parsedA = DnsPacketHelper.parseQuestion(qA)
        assertNotNull(parsedA)
        assertEquals("deb.debian.org", parsedA!!.name)
        assertEquals(1, parsedA.qtype)
        assertEquals(1, parsedA.qclass)

        val qAAAA = buildQuery("deb", "debian", "org", qtype = 28, qclass = 1)
        val parsedAAAA = DnsPacketHelper.parseQuestion(qAAAA)
        assertNotNull(parsedAAAA)
        assertEquals("deb.debian.org", parsedAAAA!!.name)
        assertEquals(28, parsedAAAA.qtype)
    }

    @Test
    fun `parseQuestion rejects malformed or non-query packets`() {
        // Truncated before qtype/qclass
        val q = buildQuery("deb", "debian", "org")
        assertNull(DnsPacketHelper.parseQuestion(q.copyOf(q.size - 2)))
        // Response flag QR=1
        val resp = q.copyOf().also { it[2] = 0x81.toByte() }
        assertNull(DnsPacketHelper.parseQuestion(resp))
        // QDCOUNT=0
        val zeroQd = q.copyOf().also { it[5] = 0 }
        assertNull(DnsPacketHelper.parseQuestion(zeroQd))
    }

    @Test
    fun `patchTransactionId copies query txid without mutating answer`() {
        val query = byteArrayOf(0x12, 0x34, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0)
        val answer = byteArrayOf(0x7f, 0x7e, 0x81.toByte(), 0x80.toByte(), 0, 1, 0, 1, 0, 0, 0, 0)
        val patched = DnsPacketHelper.patchTransactionId(query, answer)
        assertEquals(0x12.toByte(), patched[0])
        assertEquals(0x34.toByte(), patched[1])
        assertEquals(0x7f.toByte(), answer[0])
    }

    @Test
    fun `buildServFail preserves txid and RD bit with rcode 2`() {
        val query = byteArrayOf(0xab.toByte(), 0xcd.toByte(), 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0)
        val fail = DnsPacketHelper.buildServFail(query)
        assertEquals(12, fail.size)
        assertEquals(0xab.toByte(), fail[0])
        assertEquals(0xcd.toByte(), fail[1])
        assertEquals(0x81.toByte(), fail[2]) // QR=1, RD=1
        assertEquals(0x82.toByte(), fail[3]) // RA=1, RCODE=SERVFAIL
    }
}
