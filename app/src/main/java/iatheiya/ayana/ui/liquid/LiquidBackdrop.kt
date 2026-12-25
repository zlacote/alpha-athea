package iatheiya.ayana.ui.liquid

import androidx.compose.material3.MaterialTheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.compositionLocalOf
import androidx.compose.runtime.mutableStateListOf
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import android.os.Build
import androidx.compose.ui.draw.drawBehind
import androidx.compose.ui.draw.drawWithCache
import androidx.compose.ui.draw.drawWithContent
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.geometry.toRect
import androidx.compose.ui.graphics.asComposeRenderEffect
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.Shape
import androidx.compose.ui.graphics.drawscope.ContentDrawScope
import androidx.compose.ui.graphics.drawscope.DrawScope
import androidx.compose.ui.graphics.drawscope.clipPath
import androidx.compose.ui.graphics.drawscope.clipRect
import androidx.compose.ui.graphics.drawscope.drawIntoCanvas
import androidx.compose.ui.graphics.nativeCanvas
import androidx.compose.ui.graphics.drawscope.scale
import androidx.compose.ui.graphics.drawscope.translate
import androidx.compose.ui.graphics.layer.CompositingStrategy
import androidx.compose.ui.graphics.layer.GraphicsLayer
import androidx.compose.ui.graphics.layer.drawLayer
import androidx.compose.ui.graphics.rememberGraphicsLayer
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.layout.positionInRoot
import androidx.compose.ui.layout.findRootCoordinates
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.IntSize
import androidx.compose.ui.unit.dp
import iatheiya.ayana.ui.theme.drawInnerRim
import iatheiya.ayana.ui.theme.glassWash
import iatheiya.ayana.ui.theme.glass
import iatheiya.ayana.ui.theme.glassFill
import iatheiya.ayana.ui.theme.solidChrome
import iatheiya.ayana.ui.theme.toPath
import iatheiya.ayana.ui.theme.Ui
import kotlin.math.ceil
import kotlin.math.roundToInt

/**
 * The content that glass surfaces refract. Content marked with [liquidBackdrop] is
 * recorded into [layer]; every [liquidGlass] surface draws that recording through
 * its own lens, so several glass elements can bend the same content.
 *
 * Architecture follows KMPLiquidGlass (Apache-2.0, see NOTICE): a layer backdrop
 * that glass surfaces sample. It is rebuilt on public Compose APIs.
 */
class LiquidBackdrop internal constructor(internal val layer: GraphicsLayer) {

    /**
     * Window-root position of the recorded content. Glass surfaces subtract it to align. It is
     * snapshot state so a glass surface redraws the moment its position is known — without it the
     * first draw used a stale zero offset (sampling empty pixels) and nothing short of an unrelated
     * redraw, such as leaving and re-entering the app, ever corrected it.
     */
    internal var rootOrigin: Offset by mutableStateOf(Offset.Zero)

    /** The window's size, to tell an edge of the recorded content at the screen's edge from one inside it. */
    internal var windowSize: IntSize by mutableStateOf(IntSize.Zero)

    /** Lights over the content, kept out of the recording (see [backdropLight]). */
    internal val lights = mutableStateListOf<BackdropLight>()
}

/** Something that changes every frame, laid over a backdrop's content: see [backdropLight]. */
class BackdropLight internal constructor(internal val layer: GraphicsLayer) {
    internal var rootOrigin: Offset by mutableStateOf(Offset.Zero)
}

/**
 * Marks this element as a light over [backdrop]'s content (the glow of a running command): it is
 * drawn as it is, outside the backdrop, and only the glass it lies under draws it too. Inside the
 * backdrop, each of its frames changed the whole recording, and every glass sampling it (the
 * composer, the keys, the buttons) was drawn and blurred again in every frame, wherever it was.
 * Put it outside the subtree marked with [liquidBackdrop], where it would otherwise have been
 * drawn last. Whatever changes from frame to frame should be inside it in a layer of its own (an
 * alpha in a graphicsLayer), so the light is recorded once and only that layer changes.
 */
