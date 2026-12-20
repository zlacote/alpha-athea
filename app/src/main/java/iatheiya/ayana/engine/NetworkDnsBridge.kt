package iatheiya.ayana.engine

import android.content.Context
import android.net.ConnectivityManager
import android.net.LinkProperties
import android.net.Network
import iatheiya.ayana.util.AyanaLog
import java.io.File
import java.nio.charset.StandardCharsets

/**
 * Mirrors Android's active network DNS resolvers into the container's
 * /etc/resolv.conf and refreshes them automatically when connectivity changes.
 */
internal class NetworkDnsBridge(
    private val context: Context,
    private val rootfsDir: File,
) {
    private val lock = Any()
    private var callback: ConnectivityManager.NetworkCallback? = null

    fun start() {
        syncNow()
        synchronized(lock) {
            if (callback != null) return
            val cm = context.getSystemService(ConnectivityManager::class.java) ?: return
            val cb = object : ConnectivityManager.NetworkCallback() {
                override fun onAvailable(network: Network) {
                    syncNow()
                }

                override fun onLinkPropertiesChanged(network: Network, linkProperties: LinkProperties) {
                    writeFromLinkProperties(linkProperties)
                }
            }
            runCatching {
                cm.registerDefaultNetworkCallback(cb)
                callback = cb
            }.onFailure { e ->
                AyanaLog.error("dns", "could not register network callback", e)
            }
        }
    }

    fun syncNow() {
        val cm = context.getSystemService(ConnectivityManager::class.java)
        val lp = runCatching { cm?.getLinkProperties(cm.activeNetwork) }.getOrNull()
        writeFromLinkProperties(lp)
    }

    fun stop() {
        synchronized(lock) {
            val cb = callback ?: return
            callback = null
            runCatching {
                context.getSystemService(ConnectivityManager::class.java)?.unregisterNetworkCallback(cb)
            }
        }
    }

    private fun writeFromLinkProperties(lp: LinkProperties?) {
        val sb = StringBuilder()
        var added = 0
        if (lp != null) {
            for (addr in lp.dnsServers) {
                val host = addr.hostAddress ?: continue
                sb.append("nameserver ").append(host).append('\n')
                if (++added >= 2) break
            }
        }
        sb.append("nameserver 8.8.8.8\nnameserver 1.1.1.1\n")
        writeResolvConf(sb.toString())
    }

    private fun writeResolvConf(content: String) {
        synchronized(lock) {
            runCatching {
                val etcDir = File(rootfsDir, "etc").apply { mkdirs() }
                val target = File(etcDir, "resolv.conf")
                val tmp = File(etcDir, ".resolv.conf.tmp")
                tmp.writeText(content, StandardCharsets.UTF_8)
                if (!tmp.renameTo(target)) {
                    target.writeText(content, StandardCharsets.UTF_8)
                    tmp.delete()
                }
            }.onFailure { e ->
                AyanaLog.error("dns", "could not write resolv.conf", e)
            }
        }
    }
}
