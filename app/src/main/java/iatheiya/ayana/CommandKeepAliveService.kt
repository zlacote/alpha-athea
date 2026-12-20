package iatheiya.ayana

import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.IBinder
import android.os.PowerManager
import androidx.core.app.NotificationChannelCompat
import androidx.core.app.NotificationCompat
import androidx.core.app.NotificationManagerCompat
import androidx.core.app.ServiceCompat
import androidx.core.content.ContextCompat
import iatheiya.ayana.util.AyanaLog
import java.util.concurrent.TimeUnit

/**
 * Keeps Ayana's container process alive and the CPU awake while a command runs.
 * Without it Android freezes an app soon after it leaves the screen, and long
 * package installs or builds would stall in the background.
 */
class CommandKeepAliveService : Service() {

    private var wakeLock: PowerManager.WakeLock? = null

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        NotificationManagerCompat.from(this).createNotificationChannel(
            NotificationChannelCompat.Builder(CHANNEL, NotificationManagerCompat.IMPORTANCE_LOW)
                .setName(getString(R.string.keepalive_channel))
                .build(),
        )
        val open = PendingIntent.getActivity(
            this,
            0,
            Intent(this, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        val notification = NotificationCompat.Builder(this, CHANNEL)
            .setSmallIcon(R.drawable.ic_stat_running)
            .setContentTitle(getString(R.string.keepalive_title))
            .setOngoing(true)
            .setSilent(true)
            .setContentIntent(open)
            .build()
        val type = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
            ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE
        } else {
            0
        }
        ServiceCompat.startForeground(this, NOTIFICATION_ID, notification, type)
        acquireWakeLock()
        return START_NOT_STICKY
    }

    override fun onDestroy() {
        releaseWakeLock()
        super.onDestroy()
    }

    private fun acquireWakeLock() {
        runCatching {
            val pm = getSystemService(PowerManager::class.java) ?: return
            val wl = wakeLock ?: pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, WAKELOCK_TAG).apply {
                setReferenceCounted(false)
                wakeLock = this
            }
            if (!wl.isHeld) {
                wl.acquire(MAX_WAKELOCK_MS)
            }
        }.onFailure { e ->
            AyanaLog.error("keepalive", "could not acquire wake lock", e)
        }
    }

    private fun releaseWakeLock() {
        runCatching {
            val wl = wakeLock
            wakeLock = null
            if (wl != null && wl.isHeld) {
                wl.release()
            }
        }
    }

    companion object {
        private const val CHANNEL = "running_commands"
        private const val NOTIFICATION_ID = 2
        private const val WAKELOCK_TAG = "Ayana:CommandRunning"
        private val MAX_WAKELOCK_MS = TimeUnit.HOURS.toMillis(2)

        /** Starts keeping the process alive; Android allows it only while Ayana is in front. */
        fun start(context: Context) {
            try {
                ContextCompat.startForegroundService(context, Intent(context, CommandKeepAliveService::class.java))
            } catch (e: Exception) {
                AyanaLog.error("keepalive", "could not start", e)
            }
        }

        fun stop(context: Context) {
            context.stopService(Intent(context, CommandKeepAliveService::class.java))
        }
    }
}