@Composable
fun Modifier.backdropLight(backdrop: LiquidBackdrop?): Modifier {
    if (backdrop == null) return this
    val layer = rememberGraphicsLayer()
    val light = remember(layer) { BackdropLight(layer) }
    DisposableEffect(backdrop, light) {
        backdrop.lights.add(light)
        onDispose { backdrop.lights.remove(light) }
    }
    return this
        .onGloballyPositioned { light.rootOrigin = it.positionInRoot() }
        .drawWithContent {
            val pixels = IntSize(size.width.roundToInt(), size.height.roundToInt())
            layer.record(this@drawWithContent, layoutDirection, pixels) { drawContentInto(this@drawWithContent) }
            drawLayer(layer)
        }
}

/** The backdrop that glass surfaces below this point refract. Null means plain glass. */
val LocalLiquidBackdrop = compositionLocalOf<LiquidBackdrop?> { null }

/**
 * With [kept] the recording is drawn once in a frame, into a picture of its own, and everything
 * that samples it takes from that picture. Otherwise each draws all of the content again, with
 * whatever blurs are in it: under a panel, two buttons and the lines between the keys, the soft
 * edges of the chat were blurred anew for every one of them. It costs a picture of the screen's
 * size, so it is for a backdrop that has soft edges in it or under them, or many who sample it.
 */
@Composable
fun rememberLiquidBackdrop(kept: Boolean = false): LiquidBackdrop {
    val layer = rememberGraphicsLayer().apply {
        compositingStrategy = if (kept) CompositingStrategy.Offscreen else CompositingStrategy.Auto
    }
    return remember(layer) { LiquidBackdrop(layer) }
}

/**
 * Marks this subtree as backdrop content: it is drawn normally and recorded for glass.
 * [background] is painted inside the recording too. A background set on a parent is
 * not part of this subtree, so glass would sample transparent pixels and show nothing.
 */
fun Modifier.liquidBackdrop(backdrop: LiquidBackdrop, background: Color = Color.Unspecified): Modifier =
    onGloballyPositioned {
        backdrop.rootOrigin = it.positionInRoot()
        backdrop.windowSize = it.findRootCoordinates().size
    }
        .drawWithContent {
            val pixels = IntSize(size.width.roundToInt(), size.height.roundToInt())
            backdrop.layer.record(this@drawWithContent, layoutDirection, pixels) {
                if (background != Color.Unspecified) drawRect(background)
                drawContentInto(this@drawWithContent)
            }
            drawLayer(backdrop.layer)
        }

/**
 * Draws the children of [content] into the canvas this recording draws to. A plain
 * `drawContent()` called inside a record goes to the screen canvas instead, so the
 * recording stayed empty and glass sampled nothing.
 */
internal fun DrawScope.drawContentInto(content: ContentDrawScope) {
    val screen = content.drawContext.canvas
    content.drawContext.canvas = drawContext.canvas
    try {
        content.drawContent()
    } finally {
        content.drawContext.canvas = screen
    }
}

/** Where a glass surface sits in window coordinates, updated during layout. Snapshot state so the
 *  draw re-runs with the right offset as soon as layout reports the position. */
private class GlassPlacement {
    var rootOrigin: Offset by mutableStateOf(Offset.Zero)
}

/**
 * Glass surface that refracts [backdrop] inside [shape]. With a null backdrop it is
 * the plain glass of [iatheiya.ayana.ui.theme.glass]. Below Android 13 the backdrop
 * is shown without the bend, still with the base and the rim. [flat] surfaces, such as
 * bars along a screen edge, are blurred but not bent or highlighted; see [LensEffect.effectFor].
 */
