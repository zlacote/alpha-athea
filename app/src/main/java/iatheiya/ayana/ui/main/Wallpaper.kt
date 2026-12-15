package iatheiya.ayana.ui.main

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Matrix
import android.media.ExifInterface
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.animation.core.Animatable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.animation.core.tween
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.dp
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asAndroidBitmap
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.unit.IntSize
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import iatheiya.ayana.util.AyanaLog
import kotlin.math.roundToInt
import kotlin.math.sqrt
import androidx.compose.ui.layout.ContentScale
import java.io.File
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.withContext

/** Larger photos are decoded at a fraction of their size: the screen never needs more. */
private const val MAX_SIDE_PX = 2048

/**
 * The user's wallpaper, filling the area behind the transcript and darkened by [dimPct] so the
 * text stays readable. Nothing is drawn while there is none ([version] 0). It is usually decoded
 * already ([WallpaperCache.prefetch], at start); when it is not, it fades in once it is, instead
 * of popping in.
 */
@Composable
fun Wallpaper(file: File, version: Long, dimPct: Int, blurDp: Int = 0, modifier: Modifier = Modifier) {
    if (version == 0L) return
    val ready = remember(file, version) { WallpaperCache.cached(file, version) }
    val image by produceState(ready, file, version) {
        if (value == null) value = withContext(Dispatchers.IO) { WallpaperCache.load(file, version) }
    }
    val bitmap = image ?: return
    val shown = remember(file, version) { Animatable(if (ready != null) 1f else 0f) }
    LaunchedEffect(bitmap) { shown.animateTo(1f, tween(WALLPAPER_FADE_MS)) }
    // The blur is made once into a small picture, off the main thread, and shown stretched: no
    // blur is worked out again on every frame. While a new strength is being made, the last one
    // stays up, so a slider dragged never flickers to sharp.
    var boxSize by remember { mutableStateOf(IntSize.Zero) }
    val blurPx = with(LocalDensity.current) { blurDp.dp.toPx() }
    // The last blur made is kept too: the chat built again (back from settings) shows it blurred
    // from its first frame, not sharp until the blur is made anew.
    val blurred by produceState(BlurCache.find(bitmap, blurPx), bitmap, blurPx, boxSize) {
        if (blurPx <= 0f) {
            value = null
        } else if (boxSize != IntSize.Zero) {
            BlurCache.find(bitmap, blurPx, boxSize)?.let {
                value = it
                return@produceState
            }
            // The picture is cropped to fill the box: its blur, in its own pixels, is the blur on
            // screen divided by how much it is enlarged.
            val enlarged = maxOf(boxSize.width / bitmap.width.toFloat(), boxSize.height / bitmap.height.toFloat())
            val made = withContext(Dispatchers.Default) { blurredWallpaper(bitmap, blurPx / enlarged, enlarged) }
            if (made != null) BlurCache.keep(bitmap, blurPx, boxSize, made)
            value = made
        }
    }
    Box(
        modifier
            .fillMaxSize()
            .onSizeChanged { boxSize = it }
            .graphicsLayer { alpha = shown.value },
    ) {
        Image(
            blurred?.takeIf { blurDp > 0 } ?: bitmap,
            contentDescription = null,
            contentScale = ContentScale.Crop,
            modifier = Modifier.fillMaxSize(),
        )
        Box(
            Modifier
                .fillMaxSize()
                .background(Color.Black.copy(alpha = dimPct.coerceIn(0, 100) / 100f)),
        )
    }
}

private const val WALLPAPER_FADE_MS = 260

/** The last blurred wallpaper made, with what it was made from. */
private object BlurCache {
    private class Entry(val source: ImageBitmap, val blurPx: Float, val box: IntSize, val image: ImageBitmap)

    @Volatile private var entry: Entry? = null

    /** The kept blur of [source] at [blurPx]; for [box] only, when one is given. */
    fun find(source: ImageBitmap, blurPx: Float, box: IntSize? = null): ImageBitmap? =
        entry?.takeIf { it.source === source && it.blurPx == blurPx && (box == null || it.box == box) }?.image

    fun keep(source: ImageBitmap, blurPx: Float, box: IntSize, image: ImageBitmap) {
        entry = Entry(source, blurPx, box, image)
    }
}

