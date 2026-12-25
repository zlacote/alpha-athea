package iatheiya.ayana.ui.liquid

import android.graphics.RenderEffect
import android.graphics.RuntimeShader
import android.graphics.Shader
import android.os.Build
import androidx.annotation.RequiresApi
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.asComposeRenderEffect
import androidx.compose.ui.platform.LocalDensity
import iatheiya.ayana.util.AyanaLog
import kotlin.math.cos
import kotlin.math.max
import kotlin.math.min
import kotlin.math.sqrt
import kotlin.math.sin

/**
 * One lens: a RuntimeShader that bends the recorded backdrop inside a rounded rectangle.
 * Each glass surface owns its own instance, so uniforms never collide.
 *
 * Android copies a RuntimeShader's uniforms into the RenderEffect when the effect is
 * created. Setting them afterwards left every parameter at zero, so the lens never drew.
 * The effect is therefore rebuilt whenever one of the parameters changes.
 */
internal class LensEffect(
    private val shader: RuntimeShader,
    private val density: Float,
) {
    private var applied: FloatArray? = null
    private var effect: androidx.compose.ui.graphics.RenderEffect? = null

    /**
     * The render effect for a surface of [size], rebuilt only when a parameter changed.
     * A [flat] surface, such as a bar that spans an edge, keeps its blur but is neither bent
     * nor lit: along a straight edge the bend and the highlight read as a bright line.
     * [bottomRadiusPx] rounds the two bottom corners differently, for a panel that is
     * rounded on top only; without it the lens drew round corners the shape does not have.
     */
    fun effectFor(
        size: Size,
        cornerRadiusPx: Float,
        flat: Boolean = false,
        bottomRadiusPx: Float = cornerRadiusPx,
    ): androidx.compose.ui.graphics.RenderEffect {
        val bent = GlassTuning.enabled && !flat
        val angle = GlassTuning.lightAngleDeg * DEGREES_TO_RADIANS
        val values = floatArrayOf(
            size.width,
            size.height,
            cornerRadiusPx,
            GlassTuning.bezelDp * density,
            if (bent) GlassTuning.bendDp * density else 0f,
            if (bent) GlassTuning.chroma else 0f,
            GlassTuning.highlightWidthDp * density,
            if (bent) GlassTuning.highlightStrength else 0f,
            cos(angle),
            sin(angle),
            GlassTuning.blurDp * density,
            bottomRadiusPx,
        )
        val previous = applied
        val cached = effect
        if (cached != null && previous != null && values.contentEquals(previous)) return cached

        shader.setFloatUniform("lensSize", values[0], values[1])
        shader.setFloatUniform("cornerRadius", values[2])
        shader.setFloatUniform("bottomRadius", values[11])
        shader.setFloatUniform("bezel", values[3])
        shader.setFloatUniform("bend", values[4])
        shader.setFloatUniform("chroma", values[5])
        shader.setFloatUniform("highlightWidth", values[6])
        shader.setFloatUniform("highlightStrength", values[7])
        shader.setFloatUniform("lightDir", values[8], values[9])
        val blurPx = values[10].coerceAtLeast(0.01f)
        // The backdrop is blurred first, then the lens bends the blurred image.
        val built = RenderEffect.createChainEffect(
            RenderEffect.createRuntimeShaderEffect(shader, "content"),
            steadyBlur(blurPx),
        ).asComposeRenderEffect()
        applied = values
        effect = built
        return built
    }
}

/**
 * The lens for this surface, or null below Android 13 where RuntimeShader does not exist.
 * The density is needed to turn the dp parameters into pixels.
 */
@Composable
internal fun rememberLensEffect(): LensEffect? {
    val density = LocalDensity.current.density
    return remember(density) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.TIRAMISU) null else createLensEffect(density)
    }
}

@RequiresApi(Build.VERSION_CODES.TIRAMISU)
private fun createLensEffect(density: Float): LensEffect? = try {
    val effect = LensEffect(RuntimeShader(LENS_AGSL), density)
    AyanaLog.log("glass", "refraction shader ready")
    effect
} catch (e: Exception) {
    AyanaLog.error("glass", "refraction shader failed to compile; glass is shown without refraction", e)
    null
}

private const val DEGREES_TO_RADIANS = 0.017453292f

