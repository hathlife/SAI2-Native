package org.ra3native

import android.content.SharedPreferences
import android.graphics.Canvas
import android.graphics.LinearGradient
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RadialGradient
import android.graphics.RectF
import android.graphics.Shader
import android.os.SystemClock
import android.view.Gravity
import android.view.HapticFeedbackConstants
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.View
import android.view.animation.DecelerateInterpolator
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView
import java.util.Locale
import kotlin.math.hypot
import kotlin.math.max
import kotlin.math.min

// Gamepad set-up (launcher, CONTROLS): a drawn controller with a label for every button and stick; tap one to choose
// what it does. A button pressed on a connected gamepad lights up here, so it is easy to find. Stored as pad_<name>
// preferences, written to launcher.cfg in the format the native side reads (input.cpp).
internal class GamepadEditor(val a: LauncherActivity) : FrameLayout(a) {
    val pad: PadView
    private var layer: Int = 0 // 0 main, 1 while the shift button is held
    val tabMain: TextView
    val tabShift: TextView

    init {
        setBackgroundColor(0xf20b0c0e.toInt())
        isClickable = true // touches stay here

        pad = PadView()
        addView(pad, LayoutParams(-1, -1))

        val head = LinearLayout(a).apply {
            orientation = LinearLayout.VERTICAL
            addView(a.label("CONTROLS", 10f, LauncherActivity.TEXT_DIM, true, 0.3f))
            addView(a.label("GAMEPAD", 24f, LauncherActivity.RED, true, 0.06f))
            val hint = a.label(
                "Tap a button or its label to choose what it does  •  press a button on your gamepad to find it",
                10f,
                LauncherActivity.TEXT_DIM,
                false,
                0f
            )
            hint.setPadding(0, a.dp(3f), 0, 0)
            addView(hint)
        }

        // layer tabs: MAIN / WITH <shift> HELD
        val tabs = LinearLayout(a)
        tabMain = a.label("MAIN", 11f, LauncherActivity.TEXT, true, 0.15f)
        tabShift = a.label("SHIFT LAYER", 11f, LauncherActivity.TEXT, true, 0.15f)
        for (tv in arrayOf(tabMain, tabShift)) {
            tv.gravity = Gravity.CENTER
            tv.setPadding(a.dp(14f), a.dp(5f), a.dp(14f), a.dp(5f))
            a.pressable(tv)
            val tl = LinearLayout.LayoutParams(-2, -2)
            tl.leftMargin = a.dp(3f)
            tl.rightMargin = a.dp(3f)
            tabs.addView(tv, tl)
        }
        tabMain.setOnClickListener { setLayer(0) }
        tabShift.setOnClickListener {
            if (shiftIndex() < 0) {
                a.status("FIRST GIVE A BUTTON: SHIFT LAYER (HOLD)", LauncherActivity.YELLOW)
                return@setOnClickListener
            }
            setLayer(1)
        }
        val tsl = LinearLayout.LayoutParams(-2, -2)
        tsl.topMargin = a.dp(6f)
        head.addView(tabs, tsl)
        setLayer(0)
        val hl = LayoutParams(-2, -2, Gravity.TOP or Gravity.CENTER_HORIZONTAL)
        hl.topMargin = a.dp(12f)
        head.gravity = Gravity.CENTER_HORIZONTAL
        addView(head, hl)

        val btns = LinearLayout(a)
        val reset = a.label("RESET TO DEFAULTS", 10f, LauncherActivity.TEXT_DIM, true, 0.15f).apply {
            gravity = Gravity.CENTER
            setPadding(a.dp(12f), a.dp(8f), a.dp(12f), a.dp(8f))
            background = a.bevel(
                0xff24272b.toInt(),
                0xff1a1c1f.toInt(),
                0xff3d4247.toInt(),
                0xff3a3f45.toInt(),
                0xff24272b.toInt()
            )
            a.pressable(this)
            setOnClickListener { v ->
                val e = a.prefs.edit()
                for (k in KEYS) {
                    e.remove("pad_$k")
                    e.remove("pad2_$k")
                }
                e.remove("pad_shift")
                for (r in 0 until 8) e.remove("pad_radial_$r")
                e.apply()
                setLayer(0)
                pad.invalidate()
                a.status("GAMEPAD RESET", LauncherActivity.YELLOW)
                v.performHapticFeedback(HapticFeedbackConstants.LONG_PRESS)
            }
        }
        val done = a.label("DONE", 13f, LauncherActivity.TEXT, true, 0.2f).apply {
            gravity = Gravity.CENTER
            setPadding(a.dp(26f), a.dp(8f), a.dp(26f), a.dp(8f))
            background = a.bevel(
                LauncherActivity.RED,
                LauncherActivity.RED_DARK,
                0xffff6a5e.toInt(),
                LauncherActivity.RED_GLOW,
                LauncherActivity.RED
            )
            a.pressable(this)
            setOnClickListener { close() }
        }
        val radial = a.label("RADIAL MENU…", 10f, LauncherActivity.TEXT_DIM, true, 0.15f).apply {
            gravity = Gravity.CENTER
            setPadding(a.dp(12f), a.dp(8f), a.dp(12f), a.dp(8f))
            background = a.bevel(
                0xff24272b.toInt(),
                0xff1a1c1f.toInt(),
                0xff3d4247.toInt(),
                0xff3a3f45.toInt(),
                0xff24272b.toInt()
            )
            a.pressable(this)
            setOnClickListener { editRadial() }
        }
        val rl = LinearLayout.LayoutParams(-2, -2)
        rl.rightMargin = a.dp(10f)
        btns.addView(radial, rl)
        btns.addView(reset)
        val dl = LinearLayout.LayoutParams(-2, -2)
        dl.leftMargin = a.dp(10f)
        btns.addView(done, dl)
        val bl = LayoutParams(-2, -2, Gravity.BOTTOM or Gravity.RIGHT)
        bl.rightMargin = a.dp(20f)
        bl.bottomMargin = a.dp(14f)
        addView(btns, bl)
    }

