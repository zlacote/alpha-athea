package iatheiya.ayana.engine

import android.annotation.SuppressLint
import android.app.Activity
import android.app.Application
import android.app.PendingIntent
import android.content.ActivityNotFoundException
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Intent
import android.content.IntentFilter
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraManager
import android.net.Uri
import android.os.BatteryManager
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.os.VibrationEffect
import android.os.VibratorManager
import android.provider.OpenableColumns
import android.webkit.MimeTypeMap
import android.widget.Toast
import androidx.activity.ComponentActivity
import androidx.activity.result.ActivityResultLauncher
import androidx.activity.result.contract.ActivityResultContracts
import androidx.core.app.NotificationChannelCompat
import androidx.core.app.NotificationCompat
import androidx.core.app.NotificationManagerCompat
import androidx.core.content.FileProvider
import iatheiya.ayana.MainActivity
import iatheiya.ayana.R
import iatheiya.ayana.util.copyToClipboard
import iatheiya.ayana.util.notificationsAllowed
import java.io.File
import java.nio.file.Files
import java.util.concurrent.CompletableFuture
import java.util.concurrent.ExecutionException
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger

/**
 * What a program of the container can ask of the phone (`ayana phone ...`): its clipboard,
 * notifications, other apps, the light. Android gives these to an app only, so the app does them.
 * The command says what it wants in words; a new function is one more word in [run].
 *
 * Called from the threads of [AndroidHostBridge]; what Android wants done on the main thread goes there.
 */
internal class PhoneFunctions(private val app: Application, private val containerRoot: File) {

    /** Why it was not done, in words for the one who typed the command. */
    private class Refused(message: String) : Exception(message)

    /** The app's window while it can be seen, also under a small window of another app. */
    @Volatile private var window: ComponentActivity? = null
    private val main = Handler(Looper.getMainLooper())
    private val noticeId = AtomicInteger(FIRST_NOTICE_ID)

    private val watcher = object : Application.ActivityLifecycleCallbacks {
        override fun onActivityStarted(activity: Activity) = seen(activity)

        /** The first start has passed already when this object is made. */
        override fun onActivityResumed(activity: Activity) = seen(activity)

        private fun seen(activity: Activity) {
            if (activity is ComponentActivity) window = activity
        }

        override fun onActivityStopped(activity: Activity) {
            if (window === activity) window = null
        }

        override fun onActivityCreated(activity: Activity, state: Bundle?) = Unit
        override fun onActivityPaused(activity: Activity) = Unit
        override fun onActivitySaveInstanceState(activity: Activity, state: Bundle) = Unit
        override fun onActivityDestroyed(activity: Activity) = Unit
    }

    init {
        app.registerActivityLifecycleCallbacks(watcher)
    }

    fun close() {
        app.unregisterActivityLifecycleCallbacks(watcher)
        window = null
    }

    fun run(words: List<String>): AndroidHostBridge.Answer = try {
        val first = words.getOrNull(1)
        val said = when (words.firstOrNull()) {
            "copy" -> onMain { app.copyToClipboard(first.orEmpty()) }.let { "" }
            "paste" -> paste()
            "notify" -> notice(needed(first, "a title"), words.getOrNull(2), openAyana()).let { "" }
            "toast" -> onMain { Toast.makeText(app, needed(first, "a text"), Toast.LENGTH_LONG).show() }.let { "" }
            "share-text" -> send(shareText(needed(first, "a text")), "Share")
            "share-file" -> send(shareFile(real(first), nameIn(first)), "Share")
            "open-link" -> send(Intent(Intent.ACTION_VIEW, link(first)), first.orEmpty())
            "open-file" -> send(openFile(real(first), nameIn(first)), "Open ${nameIn(first)}")
            "pick" -> pick(real(first))
            "vibrate" -> vibrate(first).let { "" }
            "light" -> light(first).let { "" }
            "battery" -> battery()
            else -> throw Refused("the phone has no '${words.firstOrNull().orEmpty()}'")
        }
        AndroidHostBridge.Answer(0, said)
    } catch (e: Refused) {
        AndroidHostBridge.Answer(1, "ayana: ${e.message}\n")
    } catch (e: Exception) {
        AndroidHostBridge.Answer(1, "ayana: Android did not do it: ${e.message ?: e.javaClass.simpleName}\n")
    }

    private fun needed(word: String?, what: String) = word?.takeIf { it.isNotEmpty() } ?: throw Refused("$what is missing")

    private fun <T> onMain(work: () -> T): T {
        val done = CompletableFuture<T>()
        main.post { runCatching(work).fold(done::complete, done::completeExceptionally) }
        try {
            return done.get(MAIN_WAIT_S, TimeUnit.SECONDS)
        } catch (e: ExecutionException) {
            throw e.cause ?: e
        }
    }

    // ------------------------------------------------------------ files

    private fun real(path: String?): File =
        place(containerRoot, needed(path, "a file")) ?: throw Refused("$path is not a file of the container")

