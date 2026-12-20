package iatheiya.ayana.engine

/**
 * Pure DNS wire-format helpers shared by [AndroidDnsProxy] and unit tests.
 * Operates strictly on RFC 1035 12-byte headers without Android framework calls.
 */
internal object DnsPacketHelper {

    const val MIN_HEADER_BYTES = 12
    const val RCODE_SERVFAIL = 2

    /** Returns true when [packet] has at least a complete 12-byte DNS header. */
    fun isValidQuery(packet: ByteArray, length: Int = packet.size): Boolean =
        length >= MIN_HEADER_BYTES && length <= packet.size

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