    fun open(root: FrameLayout) {
        root.addView(this, LayoutParams(-1, -1))
        alpha = 0f
        pad.scaleX = 0.94f
        pad.scaleY = 0.94f
        animate().alpha(1f).setDuration(200).start()
        pad.animate().scaleX(1f).scaleY(1f).setDuration(260).setInterpolator(DecelerateInterpolator()).start()
    }

    fun close() {
        animate().alpha(0f).setDuration(160).withEndAction {
            (parent as? FrameLayout)?.removeView(this)
            a.padEditor = null
        }.start()
    }

    fun value(i: Int): String {
        if (i == shiftIndex()) return "shift"
        if (layer == 1 && i < LS) return a.prefs.getString("pad2_${KEYS[i]}", "same") ?: "same"
        return a.prefs.getString("pad_${KEYS[i]}", DEFAULTS[i]) ?: DEFAULTS[i]
    }

    // the button that holds the second layer (-1: none)
    fun shiftIndex(): Int {
        val sh = a.prefs.getString("pad_shift", "none") ?: "none"
        for (i in 0 until LS) {
            if (KEYS[i] == sh) return i
        }
        return -1
    }

    fun setLayer(l: Int) {
        layer = l
        val si = shiftIndex()
        tabShift.text = if (si >= 0) "WITH ${NAMES[si].replace(" · PRESS", "")} HELD" else "SHIFT LAYER"
        tabMain.background = a.bevel(
            if (l == 0) LauncherActivity.RED else 0xff24272b.toInt(),
            if (l == 0) LauncherActivity.RED_DARK else 0xff1a1c1f.toInt(),
            if (l == 0) 0xffff6a5e.toInt() else 0xff3d4247.toInt(),
            if (l == 0) LauncherActivity.RED_GLOW else 0xff3a3f45.toInt(),
            if (l == 0) LauncherActivity.RED else 0xff24272b.toInt()
        )
        tabShift.background = a.bevel(
            if (l == 1) LauncherActivity.RED else 0xff24272b.toInt(),
            if (l == 1) LauncherActivity.RED_DARK else 0xff1a1c1f.toInt(),
            if (l == 1) 0xffff6a5e.toInt() else 0xff3d4247.toInt(),
            if (l == 1) LauncherActivity.RED_GLOW else 0xff3a3f45.toInt(),
            if (l == 1) LauncherActivity.RED else 0xff24272b.toInt()
        )
        tabShift.alpha = if (si >= 0) 1f else 0.5f
        pad.invalidate()
    }

    fun choose(i: Int) {
        pad.selected = i
        pad.invalidate()
        if (layer == 1 && i == shiftIndex()) {
            a.status("THIS BUTTON HOLDS THE LAYER", LauncherActivity.YELLOW)
            return
        }
        val list = if (i >= LS) STICK_ROLES else if (layer == 1) ACTIONS2 else ACTIONS
        val names = ArrayList<String>(list.size)
        var checked = -1
        val cur = value(i)
        for (k in list.indices) {
            names.add(list[k][1])
            if (list[k][0] == cur) checked = k
        }
        a.pickFrom(if (layer == 1 && i < LS) "${NAMES[i]} · SHIFT LAYER" else NAMES[i], names, checked) { k ->
            val v = list[k][0]
            if (v == "other") {
                chooseKey(i)
                return@pickFrom
            }
            set(i, v)
        }
    }

