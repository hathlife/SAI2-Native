package org.ra3native.icons

import java.awt.image.BufferedImage
import java.io.ByteArrayInputStream
import java.io.File
import javax.imageio.ImageIO
import kotlin.math.abs
import kotlin.math.ceil
import kotlin.math.floor
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt
import kotlin.math.sin
import org.gradle.api.DefaultTask
import org.gradle.api.file.DirectoryProperty
import org.gradle.api.file.RegularFileProperty
import org.gradle.api.provider.Property
import org.gradle.api.tasks.Input
import org.gradle.api.tasks.InputFile
import org.gradle.api.tasks.OutputDirectory
import org.gradle.api.tasks.PathSensitive
import org.gradle.api.tasks.PathSensitivity
import org.gradle.api.tasks.TaskAction

/**
 * Build-time Android launcher icon generation from a user-supplied SAI ICO.
 *
 * This follows the layout policy of vera20k-shell/android/tools/make_launcher_icons.py,
 * but is a pure Kotlin/JVM Gradle task: no Python/Pillow and no checked-in
 * generated launcher PNGs. The ICO and generated resources stay in ignored
 * private/build locations because SAI artwork is not cleared for redistribution.
 */
abstract class GenerateSai2LauncherIcons : DefaultTask() {
    @get:InputFile
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val icoFile: RegularFileProperty

    @get:OutputDirectory
    abstract val outputDirectory: DirectoryProperty

    @get:Input
    abstract val resourceName: Property<String>

    init {
        resourceName.convention("ic_launcher_sai2")
    }

    @TaskAction
    fun generate() {
        val name = resourceName.get()
        require(LAUNCHER_NAME.matches(name)) { "invalid launcher resource name: $name" }
        val source = icoFile.get().asFile
        val frames = IcoDecoder.decode(source.readBytes())
        require(frames.isNotEmpty()) { "${source.path}: no usable icon frames" }
        val largest = frames.maxByOrNull { it.width * it.height }!!
        val red = medianOpaque(largest, 0)
        val green = medianOpaque(largest, 1)
        val blue = medianOpaque(largest, 2)
        val background = "#%02X%02X%02X".format(red, green, blue)

        val output = outputDirectory.get().asFile
        output.deleteRecursively()
        output.mkdirs()
        for ((density, factor) in DENSITIES) {
            val folder = File(output, "mipmap-$density").apply { mkdirs() }
            val legacySize = (LEGACY_DP * factor).roundToInt()
            val legacy = resample(pickFrame(frames, legacySize), legacySize, legacySize)
            writePng(legacy, File(folder, "$name.png"))

            val artworkSize = (SAFE_ZONE_DP * factor).roundToInt()
            val canvasSize = (ADAPTIVE_DP * factor).roundToInt()
            val artwork = resample(pickFrame(frames, artworkSize), artworkSize, artworkSize)
            val foreground = RgbaImage.transparent(canvasSize, canvasSize)
            foreground.blitCentered(artwork)
            writePng(foreground, File(folder, "${name}_foreground.png"))
        }

        val anyDpi = File(output, "mipmap-anydpi-v26").apply { mkdirs() }
        File(anyDpi, "$name.xml").writeText(
            """
            <?xml version="1.0" encoding="utf-8"?>
            <adaptive-icon xmlns:android="http://schemas.android.com/apk/res/android">
                <background android:drawable="@color/${name}_background" />
                <foreground android:drawable="@mipmap/${name}_foreground" />
            </adaptive-icon>
            """.trimIndent() + "\n",
            Charsets.UTF_8,
        )
        val values = File(output, "values").apply { mkdirs() }
        File(values, "${name}_backgrounds.xml").writeText(
            """
            <?xml version="1.0" encoding="utf-8"?>
            <resources>
                <color name="${name}_background">$background</color>
            </resources>
            """.trimIndent() + "\n",
            Charsets.UTF_8,
        )
        logger.lifecycle(
            "Generated $name launcher icons: 5 legacy + 5 adaptive foreground densities, " +
                "background=$background, source=${source.name}"
        )
    }

    private companion object {
        val LAUNCHER_NAME = Regex("[a-z][a-z0-9_]*")
        const val LEGACY_DP = 48
        const val ADAPTIVE_DP = 108
        const val SAFE_ZONE_DP = 72
        val DENSITIES = listOf(
            "mdpi" to 1.0,
            "hdpi" to 1.5,
            "xhdpi" to 2.0,
            "xxhdpi" to 3.0,
            "xxxhdpi" to 4.0,
        )
    }
}

internal data class RgbaImage(val width: Int, val height: Int, val pixels: IntArray) {
    init {
        require(width > 0 && height > 0 && pixels.size == width * height)
    }

    companion object {
        fun transparent(width: Int, height: Int) = RgbaImage(width, height, IntArray(width * height))
    }