/**
 * A blur of [radiusPx] that holds still while the content under it moves.
 *
 * A strong blur is not computed at full size: the picture is shrunk (by 2, 4, 8...), blurred and
 * stretched back. The grid it is shrunk on stays put while the chat scrolls under it, so a thin
 * line of text fell on that grid differently from one pixel to the next and the blur flickered:
 * lines pulsing brighter and dimmer as the text slid by. Here the detail too fine for that grid is
 * softened first, at full size, so nothing is left for the grid to catch; the main blur is reduced
 * by as much, so the two together blur exactly as much as asked.
 */
@RequiresApi(Build.VERSION_CODES.S)
internal fun steadyBlur(radiusPx: Float): RenderEffect = steadyBlurOf(radiusToSigma(radiusPx))

/**
 * The same blur for a picture already shrunk by [shrunk] each way and stretched back afterwards,
 * which spreads it a little by itself.
 */
@RequiresApi(Build.VERSION_CODES.S)
internal fun steadyBlur(radiusPx: Float, shrunk: Int): RenderEffect {
    val sigma = radiusToSigma(radiusPx)
    // The mean over the points put together, and the stretching between two of them.
    val own = (shrunk * shrunk - 1) / 12f + shrunk * shrunk / 6f
    return steadyBlurOf(sqrt(max(sigma * sigma - own, 0f)) / shrunk)
}

@RequiresApi(Build.VERSION_CODES.S)
private fun steadyBlurOf(sigma: Float): RenderEffect {
    var shrink = 1f
    while (sigma / shrink > FULL_SIZE_SIGMA) shrink *= 2f
    if (shrink == 1f) {
        val radius = sigmaToRadius(sigma)
        return RenderEffect.createBlurEffect(radius, radius, Shader.TileMode.CLAMP)
    }
    val preSigma = min(PRE_SIGMA_PER_SHRINK * shrink, FULL_SIZE_SIGMA - 0.5f)
    val mainSigma = sqrt(max(sigma * sigma - preSigma * preSigma, MIN_SIGMA * MIN_SIGMA))
    val pre = sigmaToRadius(preSigma)
    val main = sigmaToRadius(mainSigma)
    return RenderEffect.createChainEffect(
        RenderEffect.createBlurEffect(main, main, Shader.TileMode.CLAMP),
        RenderEffect.createBlurEffect(pre, pre, Shader.TileMode.CLAMP),
    )
}

// How Android turns a blur radius into the spread of the blur, and back.
private fun radiusToSigma(radius: Float): Float = 0.57735f * radius + 0.5f
private fun sigmaToRadius(sigma: Float): Float = ((sigma - 0.5f) / 0.57735f).coerceAtLeast(0.01f)

/** The largest spread blurred at full size; a larger one is blurred on a shrunk picture. */
private const val FULL_SIZE_SIGMA = 4f
/** How much fine detail is softened first, per step the picture is shrunk by. */
private const val PRE_SIGMA_PER_SHRINK = 0.5f
private const val MIN_SIGMA = 0.6f

/**
 * Lens in AGSL. Inside a rounded rectangle the backdrop is sampled from nearer the
 * centre, so it is magnified toward the rim. The bend follows a circular profile:
 * strongest at the rim and falling to zero across the bezel, and toward the middle line of a
 * slim surface it fades out, so the two halves join without a seam. Each colour channel
 * is sampled at a slightly different offset, which gives the prismatic fringe.
 * A thin highlight catches the rim on the side that faces the light.
 * Outside the lens the backdrop passes through untouched.
 */