    // the 8 slots, then what the chosen one does
    fun editRadial() {
        val slots = ArrayList<String>(8)
        for (r in 0 until 8) {
            val v = radialValue(a.prefs, r)
            slots.add("${SLOT_NAMES[r]}:  ${if ('|' in v) v.substring(v.indexOf('|') + 1) else v}")
        }
        a.pickFrom("RADIAL MENU · HOLD ITS BUTTON, POINT A STICK, LET GO", slots, -1) { slot ->
            val ch = radialChoices()
            val names = ArrayList<String>(ch.size)
            val cur = radialValue(a.prefs, slot)
            val curKey = if ('|' in cur) cur.substring(0, cur.indexOf('|')) else cur
            var checked = -1
            for (k in ch.indices) {
                names.add(ch[k][1])
                if (ch[k][0] == curKey) checked = k
            }
            a.pickFrom("RADIAL · ${SLOT_NAMES[slot]}", names, checked) { k ->
                val v = ch[k][0]
                if (v == "other") {
                    val keys = allKeys()
                    val kn = keys.map { it[1] }
                    a.pickFrom("RADIAL · ${SLOT_NAMES[slot]} · KEY", kn, -1) { j ->
                        setRadial(slot, keys[j][0], "KEY ${keys[j][1]}")
                        editRadial()
                    }
                    return@pickFrom
                }
                setRadial(slot, v, if (v == "none") "-" else ch[k][1])
                editRadial()
            }
        }
    }

    fun setRadial(slot: Int, v: String, name: String) {
        a.prefs.edit().putString("pad_radial_$slot", "$v|${shortLabel(name)}").apply()
        pad.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
    }

    fun chooseKey(i: Int) {
        val keys = allKeys()
        val names = ArrayList<String>(keys.size)
        var checked = -1
        for (k in keys.indices) {
            names.add(keys[k][1])
            if (keys[k][0] == value(i)) checked = k
        }
        a.pickFrom("${NAMES[i]} · KEY", names, checked) { k -> set(i, keys[k][0]) }
    }

    fun set(i: Int, v: String) {
        val e = a.prefs.edit()
        when {
            v == "shift" -> e.putString("pad_shift", KEYS[i]) // (the button's own action is kept for when it stops being the shift)
            layer == 1 && i < LS -> e.putString("pad2_${KEYS[i]}", v)
            else -> {
                e.putString("pad_${KEYS[i]}", v)
                if (i == shiftIndex()) e.remove("pad_shift")
            }
        }
        e.apply()
        setLayer(layer)
        pad.flash(i)
        pad.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
    }

    // true: the key belonged to the gamepad (handled here)
    fun onKey(e: KeyEvent): Boolean {
        if (!fromPad(e.device, e.source)) return false
        var i = indexOfKey(e.keyCode)
        if (e.keyCode == KeyEvent.KEYCODE_BACK || e.keyCode == KeyEvent.KEYCODE_BUTTON_B) i = 1
        if (i < 0) return false
        val sh = i == shiftIndex()
        if (e.action == KeyEvent.ACTION_DOWN && e.repeatCount == 0) {
            pad.held[i] = true
            pad.flash(i)
            if (sh) setLayer(1) else pad.selected = i // (holding the shift button shows its layer)
        } else if (e.action == KeyEvent.ACTION_UP) {
            pad.held[i] = false
            if (sh) setLayer(0)
            pad.invalidate()
        }
        return true
    }

    fun onMotion(e: MotionEvent): Boolean {
        if (!fromPad(e.device, e.source) || (e.source and InputDevice.SOURCE_CLASS_POINTER) != 0) return false
        var rx = e.getAxisValue(MotionEvent.AXIS_Z)
        var ry = e.getAxisValue(MotionEvent.AXIS_RZ)
        if (rx == 0f && ry == 0f) {
            rx = e.getAxisValue(MotionEvent.AXIS_RX)
            ry = e.getAxisValue(MotionEvent.AXIS_RY)
        }
        pad.stick[0] = e.getAxisValue(MotionEvent.AXIS_X)
        pad.stick[1] = e.getAxisValue(MotionEvent.AXIS_Y)
        pad.stick[2] = rx
        pad.stick[3] = ry
        val lt = max(e.getAxisValue(MotionEvent.AXIS_LTRIGGER), e.getAxisValue(MotionEvent.AXIS_BRAKE))
        val rt = max(e.getAxisValue(MotionEvent.AXIS_RTRIGGER), e.getAxisValue(MotionEvent.AXIS_GAS))
        val hx = e.getAxisValue(MotionEvent.AXIS_HAT_X)
        val hy = e.getAxisValue(MotionEvent.AXIS_HAT_Y)
        pad.axisHeld[6] = lt > 0.5f
        pad.axisHeld[7] = rt > 0.5f
        pad.axisHeld[14] = hx < -0.5f
        pad.axisHeld[15] = hx > 0.5f
        pad.axisHeld[12] = hy < -0.5f
        pad.axisHeld[13] = hy > 0.5f
        pad.invalidate()
        return true
    }