/**
 * The decoded wallpaper, kept for the life of the app: a screen opened again, or the app brought
 * back, shows it at once instead of decoding the photo anew.
 */
object WallpaperCache {
    private class Entry(val path: String, val version: Long, val image: ImageBitmap)

    /** Read without waiting: the screen asks for it while it is being built. */
    @Volatile private var entry: Entry? = null

    fun cached(file: File, version: Long): ImageBitmap? =
        entry?.takeIf { it.path == file.path && it.version == version }?.image

    /** Decodes it if it is not here yet; the decoding holds nothing the screen waits on. */
    fun load(file: File, version: Long): ImageBitmap? {
        cached(file, version)?.let { return it }
        val decoded = decodeWallpaper(file) ?: return null
        return synchronized(this) {
            val held = entry
            when {
                held != null && held.path == file.path && held.version == version -> held.image
                // A newer picture went in while this one was being decoded: it stays.
                held != null && held.path == file.path && held.version > version -> decoded
                else -> decoded.also { put(file, version, it) }
            }
        }
    }

    /** A picture already in hand (the one just picked), kept so it is not decoded again. */
    fun put(file: File, version: Long, image: ImageBitmap) {
        entry = Entry(file.path, version, image)
    }

    /** Decodes it ahead, off the main thread, as the app starts. */
    suspend fun prefetch(file: File, version: Long) {
        if (version != 0L) withContext(Dispatchers.IO) { load(file, version) }
    }
}

/**
 * Rewrites a newly picked photo as the wallpaper it will be: upright, no larger than
 * [MAX_SIDE_PX], as a plain JPEG. Opening the app then decodes a small file, not a camera's
 * full-size photo.
 */
fun shrinkWallpaper(file: File): Bitmap? = runCatching {
    val bitmap = decodeUpright(file) ?: error("not a picture Android can read")
    val scale = MAX_SIDE_PX.toFloat() / maxOf(bitmap.width, bitmap.height)
    val fitted = if (scale < 1f) {
        Bitmap.createScaledBitmap(bitmap, (bitmap.width * scale).toInt(), (bitmap.height * scale).toInt(), true)
            .also { if (it !== bitmap) bitmap.recycle() }
    } else {
        bitmap
    }
    val temp = File(file.path + ".tmp")
    temp.outputStream().use { fitted.compress(Bitmap.CompressFormat.JPEG, WALLPAPER_QUALITY, it) }
    if (!temp.renameTo(file)) {
        temp.delete()
        error("could not replace the picked file")
    }
    fitted
}.onFailure { AyanaLog.error("look", "could not prepare the wallpaper", it) }.getOrNull()

private const val WALLPAPER_QUALITY = 92

private fun decodeWallpaper(file: File): ImageBitmap? = decodeUpright(file)?.asImageBitmap()

/** The picture at no more than about [MAX_SIDE_PX] on its long side, turned upright as the camera saved it. */
private fun decodeUpright(file: File): Bitmap? = runCatching {
    val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true }
    BitmapFactory.decodeFile(file.path, bounds)
    var sample = 1
    while (maxOf(bounds.outWidth, bounds.outHeight) / (sample * 2) >= MAX_SIDE_PX) sample *= 2
    val decoded = BitmapFactory.decodeFile(file.path, BitmapFactory.Options().apply { inSampleSize = sample })
        ?: return@runCatching null
    upright(decoded, file)
}.getOrNull()

private fun upright(bitmap: Bitmap, file: File): Bitmap {
    val degrees = when (
        ExifInterface(file.path).getAttributeInt(ExifInterface.TAG_ORIENTATION, ExifInterface.ORIENTATION_NORMAL)
    ) {
        ExifInterface.ORIENTATION_ROTATE_90 -> 90f
        ExifInterface.ORIENTATION_ROTATE_180 -> 180f
        ExifInterface.ORIENTATION_ROTATE_270 -> 270f
        else -> return bitmap
    }
    val matrix = Matrix().apply { postRotate(degrees) }
    return Bitmap.createBitmap(bitmap, 0, 0, bitmap.width, bitmap.height, matrix, true)
        .also { if (it !== bitmap) bitmap.recycle() }
}

