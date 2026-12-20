package iatheiya.ayana.engine

import android.content.Context
import android.net.ConnectivityManager
import android.net.DnsResolver
import iatheiya.ayana.util.AyanaLog
import java.io.DataInputStream
import java.io.DataOutputStream
import java.io.EOFException
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket
import java.util.concurrent.CountDownLatch
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference

/**
 * Local loopback DNS proxy (execution-model section 3.5 & 6).
 *
 * Listens on [PREFERRED_DNS_IP] (127.0.0.35, falling back to 127.0.0.1 if
 * unavailable) on ephemeral high UDP and TCP ports, which the keeper publishes
 * at virtual port 53 in AYANA_TBL_PORTS.
 *
 * Standard queries are parsed and forwarded through Android's
 * [DnsResolver.rawQuery] (domain, qclass, qtype) overload on the default active
 * network so Private DNS (DoT/DoH), VPNs, and network switches work cleanly
 * without rejecting glibc's EDNS0/AD flags; raw wire rawQuery and active-network
 * UDP forwarding act as fallbacks.
 */
internal class AndroidDnsProxy(private val context: Context) {

    data class Endpoints(
        val bindIp: String,
        val udpPort: Int,
        val tcpPort: Int,
    )

    private val running = AtomicBoolean(false)
    private val loggedSuccess = AtomicBoolean(false)
    private val loggedErrors = AtomicInteger(0)
    private var udpSocket: DatagramSocket? = null
    private var tcpSocket: ServerSocket? = null
    private var workers: ExecutorService? = null
    @Volatile private var activeEndpoints: Endpoints? = null

    @Synchronized
    fun start(): Endpoints {
        activeEndpoints?.let { if (running.get()) return it }

        val (ip, udp, tcp) = bindLoopbackSockets()
        udpSocket = udp
        tcpSocket = tcp
        val pool = Executors.newCachedThreadPool { r ->
            Thread(r, "ayana-dns-worker").apply { isDaemon = true }
        }
        workers = pool
        running.set(true)

        val ep = Endpoints(bindIp = ip, udpPort = udp.localPort, tcpPort = tcp.localPort)
        activeEndpoints = ep
        AyanaLog.log("dns", "proxy listening on ${ep.bindIp} udp=${ep.udpPort} tcp=${ep.tcpPort}")

        Thread({ udpAcceptLoop(udp, pool) }, "ayana-dns-udp").apply {
            isDaemon = true
            start()
        }
        Thread({ tcpAcceptLoop(tcp, pool) }, "ayana-dns-tcp").apply {
            isDaemon = true
            start()
        }
        return ep
    }

    @Synchronized
    fun stop() {
        running.set(false)
        activeEndpoints = null
        runCatching { udpSocket?.close() }
        runCatching { tcpSocket?.close() }
        udpSocket = null
        tcpSocket = null
        workers?.shutdownNow()
        workers = null
    }

    private fun bindLoopbackSockets(): Triple<String, DatagramSocket, ServerSocket> {
        for (candidate in listOf(PREFERRED_DNS_IP, FALLBACK_DNS_IP)) {
            try {
                val addr = InetAddress.getByName(candidate)
                val udp = DatagramSocket(0, addr)
                try {
                    val tcp = ServerSocket(0, 32, addr)
                    return Triple(candidate, udp, tcp)
                } catch (e: Exception) {
                    udp.close()
                    throw e
                }
            } catch (e: Exception) {
                AyanaLog.error("dns", "could not bind DNS proxy on $candidate", e)
            }
        }
        val addr = InetAddress.getLoopbackAddress()
        val udp = DatagramSocket(0, addr)
        val tcp = ServerSocket(0, 32, addr)
        return Triple(addr.hostAddress ?: FALLBACK_DNS_IP, udp, tcp)
    }

    private fun udpAcceptLoop(sock: DatagramSocket, pool: ExecutorService) {
        val buf = ByteArray(MAX_UDP_QUERY)
        while (running.get() && !sock.isClosed) {
            try {
                val pkt = DatagramPacket(buf, buf.size)
                sock.receive(pkt)
                val query = buf.copyOf(pkt.length)
                val clientAddr = pkt.address
                val clientPort = pkt.port
                pool.execute {
                    val reply = resolveWireQuery(query)
                    runCatching {
                        if (!sock.isClosed) {
                            sock.send(DatagramPacket(reply, reply.size, clientAddr, clientPort))
                        }
                    }
                }
            } catch (_: Exception) {
                if (!running.get()) break
            }
        }
    }

    private fun tcpAcceptLoop(server: ServerSocket, pool: ExecutorService) {
        while (running.get() && !server.isClosed) {
            try {
                val client = server.accept()
                pool.execute { handleTcpClient(client) }
            } catch (_: Exception) {
                if (!running.get()) break
            }
        }
    }

    private fun handleTcpClient(client: Socket) {
        client.use { sock ->
            runCatching {
                sock.soTimeout = QUERY_TIMEOUT_MS.toInt()
                val input = DataInputStream(sock.getInputStream())
                val output = DataOutputStream(sock.getOutputStream())
                while (running.get() && !sock.isClosed) {
                    val len = try {
                        input.readUnsignedShort()
                    } catch (_: EOFException) {
                        break
                    }
                    if (len < DnsPacketHelper.MIN_HEADER_BYTES || len > MAX_TCP_QUERY) break
                    val query = ByteArray(len)
                    input.readFully(query)
                    val reply = resolveWireQuery(query)
                    output.writeShort(reply.size)
                    output.write(reply)
                    output.flush()
                }
            }
        }
    }