    // ---- the drawing
    inner class PadView : View(a) {
        val p = Paint(Paint.ANTI_ALIAS_FLAG)
        val held = BooleanArray(KEYS.size)
        val axisHeld = BooleanArray(KEYS.size)
        val stick = FloatArray(4)
        val flashAt = LongArray(KEYS.size)
        var selected: Int = -1
        val body = RectF()
        val boxes = Array(KEYS.size) { RectF() }
        val anchor = Array(KEYS.size) { FloatArray(2) }

        // label columns, top to bottom
        val leftCol = intArrayOf(6, 4, LS, 8, 11, 12, 14, 15, 13)
        val rightCol = intArrayOf(7, 5, 3, 2, 1, 0, 10, RS, 9)

        // where each button sits on the controller (share of the body's width / height)
        val at = arrayOf(
            floatArrayOf(0.735f, 0.43f), floatArrayOf(0.80f, 0.33f), floatArrayOf(0.67f, 0.33f), floatArrayOf(0.735f, 0.23f), // A B X Y
            floatArrayOf(0.21f, 0.035f), floatArrayOf(0.79f, 0.035f), floatArrayOf(0.19f, -0.05f), floatArrayOf(0.81f, -0.05f), // LB RB LT RT
            floatArrayOf(0.265f, 0.33f), floatArrayOf(0.62f, 0.58f), // L3 R3 (the sticks)
            floatArrayOf(0.575f, 0.30f), floatArrayOf(0.425f, 0.30f), // START BACK
            floatArrayOf(0.38f, 0.50f), floatArrayOf(0.38f, 0.66f), floatArrayOf(0.33f, 0.58f), floatArrayOf(0.43f, 0.58f), // d-pad
            floatArrayOf(0.265f, 0.33f), floatArrayOf(0.62f, 0.58f) // sticks
        )

        fun flash(i: Int) {
            flashAt[i] = SystemClock.uptimeMillis()
            invalidate()
        }

        fun bx(u: Float): Float = body.left + body.width() * u
        fun by(v: Float): Float = body.top + body.height() * v

        override fun onSizeChanged(w: Int, h: Int, ow: Int, oh: Int) {
            val bw = min(w * 0.40f, h * 0.95f)
            val bh = bw * 0.62f
            val cy = h * 0.56f
            body.set(w / 2f - bw / 2f, cy - bh / 2f, w / 2f + bw / 2f, cy + bh / 2f)
            val colW = min(w * 0.24f, a.dp(210f).toFloat())
            val top = h * 0.21f
            val bottom = h - a.dp(56f).toFloat()
            val rowH = (bottom - top) / 9f
            val boxH = min(rowH - a.dp(4f), a.dp(38f).toFloat())
            for (r in 0 until 9) {
                val y = top + r * rowH
                boxes[leftCol[r]].set(a.dp(16f).toFloat(), y, a.dp(16f) + colW, y + boxH)
                boxes[rightCol[r]].set(w - a.dp(16f) - colW, y, (w - a.dp(16f)).toFloat(), y + boxH)
            }
            for (i in KEYS.indices) {
                anchor[i][0] = bx(at[i][0])
                anchor[i][1] = by(at[i][1])
            }
        }

        fun lit(i: Int): Boolean = (
            held[i]
                || axisHeld[i]
                || (i == LS && hypot(stick[0].toDouble(), stick[1].toDouble()) > 0.3)
                || (i == RS && hypot(stick[2].toDouble(), stick[3].toDouble()) > 0.3)
            )

        override fun onDraw(c: Canvas) {
            val now = SystemClock.uptimeMillis()
            var animating = false
            val u = body.width()
            // the controller: a band with two grips
            val shape = Path()
            shape.addRoundRect(
                RectF(body.left, body.top + u * 0.02f, body.right, body.top + body.height() * 0.72f),
                u * 0.12f,
                u * 0.12f,
                Path.Direction.CW
            )
            val grips = Path()
            grips.addOval(RectF(bx(0.02f), by(0.30f), bx(0.36f), by(1.0f)), Path.Direction.CW)
            grips.addOval(RectF(bx(0.64f), by(0.30f), bx(0.98f), by(1.0f)), Path.Direction.CW)
            shape.op(grips, Path.Op.UNION)
            p.style = Paint.Style.FILL
            p.shader = LinearGradient(0f, body.top, 0f, body.bottom, 0xff3a3e43.toInt(), 0xff17191c.toInt(), Shader.TileMode.CLAMP)
            c.drawPath(shape, p)
            p.shader = null
            p.style = Paint.Style.STROKE
            p.strokeWidth = a.dp(1.5f).toFloat()
            p.color = 0xff7b828a.toInt()
            c.drawPath(shape, p)
            // shoulder buttons and triggers
            for (i in 4..7) {
                val trig = i >= 6
                val w = u * 0.17f
                val h = if (trig) u * 0.07f else u * 0.035f
                val x = anchor[i][0]
                val y = anchor[i][1]
                drawKey(
                    c,
                    i,
                    RectF(x - w / 2f, y - h / 2f, x + w / 2f, y + h / 2f),
                    if (trig) (if (i == 6) "LT" else "RT") else (if (i == 4) "LB" else "RB"),
                    now
                )
            }
            // d-pad
            val ds = u * 0.045f
            for (i in 12..15) {
                val glyph = when (i) {
                    12 -> "▲"
                    13 -> "▼"
                    14 -> "◀"
                    else -> "▶"
                }
                drawKey(c, i, RectF(anchor[i][0] - ds, anchor[i][1] - ds, anchor[i][0] + ds, anchor[i][1] + ds), glyph, now)
            }
            // BACK / START
            val sw = u * 0.035f
            drawKey(c, 11, RectF(anchor[11][0] - sw * 1.3f, anchor[11][1] - sw * 0.7f, anchor[11][0] + sw * 1.3f, anchor[11][1] + sw * 0.7f), "", now)
            drawKey(c, 10, RectF(anchor[10][0] - sw * 1.3f, anchor[10][1] - sw * 0.7f, anchor[10][0] + sw * 1.3f, anchor[10][1] + sw * 0.7f), "", now)
            // face buttons in their usual colours
            val faceCol = intArrayOf(0xff3fae4a.toInt(), 0xffd0392f.toInt(), 0xff2f76d0.toInt(), 0xffe0b31c.toInt())
            val faceTxt = arrayOf("A", "B", "X", "Y")
            for (i in 0 until 4) {
                val r = u * 0.042f
                val on = lit(i) || i == selected
                p.style = Paint.Style.FILL
                p.shader = RadialGradient(
                    anchor[i][0],
                    anchor[i][1] - r * 0.3f,
                    r * 1.3f,
                    LauncherActivity.blend(0xff4a4f55.toInt(), faceCol[i], if (on) 1f else 0.35f),
                    0xff15171a.toInt(),
                    Shader.TileMode.CLAMP
                )
                c.drawCircle(anchor[i][0], anchor[i][1], r, p)
                p.shader = null
                animating = animating or glow(c, i, anchor[i][0], anchor[i][1], r, now)
                text(c, faceTxt[i], anchor[i][0], anchor[i][1], r * 1.1f, if (on) 0xffffffff.toInt() else faceCol[i])
            }
            // sticks: they move with the real ones
            for (s in 0 until 2) {
                val i = if (s == 0) LS else RS
                val r = u * 0.075f
                val x = anchor[i][0]
                val y = anchor[i][1]
                p.style = Paint.Style.FILL
                p.color = 0xff0f1113.toInt()
                c.drawCircle(x, y, r, p)
                val kx = x + stick[s * 2] * r * 0.35f
                val ky = y + stick[s * 2 + 1] * r * 0.35f
                val pressIdx = if (s == 0) 8 else 9
                val on = lit(i) || lit(pressIdx) || selected == i || selected == pressIdx
                p.shader = RadialGradient(
                    kx,
                    ky - r * 0.25f,
                    r,
                    if (on) 0xff7a2a26.toInt() else 0xff4a4f55.toInt(),
                    0xff1c1e21.toInt(),
                    Shader.TileMode.CLAMP
                )
                c.drawCircle(kx, ky, r * 0.7f, p)
                p.shader = null
                p.style = Paint.Style.STROKE
                p.strokeWidth = a.dp(1f).toFloat()
                p.color = if (on) LauncherActivity.RED_GLOW else 0xff5a6066.toInt()
                c.drawCircle(kx, ky, r * 0.7f, p)
                animating = animating or (glow(c, i, x, y, r, now) or glow(c, pressIdx, x, y, r, now))
            }
            // labels with lines to their buttons
            for (i in KEYS.indices) {
                val b = boxes[i]
                val right = b.left > width / 2f
                val on = lit(i) || i == selected
                val fl = flashK(i, now)
                if (fl > 0f) animating = true
                val lx = if (right) b.left else b.right
                val ly = b.centerY()
                val ax = anchor[i][0]
                var ay = anchor[i][1]
                if (i == 8 || i == 9) ay += u * 0.075f // the press goes to the bottom of the stick
                else if (i == LS || i == RS) ay -= u * 0.075f
                p.style = Paint.Style.STROKE
                p.strokeWidth = a.dp(if (on) 1.5f else 1f).toFloat()
                p.color = if (on) 0xccff3b30.toInt() else 0x44ffffff
                val mx = if (right) lx - a.dp(14f) else lx + a.dp(14f)
                val line = Path()
                line.moveTo(lx, ly)
                line.lineTo(mx, ly)
                line.lineTo(ax, ay)
                c.drawPath(line, p)
                p.style = Paint.Style.FILL
                c.drawCircle(ax, ay, a.dp(2.5f).toFloat(), p)
                // the box
                p.shader = LinearGradient(
                    0f,
                    b.top,
                    0f,
                    b.bottom,
                    if (on) 0xff5a1412.toInt() else 0xff2a2d31.toInt(),
                    if (on) 0xff2a0807.toInt() else 0xff1a1c1f.toInt(),
                    Shader.TileMode.CLAMP
                )
                c.drawRect(b, p)
                p.shader = null
                if (fl > 0f) {
                    p.color = (((fl * 140f).toInt() shl 24) or 0xffc21a)
                    c.drawRect(b, p)
                }
                p.style = Paint.Style.STROKE
                p.strokeWidth = a.dp(1f).toFloat()
                p.color = if (on) LauncherActivity.RED_GLOW else 0xff3d4247.toInt()
                c.drawRect(b, p)
                p.style = Paint.Style.FILL
                // accent bar on the controller side
                p.color = if (on) LauncherActivity.RED else 0xff4a4f55.toInt()
                if (right) c.drawRect(b.left, b.top, b.left + a.dp(3f), b.bottom, p)
                else c.drawRect(b.right - a.dp(3f), b.top, b.right, b.bottom, p)
                val padPx = a.dp(9f).toFloat()
                p.typeface = a.condensedBold
                p.textAlign = if (right) Paint.Align.LEFT else Paint.Align.RIGHT
                val tx = if (right) b.left + padPx else b.right - padPx
                p.textSize = min(b.height() * 0.30f, a.dp(9f).toFloat())
                p.color = LauncherActivity.TEXT_DIM
                p.letterSpacing = 0.15f
                c.drawText(NAMES[i], tx, b.top + b.height() * 0.40f, p)
                p.textSize = min(b.height() * 0.40f, a.dp(13f).toFloat())
                p.color = if (on) 0xffffffff.toInt() else LauncherActivity.YELLOW
                p.letterSpacing = 0.06f
                var v = actionName(value(i))
                val maxW = b.width() - padPx * 2f
                while (v.length > 3 && p.measureText(v) > maxW) v = v.substring(0, v.length - 2) + "…"
                c.drawText(v, tx, b.top + b.height() * 0.83f, p)
            }
            p.letterSpacing = 0f
            if (animating) postInvalidateOnAnimation()
        }

        fun flashK(i: Int, now: Long): Float {
            val d = now - flashAt[i]
            return if (flashAt[i] == 0L || d > 450L) 0f else 1f - d / 450f
        }

        fun glow(c: Canvas, i: Int, x: Float, y: Float, r: Float, now: Long): Boolean {
            val fl = flashK(i, now)
            if (fl <= 0f && !lit(i)) return false
            val k = max(fl, if (lit(i)) 0.6f else 0f)
            p.style = Paint.Style.FILL
            p.shader = RadialGradient(
                x,
                y,
                r * 2.2f,
                (((k * 150f).toInt() shl 24) or 0xff3b30),
                0x00ff3b30,
                Shader.TileMode.CLAMP
            )
            c.drawCircle(x, y, r * 2.2f, p)
            p.shader = null
            return fl > 0f
        }

        fun drawKey(c: Canvas, i: Int, r: RectF, t: String, now: Long) {
            val on = lit(i) || i == selected
            glow(c, i, r.centerX(), r.centerY(), max(r.width(), r.height()) / 2f, now)
            p.style = Paint.Style.FILL
            p.shader = LinearGradient(
                0f,
                r.top,
                0f,
                r.bottom,
                if (on) 0xff8a2420.toInt() else 0xff4a4f55.toInt(),
                if (on) 0xff3a0c0a.toInt() else 0xff1c1e21.toInt(),
                Shader.TileMode.CLAMP
            )
            val rad = min(r.width(), r.height()) * 0.3f
            c.drawRoundRect(r, rad, rad, p)
            p.shader = null
            p.style = Paint.Style.STROKE
            p.strokeWidth = a.dp(1f).toFloat()
            p.color = if (on) LauncherActivity.RED_GLOW else 0xff6b7176.toInt()
            c.drawRoundRect(r, rad, rad, p)
            if (t.isNotEmpty()) {
                text(c, t, r.centerX(), r.centerY(), min(r.height(), r.width()) * 0.62f, if (on) 0xffffffff.toInt() else LauncherActivity.TEXT_DIM)
            }
        }

        fun text(c: Canvas, t: String, x: Float, y: Float, size: Float, color: Int) {
            p.style = Paint.Style.FILL
            p.typeface = a.condensedBold
            p.textAlign = Paint.Align.CENTER
            p.textSize = size
            p.color = color
            val fm = p.fontMetrics
            c.drawText(t, x, y - (fm.ascent + fm.descent) / 2f, p)
        }

        override fun onTouchEvent(e: MotionEvent): Boolean {
            if (e.actionMasked != MotionEvent.ACTION_UP) return true
            val x = e.x
            val y = e.y
            for (i in KEYS.indices) {
                if (boxes[i].contains(x, y)) {
                    choose(i)
                    return true
                }
            }
            // on the controller: the nearest button (a stick: its role; tapped twice in a row: the press)
            var best = -1
            var bd = body.width() * 0.08
            for (i in KEYS.indices) {
                if (i == 8 || i == 9) continue
                val d = hypot((anchor[i][0] - x).toDouble(), (anchor[i][1] - y).toDouble())
                if (d < bd) {
                    bd = d
                    best = i
                }
            }
            if (best == LS && selected == LS) best = 8
            else if (best == RS && selected == RS) best = 9
            if (best >= 0) choose(best)
            return true
        }
    }