@Composable
fun Modifier.liquidGlass(
    backdrop: LiquidBackdrop?,
    shape: Shape,
    cornerRadius: Dp,
    lit: Boolean = true,
    strong: Boolean = false,
    clear: Boolean = false,
    flat: Boolean = false,
    /** The radius of the two bottom corners, when they differ from the top ones. */
    bottomCornerRadius: Dp = cornerRadius,
    /**
     * More to see, laid over [backdrop] where it lies on screen: glass above other glass (a
     * panel over the composer) sees that glass and its words too, not only what is behind both.
     */
    over: LiquidBackdrop? = null,
): Modifier {
    // A render effect is only drawn through an offscreen buffer; without it the lens is dropped.
    val lensLayer = rememberGraphicsLayer().apply {
        compositingStrategy = CompositingStrategy.Offscreen
    }
    val lensEffect = rememberLensEffect()
    val placement = remember { GlassPlacement() }
    // Glass switched off: the whole interface falls back to one solid, opaque
    // tone (the tone the menus use) rather than going translucent.
    if (!GlassTuning.enabled) {
        return solidChrome(shape, MaterialTheme.colorScheme.surfaceContainerHigh, lit)
    }
    // Glass on, but this surface has no backdrop to sample: non-refracting glass.
    if (backdrop == null) return glass(shape, lit, strong, clear)
    val fill = glassFill(strong, clear)
    // The fill under the lens is a white sheen over the lensed backdrop.
    val sheen = Color.White.copy(alpha = GlassTuning.fillAlpha)
    val rim = Color.White.copy(alpha = GlassTuning.rimAlpha)
    return this
        .onGloballyPositioned { placement.rootOrigin = it.positionInRoot() }
        .drawWithCache {
            val path = shape.createOutline(size, layoutDirection, this).toPath()
            val rimWidth = 1.dp.toPx()
            val radiusPx = cornerRadius.toPx()
            val bottomRadiusPx = bottomCornerRadius.toPx()
            val pixels = IntSize(size.width.roundToInt(), size.height.roundToInt())
            onDrawWithContent {
                // Record the backdrop, moved so that it lines up with this surface.
                val offset = placement.rootOrigin - backdrop.rootOrigin
                lensLayer.record(this@onDrawWithContent, layoutDirection, pixels) {
                    drawBackdropMirrored(backdrop, offset)
                    if (over != null) {
                        val above = placement.rootOrigin - over.rootOrigin
                        translate(-above.x, -above.y) { drawLayer(over.layer) }
                    }
                }
                if (lensEffect != null) {
                    val effect = lensEffect.effectFor(size, radiusPx, flat, bottomRadiusPx)
                    if (lensLayer.renderEffect != effect) lensLayer.renderEffect = effect
                }
                clipPath(path) { drawLayer(lensLayer) }
                drawPath(path, color = fill)
                glassWash()?.let { drawPath(path, color = it) }
                drawPath(path, color = sheen)
                if (lit) drawInnerRim(path, rim, rimWidth)
                drawContent()
            }
        }
}

/**
 * Draws [backdrop], moved by [offset], and where this surface, [area] large, runs past it (a
 * panel spilling over the screen's edge) fills the rest with the content mirrored at that edge.
 * Left empty, the blur mixed the empty pixels in, and the glass faded out toward that edge.
 */
private fun DrawScope.drawBackdropMirrored(backdrop: LiquidBackdrop, offset: Offset, area: Size = size) {
    val layer = backdrop.layer
    // Mirrored only past an edge of the content that lies at the screen's edge. One inside the
    // screen is a page sliding away (a back gesture): past it lies the page coming out from under,
    // which the glass shows as it is; mirrored, the page leaving showed there turned over, its
    // title backwards in the back button.
    val window = backdrop.windowSize
    val at = backdrop.rootOrigin
    val known = window.width > 0 && window.height > 0
    val leftAtEdge = !known || at.x <= EDGE_SLOP
    val topAtEdge = !known || at.y <= EDGE_SLOP
    val rightAtEdge = !known || at.x + layer.size.width >= window.width - EDGE_SLOP
    val bottomAtEdge = !known || at.y + layer.size.height >= window.height - EDGE_SLOP
    val left = -offset.x
    val top = -offset.y
    val right = left + layer.size.width
    val bottom = top + layer.size.height
    fun content() = translate(left, top) { drawLayer(layer) }
    content()
    if (layer.size.width <= 0 || layer.size.height <= 0) return
    if (bottomAtEdge && bottom < area.height) {
        clipRect(0f, bottom, area.width, area.height) { scale(1f, -1f, pivot = Offset(0f, bottom)) { content() } }
    }
    if (topAtEdge && top > 0f) {
        clipRect(0f, 0f, area.width, top) { scale(1f, -1f, pivot = Offset(0f, top)) { content() } }
    }
    if (leftAtEdge && left > 0f) {
        clipRect(0f, 0f, left, area.height) { scale(-1f, 1f, pivot = Offset(left, 0f)) { content() } }
    }
    if (rightAtEdge && right < area.width) {
        clipRect(right, 0f, area.width, area.height) { scale(-1f, 1f, pivot = Offset(right, 0f)) { content() } }
    }
    // The lights over the content, only those that reach this surface: a surface they do not reach
    // does not draw them, so their changes do not touch it.
    val here = at + offset
    for (light in backdrop.lights) {
        val from = light.rootOrigin - here
        val lit = light.layer.size
        if (lit.width <= 0 || lit.height <= 0) continue
        if (from.x >= area.width || from.y >= area.height || from.x + lit.width <= 0f || from.y + lit.height <= 0f) continue
        translate(from.x, from.y) { drawLayer(light.layer) }
    }
}

