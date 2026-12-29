package com.recomp.host.sai2

import android.graphics.Color
import android.util.Log
import android.view.Gravity
import android.view.ViewGroup
import android.widget.CheckBox
import android.widget.LinearLayout
import android.widget.TextView
import com.recomp.host.RecompNativeBridge
import com.recomp.host.RecompTargetHostAdapter
import org.ra3native.R

/**
 * SAI2-specific stylus mapping dialog extension for the in-memory
 * alternate-tool-slot Eraser override POC.
 */
object Sai2StylusSlotOverrideUi {
    private const val TAG = "SAI2Native"

    fun attachToDialog(
        host: RecompTargetHostAdapter.HostContext,
        content: LinearLayout,
    ): () -> Boolean {
        val activity = host.activity
        val hudContext = host.hudContext
        val slotState = if (RecompNativeBridge.loaded) {
            val state = RecompNativeBridge.nativeGetStylusSlotOverrideState()
            Log.i(TAG, "StylusSlotOverride state=${state.joinToString(",")}")
            state
        } else {
            IntArray(0)
        }

        val overrideState = StylusSlotOverrideSettings.load(activity)
        val slotSupported = slotState.size >= 19 && slotState[18] != 0
        val overrideLabelText = hudContext.getString(R.string.recomp_stylus_slot_override)
        val overrideEnabled = slotSupported || overrideState.enabled

        val overrideBox = CheckBox(activity).apply {
            contentDescription = overrideLabelText
            text = null
            isChecked = overrideState.enabled
            isEnabled = overrideEnabled
            minimumWidth = 0
            minimumHeight = 0
            setPadding(0, 0, 0, 0)
            buttonDrawable = activity.resources.getDrawable(R.drawable.ic_stylus_slot_checkbox, activity.theme)
            buttonTintList = null
            layoutParams = LinearLayout.LayoutParams(host.dp(24), host.dp(24))
        }
        val overrideLabel = TextView(activity).apply {
            text = overrideLabelText
            textSize = 14f
            setTextColor(Color.WHITE)
            gravity = Gravity.CENTER_VERTICAL
            setPadding(host.dp(8), 0, 0, 0)
            isEnabled = overrideEnabled
            alpha = if (overrideEnabled) 1f else 0.5f
            layoutParams = LinearLayout.LayoutParams(
                0,
                ViewGroup.LayoutParams.WRAP_CONTENT,
                1f,
            )
        }
        val overrideRow = LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, host.dp(10), 0, host.dp(2))
            addView(overrideBox)
            addView(overrideLabel)
            setOnClickListener {
                if (overrideBox.isEnabled) overrideBox.toggle()
            }
        }
        content.addView(overrideRow)
        content.addView(
            TextView(activity).apply {
                text = hudContext.getString(R.string.recomp_stylus_slot_override_note)
                textSize = 12f
                setPadding(0, host.dp(2), 0, host.dp(4))
            },
        )

        return save@{
            val previousOverride = StylusSlotOverrideSettings.load(activity)
            val wantOverride = overrideBox.isChecked
            val returned = RecompNativeBridge.nativeSetStylusSlotOverride(
                wantOverride,
                previousOverride.backup,
            )
            var backup = previousOverride.backup
            if (returned.size >= 12 && returned[2] != 0) {
                backup = IntArray(6) { returned[6 + it] }
            }
            if (!wantOverride && returned.size >= 4 && returned[0] == 0 && returned[3] == 0) {
                backup = null
            }
            if (wantOverride && backup == null) {
                false
            } else {
                StylusSlotOverrideSettings.save(
                    activity,
                    StylusSlotOverrideSettings.State(wantOverride, backup),
                )
            }
        }
    }
}
