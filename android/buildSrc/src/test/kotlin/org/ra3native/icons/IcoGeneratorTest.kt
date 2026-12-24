package org.ra3native.icons

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertSame
import org.junit.Test

class IcoGeneratorTest {
    @Test
    fun decodes32BitDibBgraAndBottomUpRows() {
        // 2x2 icon: top row red, green; bottom row blue, half-transparent white.
        val dib = dib(
            2, 2,
            intArrayOf(
                // file order is bottom row first, each pixel BGRA
                0xFF, 0xFF, 0xFF, 0x80, 0xFF, 0x00, 0x00, 0xFF,
                0x00, 0x00, 0xFF, 0xFF, 0x00, 0xFF, 0x00, 0xFF,
            ),
        )
        val image = IcoDecoder.decode(ico(dib, 2, 2)).single()
        assertEquals(2, image.width)
        assertEquals(2, image.height)
        assertEquals(0xFFFF0000.toInt(), image.pixels[0])
        assertEquals(0xFF00FF00.toInt(), image.pixels[1])
        assertEquals(0x80FFFFFF.toInt(), image.pixels[2])
        assertEquals(0xFF0000FF.toInt(), image.pixels[3])
    }

    @Test
    fun fallsBackToAndMaskWhenEveryAlphaByteIsZero() {
        val whiteWithoutAlpha = intArrayOf(255, 255, 255, 0)
        val xor = IntArray(16) { whiteWithoutAlpha[it % 4] }
        // AND rows are bottom-up too: the transparent bit is in the second row.
        val dib = dib(2, 2, xor)
        dib[60] = 0x80.toByte() // second AND row, x=0
        // Top-left has its AND-mask bit set; the remaining three are opaque.
        val image = IcoDecoder.decode(ico(dib, 2, 2)).single()
        assertEquals(0, image.pixels[0])
        assertEquals(0xFFFFFFFF.toInt(), image.pixels[1])
        assertEquals(0xFFFFFFFF.toInt(), image.pixels[2])
        assertEquals(0xFFFFFFFF.toInt(), image.pixels[3])
    }

    @Test
    fun medianUsesOnlySufficientlyOpaquePixels() {
        val image = RgbaImage(
            4, 1, intArrayOf(
                0xFF000000.toInt(), 0xFF808080.toInt(),
                0xFFFFFFFF.toInt(), 0x60FF0000, // last one is excluded (alpha 96)
            ),
        )
        assertEquals(0x80, medianOpaque(image, 0))
        assertEquals(0x80, medianOpaque(image, 1))
        assertEquals(0x80, medianOpaque(image, 2))
    }

    @Test
    fun picksSmallestFrameAtLeastTheRequestedDensity() {
        val frames = listOf(16, 48, 96, 256).map {
            RgbaImage(it, it, IntArray(it * it))
        }
        assertSame(frames[1], pickFrame(frames, 48))
        assertSame(frames[2], pickFrame(frames, 72))
        assertSame(frames[2], pickFrame(frames, 96))
        assertSame(frames[3], pickFrame(frames, 256))
        assertSame(frames[3], pickFrame(frames, 512))
    }

    @Test
    fun lanczosResamplePreservesPremultipliedColorThroughEdges() {
        val source = RgbaImage(4, 4, IntArray(16) { 0xFF336699.toInt() })
        val resized = resample(source, 2, 2)
        assertEquals(2, resized.width)
        assertEquals(2, resized.height)
        for (pixel in resized.pixels) {
            assertEquals(0xFF, pixel ushr 24)
            // Rounding may differ by one after the separable float passes.
            assertArrayEquals(
                intArrayOf(0x33, 0x66, 0x99),
                intArrayOf((pixel ushr 16) and 0xFF, (pixel ushr 8) and 0xFF, pixel and 0xFF),
            )
        }
    }

    private fun dib(width: Int, height: Int, xor: IntArray): ByteArray {
        val maskStride = ((width + 31) / 32) * 4
        val out = ByteArray(40 + width * height * 4 + height * maskStride)
        out.putI32(0, 40)
        out.putI32(4, width)
        out.putI32(8, height * 2)
        out.putU16(12, 1)
        out.putU16(14, 32)
        out.putI32(16, 0)
        out.putI32(20, width * height * 4)
        xor.forEachIndexed { i, value -> out[i + 40] = value.toByte() }
        return out
    }

    private fun ico(dib: ByteArray, width: Int, height: Int): ByteArray {
        val out = ByteArray(6 + 16 + dib.size)
        out.putU16(2, 1)
        out.putU16(4, 1)
        out[6] = width.toByte()
        out[7] = height.toByte()
        out.putU16(10, 1)
        out.putU16(12, 32)
        out.putI32(14, dib.size)
        out.putI32(18, 22)
        dib.copyInto(out, destinationOffset = 22)
        return out
    }

    private fun ByteArray.putU16(offset: Int, value: Int) {
        this[offset] = value.toByte()
        this[offset + 1] = (value ushr 8).toByte()
    }

    private fun ByteArray.putI32(offset: Int, value: Int) {
        this[offset] = value.toByte()
        this[offset + 1] = (value ushr 8).toByte()
        this[offset + 2] = (value ushr 16).toByte()
        this[offset + 3] = (value ushr 24).toByte()
    }
}