    fun blitCentered(artwork: RgbaImage) {
        require(artwork.width <= width && artwork.height <= height)
        val left = (width - artwork.width) / 2
        val top = (height - artwork.height) / 2
        for (y in 0 until artwork.height) {
            artwork.pixels.copyInto(
                pixels, destinationOffset = (top + y) * width + left,
                startIndex = y * artwork.width, endIndex = (y + 1) * artwork.width,
            )
        }
    }
}

internal object IcoDecoder {
    private val PNG_SIGNATURE = byteArrayOf(
        0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
    )

    fun decode(bytes: ByteArray): List<RgbaImage> {
        require(bytes.size >= 6) { "ICO is shorter than ICONDIR" }
        require(bytes.u16(0) == 0 && bytes.u16(2) == 1) { "not an ICO file" }
        val count = bytes.u16(4)
        require(count in 1..256 && bytes.size >= 6 + count * 16) { "invalid ICO directory" }
        val frames = mutableListOf<RgbaImage>()
        for (index in 0 until count) {
            val entry = 6 + index * 16
            val width = bytes[entry].toInt() and 0xFF
            val height = bytes[entry + 1].toInt() and 0xFF
            val declaredWidth = if (width == 0) 256 else width
            val declaredHeight = if (height == 0) 256 else height
            val byteCount = bytes.i32(entry + 8)
            val offset = bytes.i32(entry + 12)
            require(byteCount > 0 && offset >= 0 && offset.toLong() + byteCount <= bytes.size) {
                "ICO frame $index lies outside the file"
            }
            val frameBytes = bytes.copyOfRange(offset, offset + byteCount)
            val image = if (frameBytes.startsWith(PNG_SIGNATURE)) {
                decodePng(frameBytes)
            } else {
                decodeDib(frameBytes, declaredWidth, declaredHeight)
            }
            require(image.width == declaredWidth && image.height == declaredHeight) {
                "ICO frame $index dimensions do not match its directory entry"
            }
            frames += image
        }
        return frames
    }

    private fun decodePng(bytes: ByteArray): RgbaImage {
        val image = ImageIO.read(ByteArrayInputStream(bytes)) ?: error("ICO PNG frame could not be decoded")
        val pixels = IntArray(image.width * image.height)
        image.getRGB(0, 0, image.width, image.height, pixels, 0, image.width)
        return RgbaImage(image.width, image.height, pixels)
    }

    private fun decodeDib(bytes: ByteArray, declaredWidth: Int, declaredHeight: Int): RgbaImage {
        require(bytes.size >= 40) { "ICO DIB frame is shorter than BITMAPINFOHEADER" }
        val headerSize = bytes.i32(0)
        val width = bytes.i32(4)
        val doubledHeight = bytes.i32(8)
        val bitCount = bytes.u16(14)
        val compression = bytes.i32(16)
        require(headerSize >= 40 && headerSize <= bytes.size) { "unsupported ICO DIB header" }
        require(width == declaredWidth && abs(doubledHeight) == declaredHeight * 2) {
            "ICO DIB has unsupported dimensions"
        }
        require(bitCount == 32 && compression == 0) {
            "ICO DIB must be uncompressed 32bpp BI_RGB (got $bitCount bpp, compression=$compression)"
        }
        val height = abs(doubledHeight) / 2
        val pixelOffset = headerSize
        val xorBytes = width * height * 4
        require(pixelOffset + xorBytes <= bytes.size) { "truncated ICO XOR bitmap" }
        val topDown = doubledHeight < 0
        val colors = IntArray(width * height)
        var anyAlpha = false
        for (y in 0 until height) {
            val sourceRow = if (topDown) y else height - 1 - y
            for (x in 0 until width) {
                val offset = pixelOffset + (sourceRow * width + x) * 4
                val blue = bytes[offset].toInt() and 0xFF
                val green = bytes[offset + 1].toInt() and 0xFF
                val red = bytes[offset + 2].toInt() and 0xFF
                val alpha = bytes[offset + 3].toInt() and 0xFF
                if (alpha != 0) anyAlpha = true
                colors[y * width + x] = (alpha shl 24) or (red shl 16) or (green shl 8) or blue
            }
        }
        if (!anyAlpha) {
            // Old 32bpp icons occasionally omit alpha and rely on the 1bpp AND mask.
            val maskStride = ((width + 31) / 32) * 4
            val maskOffset = pixelOffset + xorBytes
            if (maskOffset + height * maskStride <= bytes.size) {
                for (y in 0 until height) {
                    val sourceRow = if (topDown) y else height - 1 - y
                    for (x in 0 until width) {
                        val mask = bytes[maskOffset + sourceRow * maskStride + x / 8].toInt()
                        if ((mask and (0x80 ushr (x and 7))) != 0) colors[y * width + x] = 0
                        else colors[y * width + x] = colors[y * width + x] or (0xFF shl 24)
                    }
                }
            }
        }
        return RgbaImage(width, height, colors)
    }

    private fun ByteArray.startsWith(prefix: ByteArray): Boolean =
        size >= prefix.size && prefix.indices.all { this[it] == prefix[it] }
}

private fun ByteArray.u16(offset: Int): Int =
    (this[offset].toInt() and 0xFF) or ((this[offset + 1].toInt() and 0xFF) shl 8)