    private fun resolveWireQuery(query: ByteArray): ByteArray {
        if (!DnsPacketHelper.isValidQuery(query)) {
            return DnsPacketHelper.buildServFail(query)
        }
        val pool = workers ?: return DnsPacketHelper.buildServFail(query)

        // 1. Primary path: parsed (domain, qclass, qtype) via Android DnsResolver.rawQuery.
        val q = DnsPacketHelper.parseQuestion(query)
        if (q != null) {
            val ans = queryByName(pool, query, q)
            if (ans != null) {
                if (loggedSuccess.compareAndSet(false, true)) {
                    AyanaLog.log("dns", "resolved ${q.name} type=${q.qtype} (${ans.size} bytes) via DnsResolver")
                }
                return ans
            }
        }

        // 2. Fallback: raw wire query through Android DnsResolver.
        val wireAns = queryByWire(pool, query)
        if (wireAns != null) return wireAns

        // 3. Emergency fallback: direct UDP to active network DNS servers or public resolvers.
        val udpAns = forwardUdpFallback(query)
        if (udpAns != null) {
            if (loggedErrors.incrementAndGet() <= MAX_LOGGED_ERRORS) {
                AyanaLog.log("dns", "used direct UDP fallback (bypasses Android Private DNS)")
            }
            return udpAns
        }

        return DnsPacketHelper.buildServFail(query)
    }

    private fun queryByName(
        pool: ExecutorService,
        query: ByteArray,
        q: DnsPacketHelper.Question,
    ): ByteArray? {
        val latch = CountDownLatch(1)
        val answerRef = AtomicReference<ByteArray?>(null)
        try {
            DnsResolver.getInstance().rawQuery(
                null,
                q.name,
                q.qclass,
                q.qtype,
                DnsResolver.FLAG_EMPTY,
                pool,
                null,
                object : DnsResolver.Callback<ByteArray> {
                    override fun onAnswer(answer: ByteArray, rcode: Int) {
                        answerRef.set(DnsPacketHelper.patchTransactionId(query, answer))
                        latch.countDown()
                    }

                    override fun onError(error: DnsResolver.DnsException) {
                        if (loggedErrors.incrementAndGet() <= MAX_LOGGED_ERRORS) {
                            AyanaLog.error("dns", "rawQuery(${q.name}, type=${q.qtype}) error", error)
                        }
                        latch.countDown()
                    }
                },
            )
            latch.await(QUERY_TIMEOUT_MS, TimeUnit.MILLISECONDS)
        } catch (t: Throwable) {
            if (loggedErrors.incrementAndGet() <= MAX_LOGGED_ERRORS) {
                AyanaLog.error("dns", "rawQuery(${q.name}) threw", t)
            }
        }
        return answerRef.get()
    }

    private fun queryByWire(pool: ExecutorService, query: ByteArray): ByteArray? {
        val latch = CountDownLatch(1)
        val answerRef = AtomicReference<ByteArray?>(null)
        try {
            DnsResolver.getInstance().rawQuery(
                null,
                query,
                DnsResolver.FLAG_EMPTY,
                pool,
                null,
                object : DnsResolver.Callback<ByteArray> {
                    override fun onAnswer(answer: ByteArray, rcode: Int) {
                        answerRef.set(DnsPacketHelper.patchTransactionId(query, answer))
                        latch.countDown()
                    }

                    override fun onError(error: DnsResolver.DnsException) {
                        latch.countDown()
                    }
                },
            )
            latch.await(QUERY_TIMEOUT_MS, TimeUnit.MILLISECONDS)
        } catch (_: Throwable) {
        }
        return answerRef.get()
    }

    private fun forwardUdpFallback(query: ByteArray): ByteArray? {
        val upstreams = ArrayList<InetAddress>(4)
        runCatching {
            val cm = context.getSystemService(ConnectivityManager::class.java)
            val lp = cm?.getLinkProperties(cm.activeNetwork)
            if (lp != null) {
                for (a in lp.dnsServers) {
                    upstreams.add(a)
                    if (upstreams.size >= 2) break
                }
            }
        }
        runCatching { upstreams.add(InetAddress.getByName("8.8.8.8")) }
        runCatching { upstreams.add(InetAddress.getByName("1.1.1.1")) }

        val buf = ByteArray(MAX_UDP_QUERY)
        for (server in upstreams) {
            try {
                DatagramSocket().use { sock ->
                    sock.soTimeout = FALLBACK_UDP_TIMEOUT_MS
                    sock.send(DatagramPacket(query, query.size, server, 53))
                    val reply = DatagramPacket(buf, buf.size)
                    sock.receive(reply)
                    if (reply.length >= DnsPacketHelper.MIN_HEADER_BYTES) {
                        return DnsPacketHelper.patchTransactionId(query, buf.copyOf(reply.length))
                    }
                }
            } catch (_: Exception) {
            }
        }
        return null
    }

    private companion object {
        const val PREFERRED_DNS_IP = "127.0.0.35"
        const val FALLBACK_DNS_IP = "127.0.0.1"
        const val MAX_UDP_QUERY = 4096
        const val MAX_TCP_QUERY = 65535
        const val QUERY_TIMEOUT_MS = 5000L
        const val FALLBACK_UDP_TIMEOUT_MS = 2500
        const val MAX_LOGGED_ERRORS = 8
    }
}