    companion object {
        // buttons in the native order (input.cpp kPadNames), then the two sticks
        val KEYS = arrayOf(
            "a", "b", "x", "y", "lb", "rb", "lt", "rt",
            "l3", "r3", "start", "back", "up", "down", "left", "right", "ls", "rs"
        )
        val NAMES = arrayOf(
            "A", "B", "X", "Y", "LB", "RB", "LT", "RT",
            "L3 · PRESS", "R3 · PRESS", "START", "BACK",
            "D-PAD UP", "D-PAD DOWN", "D-PAD LEFT", "D-PAD RIGHT", "LEFT STICK", "RIGHT STICK"
        )
        val DEFAULTS = arrayOf(
            "lmb", "rmb", "k83", "k68", "rotl", "rotr", "lmb", "radial",
            "k17", "k18", "k27", "k32", "zin", "zout", "k81", "k87", "pan", "cursor"
        )
        const val LS = 16
        const val RS = 17

        // what a button can do: value (as in launcher.cfg) and its name
        val ACTIONS = arrayOf(
            arrayOf("lmb", "LEFT CLICK"), arrayOf("rmb", "RIGHT CLICK"), arrayOf("mmb", "MIDDLE CLICK"),
            arrayOf("rotl", "TURN CAMERA LEFT"), arrayOf("rotr", "TURN CAMERA RIGHT"),
            arrayOf("zin", "ZOOM IN"), arrayOf("zout", "ZOOM OUT"),
            arrayOf("k27", "MENU (ESC)"), arrayOf("k32", "LAST EVENT (SPACE)"),
            arrayOf("k17", "FORCE FIRE (CTRL)"), arrayOf("k18", "WAYPOINTS (ALT)"), arrayOf("k16", "SHIFT"),
            arrayOf("k83", "STOP (S)"), arrayOf("k68", "SPECIAL ABILITY (D)"),
            arrayOf("k81", "KEY Q"), arrayOf("k87", "KEY W"), arrayOf("k69", "KEY E"), arrayOf("k82", "KEY R"),
            arrayOf("k9", "TAB"), arrayOf("k13", "ENTER"),
            arrayOf("other", "OTHER KEY…"), arrayOf("none", "NOTHING"),
            arrayOf("radial", "RADIAL MENU (HOLD)"),
            arrayOf("shift", "SHIFT LAYER (HOLD)")
        )

        // the radial menu: 8 slots clockwise from the top, each a key with a short name shown on the ring (pad_radial_<n>)
        val RADIAL_DEFAULTS = arrayOf(
            "k49|GROUP 1", "k50|GROUP 2", "k51|GROUP 3", "k52|GROUP 4",
            "k81|KEY Q", "k87|KEY W", "k83|STOP", "k32|EVENT"
        )
        val SLOT_NAMES = arrayOf("UP", "UP-RIGHT", "RIGHT", "DOWN-RIGHT", "DOWN", "DOWN-LEFT", "LEFT", "UP-LEFT")

        // the second layer's list: "same" keeps the main action
        val ACTIONS2: Array<Array<String>> = buildList {
            add(arrayOf("same", "SAME AS MAIN"))
            ACTIONS.filterTo(this) { it[0] != "shift" }
        }.toTypedArray()

        val STICK_ROLES = arrayOf(
            arrayOf("pan", "SCROLL THE MAP"),
            arrayOf("cursor", "MOVE THE CURSOR"),
            arrayOf("rotate", "TURN CAMERA + ZOOM"),
            arrayOf("none", "NOTHING")
        )

        fun radialChoices(): Array<Array<String>> {
            val l = ArrayList<Array<String>>()
            for (g in 1..9) l.add(arrayOf("k${48 + g}", "GROUP $g"))
            for (g in 1..4) l.add(arrayOf("ck${48 + g}", "SET GROUP $g"))
            for (r in ACTIONS) if (r[0].startsWith("k")) l.add(r)
            l.add(arrayOf("other", "OTHER KEY…"))
            l.add(arrayOf("none", "NOTHING"))
            return l.toTypedArray()
        }

        // the ring's font has capitals, digits and a few signs: "STOP (S)" -> "STOP"
        fun shortLabel(name: String): String {
            var n = name.replace(Regex("\\s*\\(.*?\\)"), "")
                .uppercase(Locale.ROOT)
                .replace(Regex("[^A-Z0-9 +\\-:/.]"), "")
                .trim()
            if (n.isEmpty()) n = "KEY"
            return if (n.length > 12) n.substring(0, 12) else n
        }

        fun actionName(v: String): String {
            if (v == "same") return "SAME AS MAIN"
            for (r in ACTIONS) if (r[0] == v) return r[1]
            for (r in STICK_ROLES) if (r[0] == v) return r[1]
            if (v.startsWith("ck")) return "CTRL+${keyName(v.substring(1))}"
            if (v.startsWith("k")) return "KEY ${keyName(v)}"
            return v.uppercase(Locale.ROOT)
        }

        // every key of the "other key" list: letters, digits, F1-F12 and the rest of the keyboard
        fun allKeys(): List<Array<String>> {
            val l = ArrayList<Array<String>>()
            for (c in 'A'..'Z') l.add(arrayOf("k${c.code}", c.toString()))
            for (c in '0'..'9') l.add(arrayOf("k${c.code}", c.toString()))
            for (f in 1..12) l.add(arrayOf("k${0x6f + f}", "F$f"))
            val vk = intArrayOf(27, 32, 9, 13, 8, 16, 17, 18, 46, 45, 36, 35, 33, 34, 38, 40, 37, 39, 192)
            val nm = arrayOf(
                "ESC", "SPACE", "TAB", "ENTER", "BACKSPACE", "SHIFT", "CTRL", "ALT",
                "DELETE", "INSERT", "HOME", "END", "PAGE UP", "PAGE DOWN", "UP", "DOWN", "LEFT", "RIGHT", "`"
            )
            for (i in vk.indices) l.add(arrayOf("k${vk[i]}", nm[i]))
            return l
        }

        fun keyName(v: String): String {
            for (k in allKeys()) if (k[0] == v) return k[1]
            return v
        }

        fun radialValue(p: SharedPreferences, slot: Int): String =
            p.getString("pad_radial_$slot", RADIAL_DEFAULTS[slot]) ?: RADIAL_DEFAULTS[slot]

        // ---- a connected gamepad: its buttons and sticks light up their places
        fun indexOfKey(code: Int): Int = when (code) {
            KeyEvent.KEYCODE_BUTTON_A, KeyEvent.KEYCODE_DPAD_CENTER -> 0
            KeyEvent.KEYCODE_BUTTON_B -> 1
            KeyEvent.KEYCODE_BUTTON_X -> 2
            KeyEvent.KEYCODE_BUTTON_Y -> 3
            KeyEvent.KEYCODE_BUTTON_L1 -> 4
            KeyEvent.KEYCODE_BUTTON_R1 -> 5
            KeyEvent.KEYCODE_BUTTON_L2 -> 6
            KeyEvent.KEYCODE_BUTTON_R2 -> 7
            KeyEvent.KEYCODE_BUTTON_THUMBL -> 8
            KeyEvent.KEYCODE_BUTTON_THUMBR -> 9
            KeyEvent.KEYCODE_BUTTON_START, KeyEvent.KEYCODE_MENU -> 10
            KeyEvent.KEYCODE_BUTTON_SELECT -> 11
            KeyEvent.KEYCODE_DPAD_UP -> 12
            KeyEvent.KEYCODE_DPAD_DOWN -> 13
            KeyEvent.KEYCODE_DPAD_LEFT -> 14
            KeyEvent.KEYCODE_DPAD_RIGHT -> 15
            // DirectInput pads (numbered buttons), in the native side's order
            KeyEvent.KEYCODE_BUTTON_1 -> 2
            KeyEvent.KEYCODE_BUTTON_2 -> 0
            KeyEvent.KEYCODE_BUTTON_3 -> 1
            KeyEvent.KEYCODE_BUTTON_4 -> 3
            KeyEvent.KEYCODE_BUTTON_5 -> 4
            KeyEvent.KEYCODE_BUTTON_6 -> 5
            KeyEvent.KEYCODE_BUTTON_7 -> 6
            KeyEvent.KEYCODE_BUTTON_8 -> 7
            KeyEvent.KEYCODE_BUTTON_9 -> 11
            KeyEvent.KEYCODE_BUTTON_10 -> 10
            KeyEvent.KEYCODE_BUTTON_11 -> 8
            KeyEvent.KEYCODE_BUTTON_12 -> 9
            else -> -1
        }

        fun fromPad(@Suppress("UNUSED_PARAMETER") d: InputDevice?, source: Int): Boolean =
            (source and InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD ||
                (source and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK
    }
}