/**
 * A strongly blurred copy of a part of a backdrop. A strong blur leaves nothing finer than a few
 * pixels, so it is made on a picture four times smaller each way, for a sixteenth of the work, and
 * stretched back as it is drawn. The picture is halved twice: each point is the plain mean of the
 * sixteen under it, so text sliding by does not make the blur flicker.
 */
private class SoftCopy(private val half: GraphicsLayer, private val small: GraphicsLayer, private val done: GraphicsLayer) {
    private var radius = Float.NaN
    private var margin = 0

    init {
        half.compositingStrategy = CompositingStrategy.Offscreen
        // The blur once in a frame, however many show parts of it.
        done.compositingStrategy = CompositingStrategy.Offscreen
    }

    /**
     * Records [backdrop] from [offset] on, [area] large, blurred by [blurPx]. A margin around it
     * makes the blur at its edges of what really lies next to them. [over] is drawn on the small
     * picture before it is blurred, in the coordinates of [area].
     */
    fun record(scope: DrawScope, backdrop: LiquidBackdrop, offset: Offset, area: Size, blurPx: Float, over: DrawScope.(Rect) -> Unit = {}) {
        if (radius != blurPx) {
            radius = blurPx
            small.renderEffect = steadyBlur(blurPx, SHRINK).asComposeRenderEffect()
        }
        val margin = ceil(blurPx * 2 / SHRINK).toInt() * SHRINK
        this.margin = margin
        val width = ceil((area.width + margin * 2) / SHRINK).toInt()
        val height = ceil((area.height + margin * 2) / SHRINK).toInt()
        val whole = Size(width * SHRINK.toFloat(), height * SHRINK.toFloat())
        half.record(scope, scope.layoutDirection, IntSize(width * 2, height * 2)) {
            scale(2f / SHRINK, pivot = Offset.Zero) {
                drawBackdropMirrored(backdrop, offset - Offset(margin.toFloat(), margin.toFloat()), whole)
            }
        }
        small.record(scope, scope.layoutDirection, IntSize(width, height)) {
            scale(0.5f, pivot = Offset.Zero) { drawLayer(half) }
            scale(1f / SHRINK, pivot = Offset.Zero) {
                translate(margin.toFloat(), margin.toFloat()) {
                    over(Rect(Offset(-margin.toFloat(), -margin.toFloat()), whole))
                }
            }
        }
        done.record(scope, scope.layoutDirection, IntSize(width, height)) { drawLayer(small) }
    }

    /** Draws what lies [at] in the recorded area, over all of [scope]. */
    fun draw(scope: DrawScope, at: Offset = Offset.Zero) = with(scope) {
        clipRect {
            translate(-at.x - margin, -at.y - margin) {
                scale(SHRINK.toFloat(), pivot = Offset.Zero) { drawLayer(done) }
            }
        }
    }

    private companion object {
        const val SHRINK = 4
    }
}

@Composable
private fun rememberSoftCopy(): SoftCopy {
    val half = rememberGraphicsLayer()
    val small = rememberGraphicsLayer()
    val done = rememberGraphicsLayer()
    return remember(half, small, done) { SoftCopy(half, small, done) }
}

