package iatheiya.ayana.engine

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class DnsPacketHelperTest {

    @Test
    fun `rejects truncated dns packets shorter than 12 bytes`() {
        assertFalse(DnsPacketHelper.isValidQuery(ByteArray(11)))
        assertTrue(DnsPacketHelper.isValidQuery(ByteArray(12)))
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