private const val LENS_AGSL = """
uniform shader content;
uniform float2 lensSize;
uniform float cornerRadius;
uniform float bottomRadius;
uniform float bezel;
uniform float bend;
uniform float chroma;
uniform float highlightWidth;
uniform float highlightStrength;
uniform float2 lightDir;

float roundBoxSdf(float2 p, float2 halfSize, float r) {
    float2 d = abs(p) - halfSize + float2(r);
    return length(max(d, float2(0.0))) + min(max(d.x, d.y), 0.0) - r;
}

// The slope of the glass: which way its surface falls toward the rim, and how steeply, as one
// surface over the whole shape. It is the gradient of a smoothed distance to the edge.
//
// The distance of a rounded rectangle is built in one quarter and mirrored (the abs()), and its
// gradient turns over where the quarters meet: along the middle lines, and across each corner's
// diagonal. Taken as it is, the outward direction jumped there, from left to right or from up to
// down, and a strong bend tore the picture along those lines: a round button fell into four
// pieces, a long one into two. Here the mirror is a smooth one, sqrt(x*x + e*e), so on a middle
// line the slope across it passes through zero instead of turning over; and the two edge
// distances are blended with a soft maximum, so across a diagonal the direction turns smoothly.
// Where the halves meet the slope is flat, and so is the bend: the picture runs through unbroken.
// Its length is at most 1, at the rim.
float2 glassSlope(float2 p, float2 halfSize, float r, float softness) {
    float2 e = float2(softness);
    float2 smoothAbs = sqrt(p * p + e * e);
    float2 d = smoothAbs - halfSize + float2(r);
    float2 k = d / softness;
    float2 soft = softness * (max(k, float2(0.0)) + log(float2(1.0) + exp(-abs(k))));
    return normalize(soft + float2(1e-4)) * (p / smoothAbs);
}

// 1 at the rim, 0 at the inner edge of the bezel, along a quarter circle.
float circleMap(float x) {
    return 1.0 - sqrt(max(1.0 - x * x, 0.0));
}

half4 main(float2 xy) {
    float2 halfSize = lensSize * 0.5;
    float2 p = xy - halfSize;
    // The top corners take cornerRadius, the bottom ones bottomRadius.
    float r = min(p.y < 0.0 ? cornerRadius : bottomRadius, min(halfSize.x, halfSize.y));
    // A panel with a square bottom is docked: its lower edge runs under the screen's edge or the
    // keyboard. It is not a rim, so it is neither bent nor lit; only the sides and the top are.
    if (bottomRadius < 0.5 && p.y > 0.0) {
        p.y = 0.0;
    }
    float sdf = roundBoxSdf(p, halfSize, r);
    half4 backdrop = content.eval(xy);
    if (sdf > 1.0) {
        return backdrop;
    }
    float minHalf = min(halfSize.x, halfSize.y);
    float bezelWidth = min(bezel, minHalf);
    // Inside the bezel the glass is flat and unlit: nothing below would change the backdrop.
    if (-sdf >= max(bezelWidth, highlightWidth)) {
        return backdrop;
    }
    float2 slope = glassSlope(p, halfSize, r, max(bezelWidth * 0.25, 1.0));
    // The direction alone, for the light; the bend and the fringe follow the slope itself.
    float2 n = normalize(slope + float2(1e-6));

    float depth = clamp(-sdf / bezelWidth, 0.0, 1.0);
    float edge = circleMap(1.0 - depth);

    // Near the middle of a slim surface (a pill with a wide bezel), the bezels from both sides
    // meet and the outward direction turns over, from up to down: the two halves bent their
    // pictures away from each other there and met in a hard line. Everything the bezel does
    // fades out smoothly toward that middle line, so the halves run into each other without one,
    // while toward the rim the bend, the fringe and the highlight keep their full strength.
    float toMiddle = minHalf + sdf;
    // Over the last 45% of the way to the middle line.
    float joined = smoothstep(0.0, minHalf * 0.45, toMiddle);

    float shift = bend * edge * joined;

    // The chromatic fringe splits the channels along the normal near the rim. It is
    // scaled to real pixels and keyed to the edge, not to the bend, so it stays visible
    // even with little or no bend. 14px at full strength reads clearly at the rim.
    float spread = chroma * edge * 14.0 * joined;
    half rChannel = content.eval(xy - slope * (shift + spread)).r;
    half gChannel = content.eval(xy - slope * shift).g;
    half bChannel = content.eval(xy - slope * (shift - spread)).b;
    half3 refracted = half3(rChannel, gChannel, bChannel);

    // The highlight is brightest where the rim faces the light and fades around the edge, and
    // toward the middle line as the bend does.
    float2 light = normalize(lightDir);
    float facing = max(dot(n, -light), 0.0) * min(length(slope), 1.0);
    float rimBand = 1.0 - smoothstep(0.0, highlightWidth, -sdf);
    refracted += half3(facing * facing * rimBand * joined * highlightStrength);

    float alpha = 1.0 - smoothstep(-0.75, 0.75, sdf);
    return half4(mix(backdrop.rgb, refracted, alpha), backdrop.a);
}
"""