    /** What the container calls it: on the phone's disk a file with several names has none of them. */
    private fun nameIn(path: String?): String = path.orEmpty().trimEnd('/').substringAfterLast('/')

    /** A link names something to look up, not a file: those have a command of their own. */
    private fun link(text: String?): Uri {
        val uri = Uri.parse(needed(text, "a link"))
        if (uri.scheme?.lowercase() in setOf(null, "file", "content")) throw Refused("$text is not a link")
        return uri
    }

    private fun typeOf(file: File, name: String): String =
        MimeTypeMap.getSingleton().getMimeTypeFromExtension(name.substringAfterLast('.', "").lowercase())
            ?: if (looksLikeText(file)) "text/plain" else "application/octet-stream"

    /** Files of a Linux often have no ending, or one Android does not know. */
    private fun looksLikeText(file: File): Boolean = file.inputStream().use { input ->
        val head = ByteArray(TEXT_PROBE_BYTES)
        val n = input.read(head)
        (0 until n).none { head[it] == 0.toByte() }
    }

    /** The other app gets the file itself, not a copy, and only this one. */
    private fun Intent.with(file: File, name: String, rights: Int): Intent {
        if (!file.isFile) throw Refused("$name is not a file")
        val uri = FileProvider.getUriForFile(app, "${app.packageName}.files", file, name)
        val type = typeOf(file, name)
        if (action == Intent.ACTION_VIEW) setDataAndType(uri, type) else setType(type).putExtra(Intent.EXTRA_STREAM, uri)
        clipData = ClipData.newRawUri(name, uri)
        return addFlags(rights)
    }

    private fun shareFile(file: File, name: String) = Intent.createChooser(
        Intent(Intent.ACTION_SEND).with(file, name, Intent.FLAG_GRANT_READ_URI_PERMISSION), null,
    )

    private fun shareText(text: String) = Intent.createChooser(
        Intent(Intent.ACTION_SEND).setType("text/plain").putExtra(Intent.EXTRA_TEXT, text), null,
    )

    private fun openFile(file: File, name: String) = Intent(Intent.ACTION_VIEW)
        .with(file, name, Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_WRITE_URI_PERMISSION)

    /**
     * Shows another app. Android allows that only to an app that can be seen itself; from the
     * background a notification offers it instead.
     */
    private fun send(what: Intent, title: String): String {
        val from = window
        if (from == null) {
            what.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
            notice(title, app.getString(R.string.phone_tap), PendingIntent.getActivity(
                app, noticeId.incrementAndGet(), what, PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_ONE_SHOT,
            ))
            return "Ayana is not on the screen, so a notification offers it.\n"
        }
        onMain {
            try {
                from.startActivity(what)
            } catch (_: ActivityNotFoundException) {
                throw Refused("no app on this phone opens that")
            }
        }
        return ""
    }

    /** The file window of Android. What is chosen there is copied into [folder]; its names are the answer. */
    private fun pick(folder: File): String {
        if (!folder.isDirectory) throw Refused("${folder.name} is not a folder")
        val from = window ?: throw Refused("files can be chosen only while Ayana is on the screen")
        val chosen = CompletableFuture<List<Uri>>()
        var launcher: ActivityResultLauncher<Array<String>>? = null
        onMain {
            launcher = from.activityResultRegistry.register(
                "phone-pick-${noticeId.incrementAndGet()}", ActivityResultContracts.OpenMultipleDocuments(),
            ) { chosen.complete(it) }
            launcher!!.launch(arrayOf("*/*"))
        }
        val uris = try {
            val until = SystemClock.elapsedRealtime() + PICK_MOST_MS
            while (!chosen.isDone && !from.isDestroyed) {
                if (SystemClock.elapsedRealtime() > until) throw Refused("nobody chose for ${PICK_MOST_MS / 60_000} minutes")
                runCatching { chosen.get(1, TimeUnit.SECONDS) }
            }
            chosen.getNow(emptyList())
        } finally {
            main.post { launcher?.unregister() }
        }
        if (uris.isEmpty()) throw Refused("nothing was chosen")
        return uris.joinToString("") { uri ->
            val target = free(folder, nameOf(uri))
            app.contentResolver.openInputStream(uri)?.use { input -> target.outputStream().use { input.copyTo(it) } }
                ?: throw Refused("${target.name} could not be read")
            "${target.name}\n"
        }
    }

    private fun nameOf(uri: Uri): String {
        val name = app.contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use {
            if (it.moveToFirst()) it.getString(0) else null
        }
        return name?.replace('/', '_')?.replace('\n', ' ')?.takeIf { it.isNotBlank() && it != "." && it != ".." } ?: "file"
    }

    // ------------------------------------------------------------ the rest

    private fun paste(): String = onMain {
        val manager = app.getSystemService(ClipboardManager::class.java)
        val clip = manager.primaryClip
        if (clip == null && window?.hasWindowFocus() != true) {
            throw Refused("Android shows the clipboard only to the app that is on the screen and in use")
        }
        if (clip == null || clip.itemCount == 0) "" else clip.getItemAt(0).coerceToText(app).toString()
    }