private fun ByteArray.i32(offset: Int): Int =
    (this[offset].toInt() and 0xFF) or
        ((this[offset + 1].toInt() and 0xFF) shl 8) or
        ((this[offset + 2].toInt() and 0xFF) shl 16) or
        ((this[offset + 3].toInt() and 0xFF) shl 24)

internal fun pickFrame(frames: List<RgbaImage>, wantedSize: Int): RgbaImage =
    frames.filter { it.width >= wantedSize && it.width == it.height }
        .minByOrNull { it.width }
        ?: frames.filter { it.width == it.height }.maxByOrNull { it.width }
        ?: error("ICO has no square launcher frame")

internal fun medianOpaque(image: RgbaImage, channel: Int): Int {
    val histogram = IntArray(256)
    var count = 0
    val shift = 16 - channel * 8
    for (pixel in image.pixels) {
        if (((pixel ushr 24) and 0xFF) > 200) {
            histogram[(pixel ushr shift) and 0xFF]++
            count++
        }
    }
    if (count == 0) return 0
    var seen = 0
    for (value in 0..255) {
        seen += histogram[value]
        if (seen > count / 2) return value
    }
    return 255
}

private fun lanczos3(x: Double): Double {
    if (abs(x) < 1e-12) return 1.0
    if (abs(x) >= 3.0) return 0.0
    val px = Math.PI * x
    return 3.0 * sin(px) * sin(px / 3.0) / (px * px)
}

private fun axisWeights(source: Int, destination: Int, index: Int): Pair<Int, DoubleArray> {
    val ratio = source.toDouble() / destination
    // Widen the kernel support when reducing, as image resamplers do. A fixed
    // ±3 source-pixel kernel would alias at 256 -> 72 instead of antialiasing.
    val filterScale = max(1.0, ratio)
    val support = 3.0 * filterScale
    val center = (index + 0.5) * ratio - 0.5
    val first = max(0, ceil(center - support).toInt())
    val last = min(source - 1, floor(center + support).toInt())
    val weights = DoubleArray(last - first + 1) {
        lanczos3((first + it - center) / filterScale)
    }
    val total = weights.sum()
    for (i in weights.indices) weights[i] /= total
    return first to weights
}

/** Premultiplied-alpha separable Lanczos3 resize, matching the reference's LANCZOS intent. */
internal fun resample(source: RgbaImage, width: Int, height: Int): RgbaImage {
    require(width > 0 && height > 0)
    if (source.width == width && source.height == height) {
        return RgbaImage(width, height, source.pixels.copyOf())
    }
    val horizontal = DoubleArray(width * source.height * 4)
    val xWeights = Array(width) { axisWeights(source.width, width, it) }
    for (sy in 0 until source.height) {
        for (dx in 0 until width) {
            val (first, weights) = xWeights[dx]
            var red = 0.0
            var green = 0.0
            var blue = 0.0
            var alpha = 0.0
            for (k in weights.indices) {
                val pixel = source.pixels[sy * source.width + first + k]
                val a = ((pixel ushr 24) and 0xFF).toDouble()
                val weight = weights[k] * a
                red += ((pixel ushr 16) and 0xFF) * weight
                green += ((pixel ushr 8) and 0xFF) * weight
                blue += (pixel and 0xFF) * weight
                alpha += weight
            }
            val destination = (sy * width + dx) * 4
            horizontal[destination] = red
            horizontal[destination + 1] = green
            horizontal[destination + 2] = blue
            horizontal[destination + 3] = alpha
        }
    }
    val result = IntArray(width * height)
    val yWeights = Array(height) { axisWeights(source.height, height, it) }
    for (dy in 0 until height) {
        val (first, weights) = yWeights[dy]
        for (dx in 0 until width) {
            var red = 0.0
            var green = 0.0
            var blue = 0.0
            var alpha = 0.0
            for (k in weights.indices) {
                val sourceOffset = ((first + k) * width + dx) * 4
                val weight = weights[k]
                red += horizontal[sourceOffset] * weight
                green += horizontal[sourceOffset + 1] * weight
                blue += horizontal[sourceOffset + 2] * weight
                alpha += horizontal[sourceOffset + 3] * weight
            }
            val a = alpha.roundToInt().coerceIn(0, 255)
            result[dy * width + dx] = if (a == 0) 0 else {
                val r = (red / alpha).roundToInt().coerceIn(0, 255)
                val g = (green / alpha).roundToInt().coerceIn(0, 255)
                val b = (blue / alpha).roundToInt().coerceIn(0, 255)
                (a shl 24) or (r shl 16) or (g shl 8) or b
            }
        }
    }
    return RgbaImage(width, height, result)
}

private fun writePng(image: RgbaImage, file: File) {
    val buffered = BufferedImage(image.width, image.height, BufferedImage.TYPE_INT_ARGB)
    buffered.setRGB(0, 0, image.width, image.height, image.pixels, 0, image.width)
    require(ImageIO.write(buffered, "png", file)) { "No PNG ImageIO writer is available" }
}
