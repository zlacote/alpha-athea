package iatheiya.ayana.engine

/**
 * Pure DNS wire-format helpers shared by [AndroidDnsProxy] and unit tests.
 * Operates strictly on RFC 1035 headers and question sections without Android
 * framework dependencies.
 */
internal object DnsPacketHelper {

    const val MIN_HEADER_BYTES = 12
    const val RCODE_SERVFAIL = 2

    data class Question(
        val name: String,
        val qtype: Int,
        val qclass: Int,
    )

    /** Returns true when [packet] has at least a complete 12-byte DNS header. */
    fun isValidQuery(packet: ByteArray, length: Int = packet.size): Boolean =
        length >= MIN_HEADER_BYTES && length <= packet.size

    /**
     * Parses the single question from a standard DNS query (QR=0, OPCODE=0,
     * QDCOUNT=1). Returns null for non-standard, truncated, or compressed
     * question packets so callers can fall back cleanly to raw wire forwarding.
     */
    fun parseQuestion(packet: ByteArray, length: Int = packet.size): Question? {
        if (!isValidQuery(packet, length)) return null
        val flags = ((packet[2].toInt() and 0xff) shl 8) or (packet[3].toInt() and 0xff)
        val isResponse = (flags and 0x8000) != 0
        val opcode = (flags ushr 11) and 0x0f
        if (isResponse || opcode != 0) return null

        val qdcount = ((packet[4].toInt() and 0xff) shl 8) or (packet[5].toInt() and 0xff)
        if (qdcount != 1) return null

        val sb = StringBuilder()
        var pos = MIN_HEADER_BYTES
        while (pos < length) {
            val labelLen = packet[pos].toInt() and 0xff
            pos++
            if (labelLen == 0) break
            // Reject pointers (0xc0) or invalid RFC 1035 label lengths (> 63).
            if ((labelLen and 0xc0) != 0 || labelLen > 63) return null
            if (pos + labelLen > length) return null
            if (sb.isNotEmpty()) sb.append('.')
            for (i in 0 until labelLen) {
                sb.append((packet[pos + i].toInt() and 0xff).toChar())
            }
            pos += labelLen
        }
        if (pos + 4 > length) return null
        val qtype = ((packet[pos].toInt() and 0xff) shl 8) or (packet[pos + 1].toInt() and 0xff)
        val qclass = ((packet[pos + 2].toInt() and 0xff) shl 8) or (packet[pos + 3].toInt() and 0xff)
        val name = if (sb.isEmpty()) "." else sb.toString()
        return Question(name = name, qtype = qtype, qclass = qclass)
    }

    /**
     * Copies the 16-bit transaction ID from [query] into a fresh copy of [answer]
     * so clients validating TXID match always receive their exact request ID.
     */
    fun patchTransactionId(query: ByteArray, answer: ByteArray): ByteArray {
        if (query.size < 2 || answer.size < 2) return answer
        val out = answer.copyOf()
        out[0] = query[0]
        out[1] = query[1]
        return out
    }

    /**
     * Synthesizes a minimal valid DNS SERVFAIL response preserving the client's
     * transaction ID and RD bit, so resolvers fail fast when offline instead of
     * stalling until timeout.
     */
    fun buildServFail(query: ByteArray, queryLen: Int = query.size): ByteArray {
        val out = ByteArray(MIN_HEADER_BYTES)
        if (queryLen >= 2 && query.size >= 2) {
            out[0] = query[0]
            out[1] = query[1]
        }
        val rdBit = if (queryLen >= 3 && query.size >= 3) (query[2].toInt() and 0x01) else 0
        out[2] = (0x80 or rdBit).toByte() // QR=1, Opcode=0, RD preserved
        out[3] = (0x80 or (RCODE_SERVFAIL and 0x0f)).toByte() // RA=1, RCODE=SERVFAIL
        return out
    }
}