/**
 * The gaps inside a glass panel, such as the line between the composer and the key row and those
 * between the keys. They are not cut out to the page (text behind would show through, sharp) and
 * not left as glass: they show the backdrop under a much stronger blur, without the glass fill. So
 * the surface reads as parts of one panel, while nothing behind it is legible. The backdrop is
 * blurred once for all of them ([gapBlurSource] around them), and each gap shows its own part
 * ([sharedGap]).
 *
 * With glass off, or where the blur cannot be drawn (before Android 12), a gap is a plain cutout
 * in the page colour ([plainGap]), like the dividers in the settings cards.
 */
class GapBlur private constructor(private val copy: SoftCopy) {
    internal var rootOrigin: Offset by mutableStateOf(Offset.Zero)

    internal fun record(scope: DrawScope, backdrop: LiquidBackdrop) =
        copy.record(scope, backdrop, rootOrigin - backdrop.rootOrigin, scope.size, with(scope) { GAP_BLUR.toPx() })

    internal fun draw(scope: DrawScope, rootOrigin: Offset) = copy.draw(scope, rootOrigin - this.rootOrigin)

    companion object {
        @Composable
        internal fun remembered(): GapBlur {
            val copy = rememberSoftCopy()
            return remember(copy) { GapBlur(copy) }
        }
    }
}

@Composable
fun rememberGapBlur(): GapBlur = GapBlur.remembered()

private val GAP_BLUR = 24.dp

/** How near the screen's edge, in pixels, an edge of the recorded content counts as at it. */
private const val EDGE_SLOP = 1f

private fun gapsBlur(backdrop: LiquidBackdrop?): Boolean =
    GlassTuning.enabled && backdrop != null && Build.VERSION.SDK_INT >= Build.VERSION_CODES.S

/** Blurs [backdrop] under this element into [gaps], for the gaps inside it to show. Draws nothing itself. */
fun Modifier.gapBlurSource(backdrop: LiquidBackdrop?, gaps: GapBlur): Modifier {
    if (backdrop == null || !gapsBlur(backdrop)) return this
    return this
        .onGloballyPositioned { gaps.rootOrigin = it.positionInRoot() }
        .drawBehind { gaps.record(this, backdrop) }
}

/** A gap showing its part of [gaps]; where there is no blur to show, a [plainGap]. */
@Composable
fun Modifier.sharedGap(backdrop: LiquidBackdrop?, gaps: GapBlur): Modifier {
    val placement = remember { GlassPlacement() }
    if (!gapsBlur(backdrop)) return plainGap()
    return this
        .onGloballyPositioned { placement.rootOrigin = it.positionInRoot() }
        .drawBehind { gaps.draw(this, placement.rootOrigin) }
}

/** A gap that is a cutout in the page colour. */
@Composable
fun Modifier.plainGap(): Modifier {
    val cutout = MaterialTheme.colorScheme.background
    return drawBehind { drawRect(cutout) }
}

/** Which edge of the screen a soft edge leans against. */
enum class Edge { Top, Bottom }

/*
 * The soft edge at the top and bottom of a scrolling place: what is behind it blurs ([edgeBlur])
 * and darkens ([edgeDim]), most at the very edge, fading out on a curve with no line where it
 * starts. Both draw what lies under them, recorded into a backdrop of its own, and sit inside the
 * backdrop that glass over them sees, so that glass shows the edge blurred and dark as it is on
 * screen. One set of numbers ([Ui.edgeFadeExtent], [Ui.edgeDimAlpha], [Ui.edgeBlur]) for every
 * such edge. Their gradients are dithered: on a dark panel a plain one showed in stripes.
 *
 * [reach] is how much of the edge's height it covers now, from the edge out: 1 is all of it. An
 * edge that comes in as a list leaves its top grows down from the edge, rather than fading in.
 */

/** The darkening of a soft edge, [peak] dark at the edge itself. */
fun Modifier.edgeDim(edge: Edge, reach: () -> Float = { 1f }, peak: Float = Ui.edgeDimAlpha): Modifier = drawWithCache {
    val shade = EdgeShade(edge, peak, fullFrom = EDGE_FULL_FROM, smoother = false)
    onDrawBehind {
        val length = size.height * reach().coerceIn(0f, 1f)
        if (length < 1f || size.width <= 0f) return@onDrawBehind
        val start = if (edge == Edge.Top) 0f else size.height - length
        drawIntoCanvas { shade.draw(it.nativeCanvas, size.toRect(), start, length) }
    }
}