/**
 * [source] blurred by [radiusPx] of its own pixels, as a small picture: shrunk until the blur is a
 * few pixels wide, then three box blurs each way (which together come out as a smooth bell).
 * Shown stretched back to size, it looks the same as a full-size blur at a fraction of the work.
 */
private suspend fun blurredWallpaper(image: ImageBitmap, radiusPx: Float, enlarged: Float): ImageBitmap? {
    val job = currentCoroutineContext()[Job]
    return runCatching { blurPicture(image, radiusPx, enlarged) { job?.ensureActive() } }
        .onFailure { if (it is CancellationException) throw it }
        .onFailure { AyanaLog.error("look", "could not blur the wallpaper", it) }
        .getOrNull()
}

/**
 * The work of the blur, stopping when [stillWanted] says it is no longer wanted (a slider moved
 * on). Never on more pixels than the screen shows: a picture larger than the screen is shrunk to
 * it first, whatever the blur.
 */
private fun blurPicture(image: ImageBitmap, radiusPx: Float, enlarged: Float, stillWanted: () -> Unit): ImageBitmap {
    val source = image.asAndroidBitmap()
    val sigma = radiusPx * BLUR_SIGMA_PER_RADIUS + 0.5f
    val toScreen = if (enlarged in 0f..1f && enlarged > 0f) 1f / enlarged else 1f
    val shrink = maxOf(sigma / SMALL_SIGMA, toScreen, 1f)
    val w = (source.width / shrink).roundToInt().coerceAtLeast(1)
    val h = (source.height / shrink).roundToInt().coerceAtLeast(1)
    val small = Bitmap.createScaledBitmap(source, w, h, true)
    val pixels = IntArray(w * h)
    small.getPixels(pixels, 0, w, 0, 0, w, h)
    if (small !== source) small.recycle()
    val s = sigma / shrink
    val r = ((sqrt(4 * s * s + 1) - 1) / 2).roundToInt().coerceAtLeast(1)
    val spare = IntArray(w * h)
    repeat(3) {
        boxBlur(pixels, spare, w, h, r, horizontal = true, stillWanted)
        boxBlur(spare, pixels, w, h, r, horizontal = false, stillWanted)
    }
    return Bitmap.createBitmap(pixels, w, h, Bitmap.Config.ARGB_8888).asImageBitmap()
}

/** One pass of a running-sum box blur of radius [r] along rows or columns, edges held. */
private fun boxBlur(from: IntArray, to: IntArray, w: Int, h: Int, r: Int, horizontal: Boolean, stillWanted: () -> Unit) {
    val lines = if (horizontal) h else w
    val length = if (horizontal) w else h
    val step = if (horizontal) 1 else w
    val span = 2 * r + 1
    for (line in 0 until lines) {
        if (line % CHECK_EVERY_LINES == 0) stillWanted()
        val start = if (horizontal) line * w else line
        var a = 0; var red = 0; var green = 0; var blue = 0
        for (k in -r..r) {
            val c = from[start + k.coerceIn(0, length - 1) * step]
            a += c ushr 24; red += (c shr 16) and 0xFF; green += (c shr 8) and 0xFF; blue += c and 0xFF
        }
        for (i in 0 until length) {
            to[start + i * step] = ((a / span) shl 24) or ((red / span) shl 16) or ((green / span) shl 8) or (blue / span)
            val out = from[start + (i - r).coerceIn(0, length - 1) * step]
            val come = from[start + (i + r + 1).coerceIn(0, length - 1) * step]
            a += (come ushr 24) - (out ushr 24)
            red += ((come shr 16) and 0xFF) - ((out shr 16) and 0xFF)
            green += ((come shr 8) and 0xFF) - ((out shr 8) and 0xFF)
            blue += (come and 0xFF) - (out and 0xFF)
        }
    }
}

/** How often, in lines, the blur asks whether it is still wanted. */
private const val CHECK_EVERY_LINES = 32

/** How the platform turns a blur radius into the width of its bell. */
private const val BLUR_SIGMA_PER_RADIUS = 0.57735f

/** How wide the bell is kept in the small picture: wide enough to stretch back smoothly. */
private const val SMALL_SIGMA = 3f