    private fun openAyana(): PendingIntent = PendingIntent.getActivity(
        app, 0, Intent(app, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP),
        PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
    )

    @SuppressLint("MissingPermission") // checked first
    private fun notice(title: String, text: String?, onTap: PendingIntent) {
        val manager = NotificationManagerCompat.from(app)
        if (!manager.areNotificationsEnabled() || !app.notificationsAllowed()) {
            throw Refused("Android does not let Ayana show notifications. Allow it in the settings of the phone")
        }
        manager.createNotificationChannel(
            NotificationChannelCompat.Builder(CHANNEL, NotificationManagerCompat.IMPORTANCE_HIGH)
                .setName(app.getString(R.string.phone_channel))
                .build(),
        )
        val notification = NotificationCompat.Builder(app, CHANNEL)
            .setSmallIcon(R.drawable.ic_stat_done)
            .setContentTitle(title)
            .setContentText(text)
            .setStyle(NotificationCompat.BigTextStyle().bigText(text))
            .setAutoCancel(true)
            .setContentIntent(onTap)
            .build()
        manager.notify(noticeId.incrementAndGet(), notification)
    }

    private fun vibrate(time: String?) {
        val ms = if (time == null) VIBRATE_MS else time.toLongOrNull()?.takeIf { it in 1..VIBRATE_MOST_MS }
            ?: throw Refused("the time is a number of milliseconds, $VIBRATE_MOST_MS at most")
        val vibrator = app.getSystemService(VibratorManager::class.java).defaultVibrator
        if (!vibrator.hasVibrator()) throw Refused("this phone cannot vibrate")
        vibrator.vibrate(VibrationEffect.createOneShot(ms, VibrationEffect.DEFAULT_AMPLITUDE))
    }

    private fun light(state: String?) {
        if (state != "on" && state != "off") throw Refused("the light can be 'on' or 'off'")
        val cameras = app.getSystemService(CameraManager::class.java)
        val id = cameras.cameraIdList.firstOrNull {
            cameras.getCameraCharacteristics(it).get(CameraCharacteristics.FLASH_INFO_AVAILABLE) == true
        } ?: throw Refused("this phone has no light")
        cameras.setTorchMode(id, state == "on")
    }

    private fun battery(): String {
        val now = app.registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
            ?: throw Refused("Android does not say")
        val level = now.getIntExtra(BatteryManager.EXTRA_LEVEL, 0) * 100 / now.getIntExtra(BatteryManager.EXTRA_SCALE, 100).coerceAtLeast(1)
        val temperature = now.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, 0) / 10f
        val plugged = now.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0) != 0
        return "level=$level\nplugged=${if (plugged) "yes" else "no"}\ntemperature=$temperature\n"
    }

    companion object {
        private const val CHANNEL = "from_programs"
        private const val FIRST_NOTICE_ID = 100
        private const val MAIN_WAIT_S = 10L
        private const val PICK_MOST_MS = 600_000L
        private const val VIBRATE_MS = 300L
        private const val VIBRATE_MOST_MS = 10_000L
        private const val TEXT_PROBE_BYTES = 4096

        /** Folders the container has from Android as they are (the mount table of the runtime). */
        private val SHARED_WITH_ANDROID =
            listOf("/sdcard", "/storage", "/system", "/system_ext", "/product", "/vendor", "/odm", "/apex")

        /**
         * Where a file of the container is on the phone, or null when [named] leads out of it. The
         * command has followed the links, so what is named is the place itself; the one link left on
         * the disk stands for a hard link and is followed here.
         */
        internal fun place(root: File, named: String): File? {
            val parts = named.split('/').filter { it.isNotEmpty() }
            if (!named.startsWith("/") || parts.any { it == "." || it == ".." } || parts.firstOrNull() == OWN_FOLDER) return null
            val clean = "/" + parts.joinToString("/")
            if (SHARED_WITH_ANDROID.any { clean == it || clean.startsWith("$it/") }) return File(clean)
            val inside = root.canonicalFile
            val file = File(inside, clean)
            val target = runCatching { Files.readSymbolicLink(file.toPath()).toString() }.getOrNull()
            if (target?.startsWith(HARD_LINKS) == true) return File(inside, HARD_LINKS + target.substringAfterLast('/'))
            return file.takeIf { it.canonicalPath == inside.path || it.canonicalPath.startsWith(inside.path + "/") }
        }

        private const val OWN_FOLDER = ".ayana"
        private const val HARD_LINKS = "/$OWN_FOLDER/hl/"

        /** A name nothing in [folder] has: `photo.jpg`, `photo-2.jpg`, ... */
        internal fun free(folder: File, name: String): File {
            val dot = name.lastIndexOf('.').takeIf { it > 0 } ?: name.length
            return generateSequence(1) { it + 1 }
                .map { File(folder, if (it == 1) name else name.substring(0, dot) + "-$it" + name.substring(dot)) }
                .first { !it.exists() }
        }
    }
}
