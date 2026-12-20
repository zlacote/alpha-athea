package iatheiya.ayana.engine

import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.IBinder
import androidx.core.app.NotificationChannelCompat
import androidx.core.app.NotificationCompat
import androidx.core.app.NotificationManagerCompat
import androidx.core.app.ServiceCompat
import androidx.core.content.ContextCompat
import iatheiya.ayana.MainActivity
import iatheiya.ayana.R
import iatheiya.ayana.util.AyanaLog

/**
 * Lean foreground service hosting an isolated Android engine process slot
 * (execution-model section 2.2). All active slots share one silent ongoing
 * notification ID so multiple isolated engine processes never spam the shade.
 */
abstract class EngineSlotService : Service() {

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        NotificationManagerCompat.from(this).createNotificationChannel(
            NotificationChannelCompat.Builder(CHANNEL_ID, NotificationManagerCompat.IMPORTANCE_LOW)
                .setName(getString(R.string.keepalive_channel))
                .build(),
        )
        val open = PendingIntent.getActivity(
            this,
            0,
            Intent(this, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        val notification = NotificationCompat.Builder(this, CHANNEL_ID)
            .setSmallIcon(R.drawable.ic_stat_running)
            .setContentTitle(getString(R.string.keepalive_title))
            .setOngoing(true)
            .setSilent(true)
            .setContentIntent(open)
            .build()
        val fgsType = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
            ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE
        } else {
            0
        }
        ServiceCompat.startForeground(this, SHARED_NOTIFICATION_ID, notification, fgsType)
        return START_NOT_STICKY
    }

    class Slot0 : EngineSlotService()
    class Slot1 : EngineSlotService()
    class Slot2 : EngineSlotService()
    class Slot3 : EngineSlotService()
    class Slot4 : EngineSlotService()
    class Slot5 : EngineSlotService()
    class Slot6 : EngineSlotService()
    class Slot7 : EngineSlotService()

    companion object {
        private const val CHANNEL_ID = "running_commands"
        private const val SHARED_NOTIFICATION_ID = 2

        val SLOTS: List<Class<out EngineSlotService>> = listOf(
            Slot0::class.java,
            Slot1::class.java,
            Slot2::class.java,
            Slot3::class.java,
            Slot4::class.java,
            Slot5::class.java,
            Slot6::class.java,
            Slot7::class.java,
        )

        fun startSlot(context: Context, index: Int) {
            val cls = SLOTS[index.coerceIn(0, SLOTS.lastIndex)]
            try {
                ContextCompat.startForegroundService(context, Intent(context, cls))
            } catch (e: Exception) {
                AyanaLog.error("engine", "could not start engine slot $index", e)
            }
        }

        fun stopSlot(context: Context, index: Int) {
            val cls = SLOTS[index.coerceIn(0, SLOTS.lastIndex)]
            runCatching { context.stopService(Intent(context, cls)) }
        }
    }
}