/**
 * The blur of a soft edge: [backdrop] blurred, shown through a mask that is whole at the edge and
 * fades out, over a shorter reach than the darkening and on a gentler curve, so it has no onset
 * to be seen. It works with glass off too; only before Android 12, with no blur to draw, is it
 * left out.
 */
@Composable
fun Modifier.edgeBlur(
    edge: Edge,
    backdrop: LiquidBackdrop?,
    reach: () -> Float = { 1f },
    blur: Dp = Ui.edgeBlur,
): Modifier {
    val copy = rememberSoftCopy()
    val placement = remember { GlassPlacement() }
    if (backdrop == null || Build.VERSION.SDK_INT < Build.VERSION_CODES.S) return this
    return this
        .onGloballyPositioned { placement.rootOrigin = it.positionInRoot() }
        .drawWithCache {
            val mask = EdgeShade(edge, 1f, fullFrom = 1f, smoother = true, cut = true)
            onDrawBehind {
                val length = size.height * BLUR_REACH * reach().coerceIn(0f, 1f)
                if (size.width <= 0f || length < 1f) return@onDrawBehind
                // The mask lies over the recorded backdrop: whole past the edge, fading away from
                // it, nothing beyond. First masked, then blurred.
                val start = if (edge == Edge.Top) 0f else size.height - length
                copy.record(this, backdrop, placement.rootOrigin - backdrop.rootOrigin, size, blur.toPx()) { whole ->
                    drawIntoCanvas { mask.draw(it.nativeCanvas, whole, start, length) }
                }
                copy.draw(this)
            }
        }
}

/**
 * A dithered black gradient, [peak] strong at [edge] and easing to nothing over the length it is
 * drawn with: whole over the part nearest the edge, then easing out over the last [fullFrom] of
 * it. [smoother] eases with a flatter start and end. As a [cut], it keeps what is under it where
 * it is strong and removes it where it is not.
 */
private class EdgeShade(edge: Edge, peak: Float, fullFrom: Float, smoother: Boolean, cut: Boolean = false) {
    private val matrix = android.graphics.Matrix()
    private val shader: android.graphics.LinearGradient
    private val paint = android.graphics.Paint()

    init {
        val colors = IntArray(EDGE_STOPS + 1)
        val positions = FloatArray(EDGE_STOPS + 1)
        for (i in 0..EDGE_STOPS) {
            val t = i / EDGE_STOPS.toFloat()
            val toward = ((if (edge == Edge.Top) 1f - t else t) / fullFrom).coerceIn(0f, 1f)
            val eased = if (smoother) {
                toward * toward * toward * (toward * (toward * 6f - 15f) + 10f)
            } else {
                toward * toward * (3f - 2f * toward)
            }
            colors[i] = android.graphics.Color.argb((peak * eased * 255f).roundToInt(), 0, 0, 0)
            positions[i] = t
        }
        shader = android.graphics.LinearGradient(0f, 0f, 0f, 1f, colors, positions, android.graphics.Shader.TileMode.CLAMP)
        paint.shader = shader
        paint.isDither = true
        if (cut) paint.blendMode = android.graphics.BlendMode.DST_IN
    }

    /**
     * Draws it [length] long from [start], down the canvas; as a cut, over all of [whole], so that
     * nothing past the gradient is kept.
     */
    fun draw(canvas: android.graphics.Canvas, whole: Rect, start: Float, length: Float) {
        matrix.setScale(1f, length)
        matrix.postTranslate(0f, start)
        shader.setLocalMatrix(matrix)
        if (paint.blendMode == android.graphics.BlendMode.DST_IN) {
            canvas.drawRect(whole.left, whole.top, whole.right, whole.bottom, paint)
        } else {
            canvas.drawRect(whole.left, start, whole.right, start + length, paint)
        }
    }
}

private const val EDGE_STOPS = 32

/** Over what share of its reach, from the far end, the darkening grows to whole; nearer the edge it stays whole. */
private const val EDGE_FULL_FROM = 0.8f

/** How much of an edge's height its blur covers: less than the darkening, which carries the fade on past it. */
private const val BLUR_REACH = 0.7f
