package com.recomp.host

import android.os.Build
import android.view.Display
import android.view.RoundedCorner
import android.view.WindowInsets
import kotlin.math.ceil

/**
 * Pure safe-area calculation for display cutouts (API 29+) and hardware rounded
 * screen corners (API 31+, `WindowInsets.getRoundedCorner` & `Display.getRoundedCorner`).
 *
 * Uses `ceil(R * 0.42)` clearance (strictly beyond the `1 - sqrt(2)/2 ≈ 0.293`
 * pure-circle tangent) so corner controls such as SFL's top-left "File" and
 * top-right red `[x]` clear continuous-curvature tablet corners with a small
 * visual margin, while avoiding wasted horizontal insets when both Kotlin bars
 * are visible and already push the surface away from the corner arcs.
 */
object DisplaySafeAreaPolicy {
    private const val ROUNDED_CORNER_CLEARANCE_RATIO = 0.42

    data class RawDisplayInsets(
        val cutoutLeft: Int = 0,
        val cutoutTop: Int = 0,
        val cutoutRight: Int = 0,
        val cutoutBottom: Int = 0,
        val topLeftRadius: Int = 0,
        val topRightRadius: Int = 0,
        val bottomLeftRadius: Int = 0,
        val bottomRightRadius: Int = 0,
    )

    data class ChromeSafePadding(
        val topBarLeft: Int,
        val topBarTop: Int,
        val topBarRight: Int,
        val bottomBarLeft: Int,
        val bottomBarRight: Int,
        val bottomBarBottom: Int,
        val surfaceLeft: Int,
        val surfaceTop: Int,
        val surfaceRight: Int,
        val surfaceBottom: Int,
    )

    fun roundedCornerChordInset(radiusPx: Int): Int {
        if (radiusPx <= 0) return 0
        return ceil(radiusPx.toDouble() * ROUNDED_CORNER_CLEARANCE_RATIO).toInt()
    }

    fun compute(
        raw: RawDisplayInsets,
        topBarVisible: Boolean,
        bottomBarVisible: Boolean,
    ): ChromeSafePadding {
        val topLeft = roundedCornerChordInset(raw.topLeftRadius)
        val topRight = roundedCornerChordInset(raw.topRightRadius)
        val bottomLeft = roundedCornerChordInset(raw.bottomLeftRadius)
        val bottomRight = roundedCornerChordInset(raw.bottomRightRadius)

        val cLeft = raw.cutoutLeft.coerceAtLeast(0)
        val cTop = raw.cutoutTop.coerceAtLeast(0)
        val cRight = raw.cutoutRight.coerceAtLeast(0)
        val cBottom = raw.cutoutBottom.coerceAtLeast(0)

        val topBarLeft = maxOf(cLeft, topLeft)
        val topBarRight = maxOf(cRight, topRight)
        val topBarTop = maxOf(cTop, topLeft, topRight)

        val bottomBarLeft = maxOf(cLeft, bottomLeft)
        val bottomBarRight = maxOf(cRight, bottomRight)
        val bottomBarBottom = maxOf(cBottom, bottomLeft, bottomRight)

        val surfaceLeft = maxOf(
            cLeft,
            if (topBarVisible) 0 else topLeft,
            if (bottomBarVisible) 0 else bottomLeft,
        )
        val surfaceRight = maxOf(
            cRight,
            if (topBarVisible) 0 else topRight,
            if (bottomBarVisible) 0 else bottomRight,
        )
        val surfaceTop = if (topBarVisible) 0 else maxOf(cTop, topLeft, topRight)
        val surfaceBottom = if (bottomBarVisible) 0 else maxOf(cBottom, bottomLeft, bottomRight)

        return ChromeSafePadding(
            topBarLeft = topBarLeft,
            topBarTop = topBarTop,
            topBarRight = topBarRight,
            bottomBarLeft = bottomBarLeft,
            bottomBarRight = bottomBarRight,
            bottomBarBottom = bottomBarBottom,
            surfaceLeft = surfaceLeft,
            surfaceTop = surfaceTop,
            surfaceRight = surfaceRight,
            surfaceBottom = surfaceBottom,
        )
    }

    fun extractFromWindowInsets(
        insets: WindowInsets?,
        display: Display? = null,
    ): RawDisplayInsets {
        val insetsCutout = insets?.displayCutout
        val displayCutout = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            display?.cutout
        } else {
            null
        }
        val cLeft = maxOf(insetsCutout?.safeInsetLeft ?: 0, displayCutout?.safeInsetLeft ?: 0)
        val cTop = maxOf(insetsCutout?.safeInsetTop ?: 0, displayCutout?.safeInsetTop ?: 0)
        val cRight = maxOf(insetsCutout?.safeInsetRight ?: 0, displayCutout?.safeInsetRight ?: 0)
        val cBottom = maxOf(insetsCutout?.safeInsetBottom ?: 0, displayCutout?.safeInsetBottom ?: 0)

        var rTL = 0
        var rTR = 0
        var rBL = 0
        var rBR = 0
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            rTL = maxOf(
                insets?.getRoundedCorner(RoundedCorner.POSITION_TOP_LEFT)?.radius ?: 0,
                display?.getRoundedCorner(RoundedCorner.POSITION_TOP_LEFT)?.radius ?: 0,
            )
            rTR = maxOf(
                insets?.getRoundedCorner(RoundedCorner.POSITION_TOP_RIGHT)?.radius ?: 0,
                display?.getRoundedCorner(RoundedCorner.POSITION_TOP_RIGHT)?.radius ?: 0,
            )
            rBL = maxOf(
                insets?.getRoundedCorner(RoundedCorner.POSITION_BOTTOM_LEFT)?.radius ?: 0,
                display?.getRoundedCorner(RoundedCorner.POSITION_BOTTOM_LEFT)?.radius ?: 0,
            )
            rBR = maxOf(
                insets?.getRoundedCorner(RoundedCorner.POSITION_BOTTOM_RIGHT)?.radius ?: 0,
                display?.getRoundedCorner(RoundedCorner.POSITION_BOTTOM_RIGHT)?.radius ?: 0,
            )
        }
        return RawDisplayInsets(
            cutoutLeft = cLeft,
            cutoutTop = cTop,
            cutoutRight = cRight,
            cutoutBottom = cBottom,
            topLeftRadius = rTL,
            topRightRadius = rTR,
            bottomLeftRadius = rBL,
            bottomRightRadius = rBR,
        )
    }
}
