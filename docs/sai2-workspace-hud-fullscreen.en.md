# SAI2 Workspace Chrome, SFL "Other" Menu Injection, Rounded-Corner Safe Area, and Native Full Screen

Languages: **English** · [简体中文](sai2-workspace-hud-fullscreen.zh-cn.md) · [日本語](sai2-workspace-hud-fullscreen.ja.md) · [Русский](sai2-workspace-hud-fullscreen.ru.md)

This document explains the Android workspace layout architecture implemented in SAI2-Native: optional host-shell menu injection into SAI2's SFL **Other** menu, API 29–36 display-cutout and rounded-corner safe-area handling, Win32/SFL HLE support for SAI2's native **Window → Full Screen** three-stage mode, and the clean-exit / recovery contract.

## 1. Design Summary

To maximize drawing area on Android tablets and phones without sacrificing host-shell controls (IME, stylus mapping, language switching, diagnostics, and certificate import) or safety on rounded screens, SAI2-Native uses a combined architecture:

1. **Dual-mode host chrome (Injected SFL "Other" menu + Kotlin top/bottom bar fallback):** When a SHA-verified SAI2 profile supplies `sfl_other_menu_id`, the user can hide the Android Kotlin top toolbar and bottom telemetry strip and access every host action directly inside SAI2's own **Other (`其他(O)`)** menu. Unsupported builds, uninitialized machine identity, and abnormal exits automatically fail closed to the Kotlin top/bottom chrome.
2. **Four-corner rounded-corner and cutout safe area (`DisplaySafeAreaPolicy`):** The host surface is framed away from display cutouts (API 29+) and hardware rounded screen corners (API 31+) using `ceil(R × 0.42)` clearance, keeping all four corner controls unobstructed in every SAI2 window state.
3. **Full support for SAI2's native `Window → Full Screen` (`0 → 1 → 2 → 0`):** Native fullscreen stage 1 hides the redundant Win32 title bar and red `[×]` button while keeping the SFL menu bar (`File ... Other`) accessible at the top; stage 2 hides both bars for pure canvas focus, shows a localized exit-hint Toast on entry, and pairs with an Android Back-key escape hatch (`Exit Full Screen` / `Show Top Toolbar`).
4. **Clean-exit handoff to Launcher:** In chrome-hidden injected mode, closing SAI2 cleanly (`File → Exit` or red `[×]`) flushes SAF leases and exits cleanly back to the Android Launcher, while abnormal exits automatically reveal the Kotlin toolbar for recovery and diagnostics.

## 2. SFL "Other" Menu Injection & Runtime Boundary

### 2.1 Profile Gating & Fail-Closed Guarantee

Host menu injection is strictly opt-in per validated PE build and never guesses menu IDs:

- Each matched profile under `apps/sai2/profiles/` declares `sfl_other_menu_id` and read-only `SYSTEMAX-WININFO` fullscreen observation fields (`sfl_wininfo_flags_offset=0xdc`, `sfl_wininfo_fullscreen_flag_mask=0x02`, `sfl_wininfo_fullscreen_offset=0xe2`), all validated alongside PE `TimeDateStamp`, `SizeOfImage`, and SHA-256:
  - Alpha **2026-12-06** (`apps/sai2/profiles/sai2_6b1540f5.json`): `0x200a8`
  - Alpha **2026-12-21** (`apps/sai2/profiles/sai2_6b28887b.json`): `0x200aa`
- `apps/sai2/overrides.cpp` validates `sfl_other_menu_id` within `0x20000..=0x27FFF` and logs `sfl=matched+fs menu=matched(0x...)` in the profile summary.
- When no profile matches (or `sfl_other_menu_id` is absent/invalid), `recomp::apps::is_application_host_menu_supported()` returns `false`, hiding the **Hide Bar** toggle and keeping the Kotlin dual-bar UI active.

### 2.2 Generic Boundary vs. SAI2 SFL Adapter

- **Generic runtime boundary (`runtime/include/application_runtime.hpp`):** Exposes only target-neutral structs and functions (`recomp::host::HostMenuEntry`, `HostMenuActionCallback`, `is_application_host_menu_supported`, `configure_application_host_menu`, `set_application_host_menu_action_callback`, `notify_application_desktop_metrics_changed`, `is_application_fullscreen_chrome_hidden`, `get_application_fullscreen_chrome_hidden_enter_generation`), with zero SFL or SAI2 internals leaking into `runtime/`. On the Android Kotlin side, the mirrored `RecompTargetHostAdapter` boundary keeps `android/app/src/main/kotlin/com/recomp/host/` target-neutral while SAI2-specific menu/certificate/stylus-slot adapters live in `apps/sai2/android/kotlin/com/recomp/host/sai2/` (`Sai2TargetHostAdapter`).
- **App-owned SFL adapter (`apps/sai2/sai2_sfl_layout.hpp`, `apps/sai2/sai2_win32_iat_hle.cpp`):**
  - Reserves a disjoint Win32 menu command band (`0x28100..=0x281EF` for actions, `0x281F0..=0x281FD` for depth-2 submenus, `0x281FE` for separators), avoiding collisions with SAI2 built-ins (`0x20000..0x20FFF`) and `sai2-plugin-framework` command ranges (`0x28000..0x280FF`, `0x29001`).
  - Identifies the **Other** popup `HMENU` via SFL's `SetMenuInfo(MIM_MENUDATA)` category tag and injects/refreshes entries lazily on `WM_INITMENUPOPUP (0x0117)` (capturing `wParam` before `WindowManager::send_message` because `call_guest_from_host` shares `t_current_ctx` and guest `WndProc` may clobber volatile Win64 `R8/R9`).
  - Rebuilds host items idempotently, escapes `&` to `&&` so mnemonic parsing never drops ampersands, attaches SFL's native dark-theme checkbox sentinel (`hbmpItem = 3` + `MFS_CHECKED`) for checkable items, preserves submenu handles across `GetMenuItemCount`, and frees host-owned submenus on `DestroyMenu`.
  - Intercepts the full 32-bit `WM_COMMAND (0x0111)` `wParam` in `u32_PostMessageW` / `u32_SendMessageW` for `0x28100..=0x281EF` and dispatches asynchronously to the Android UI thread via JNI `RecompNativeBridge.onHostMenuAction`.

### 2.3 Injected Host Menu Entries

| Entry | Submenu | Behavior |
|---|---|---|
| Toggle Soft Keyboard | — | Shows/hides the Android IME |
| Stylus Button Mapping | — | Opens stylus side-button / eraser-tip / slot-override dialog |
| Language ▸ | `English`, `日本語`, `简体中文`, `繁體中文` | Checkmarked active locale; triggers clean-process locale restart |
| Runtime Diagnostics | — | Opens live self-diagnostics report dialog |
| Add / Replace Certificate | — | Launches SAF `.slc` certificate picker |
| Restart SAI2 | — | Flushes SAF leases and relaunches in a fresh process |
| *(Separator)* | — | Visual boundary before shell chrome toggle |
| Show Top Toolbar | — | Checkable toggle restoring the Kotlin top/bottom bar layout |

## 3. Rounded-Corner & Display-Cutout Safe Area

### 3.1 API 29–36 Compatibility (`DisplaySafeAreaPolicy.kt`)

- **Edge-to-edge delivery:** `RecompGameActivity` calls `window.setDecorFitsSystemWindows(false)` on API 30+ (required even on Android 15/16 when `targetSdk = 34` does not auto-enable edge-to-edge) and listens for insets on `window.decorView`.
- **Merged hardware inset sources:**
  - **API 29–30:** Merges `WindowInsets.displayCutout` with `Display.cutout`.
  - **API 31–36:** Additionally merges `WindowInsets.getRoundedCorner(...)` with `Display.getRoundedCorner(...)` for all four corners (`TOP_LEFT`, `TOP_RIGHT`, `BOTTOM_LEFT`, `BOTTOM_RIGHT`).
- **Clearance formula:** For corner radius `R`, `roundedCornerChordInset(R) = ceil(R × 0.42)`. This exceeds the pure circular 45° tangent `(1 - √2/2) × R ≈ 0.293 R` so corner widgets clear continuous-curvature (squircle) tablet glass with a small visual margin.
- **Layout rules:**
  - **Kotlin dual-bar fallback visible:** The top and bottom Kotlin bars absorb the rounded-corner padding (`surfaceTop = 0`, `surfaceBottom = 0`); `surfaceLeft`/`surfaceRight` retain only display-cutout insets so no horizontal area is wasted.
  - **Injected mode (Kotlin bars hidden):** `surfaceContainer` applies four-sided safe padding `max(cutout, ceil(R × 0.42))`. On the reference `3392×2400` tablet (`R = 78 px`), each side gets `33 px`, producing a `3326×2334` guest desktop (`+118 px` height over the `2216 px` dual-bar desktop) while keeping top-left menus, top-right red `[×]`, bottom-left brush presets, and bottom-right memory/disk bars unobstructed.

### 3.2 Live Surface Resize & Input Coordinate Invariants

Toggling the Kotlin chrome resizes `SurfaceView` dynamically without restarting SAI2. Three invariants prevent clipping and stylus drift:

1. **BLAST buffer geometry tracking (`runtime/src/core/android_jni_bridge.cpp`):** On Android 16 BLAST `SurfaceView`, `ANativeWindow_getWidth/Height` reflects the new view bounds while the underlying producer buffer stays locked to the previous `ANativeWindow_setBuffersGeometry` size. `nativePresentToSurface` tracks the last applied `(ANativeWindow*, width, height)` tuple and always re-applies `ANativeWindow_setBuffersGeometry` on change, preventing SurfaceFlinger stretch or bottom clipping.
2. **Guest-UI-thread safe-point desktop resize (`apps/sai2/sai2_win32_iat_hle.cpp`):** `nativeResizeCanvas` sets an atomic pending flag and wakes the Guest UI thread via `WM_NULL`; `u32_GetMessageW` / `u32_PeekMessageW` executes `apply_pending_primary_desktop_resize()` strictly on the Guest thread (never calling Guest WndProcs from the Android UI thread).
3. **Live WinTab context rescaling (`runtime/include/wintab_hle.hpp`):** `WinTabManager::set_logical_desktop(w, h)` updates already-open `WinTabContext::lc` extents (`lcInExtX/Y`, sign-preserving `lcOutExtX/Y`, `lcSysExtX/Y`) so stylus hover and contact coordinates remain 1:1 aligned immediately after any chrome resize.

## 4. Native `Window → Full Screen` Support (`mode 0 / 1 / 2`)

### 4.1 SAI2 Three-Stage Full Screen State Machine

SAI2's **Window → Full Screen** command (`0x201aa`, default shortcut `F11`) cycles `SYSTEMAX-WININFO+0xe2` through `0 → 1 → 2 → 0` and persists the chosen mode across restarts:

| Mode (`WININFO+0xe2`) | Title bar & red `[×]` | SFL Menu bar (`File ... Other`) | Workspace / Notes |
|---|---|---|---|
| `0` (Normal Maximized) | Visible | Visible | Maximized outer frame with hidden side resize borders (`-frame_x`); all four corners sit inside the safe area |
| `1` (Full Screen Stage 1) | **Hidden** | **Visible** (moves to top of surface) | Reclaims `~40 px` of title-bar height while keeping **Other** directly reachable; exact monitor rect `(0, 0, W, H)` |
| `2` (Full Screen Stage 2) | **Hidden** | **Hidden** | Maximum pure canvas (`client_rect.top == 0`); panels collapse with `Show All UI Panels`; exit via Android Back or `F11` |

### 4.2 Win32 / SFL HLE Fixes Enabling Native Full Screen

Four chained HLE behaviors were aligned with Windows/SFL expectations:

1. **Preserve `WS_MAXIMIZE` in `SYSTEMAX-WININFO+0xc0` (`apps/sai2/sai2_win32_iat_hle.cpp`):** `sfl_sync_primary_caption_controls()` strips only `WS_MINIMIZEBOX | WS_MAXIMIZEBOX` (which alone govern min/max buttons in SFL's `WM_NCCALCSIZE` and `WM_NCPAINT`) and leaves `WS_MAXIMIZE` intact. `SflSetFullScreenMode` reads `WS_MAXIMIZE` from `WININFO+0xc0` to record `was_maximized` and invoke `SetWindowPos(..., 0x3f)` instead of falling into a no-op `ShowWindow(SW_SHOWMAXIMIZED)`.
2. **Dispatch `WM_WINDOWPOSCHANGING (0x0046)` (`runtime/src/gui/user32_wm.cpp`):** `WindowManager::set_window_pos` sends `WM_WINDOWPOSCHANGING` before applying geometry (unless `SWP_NOSENDCHANGING` is set) and honors the window's modified `WINDOWPOS` instead of forcing the maximized `-frame_x` overhang.
3. **Emit `WM_SIZE` / `WM_MOVE` on `SWP_FRAMECHANGED` client-rect deltas (`runtime/src/gui/user32_wm.cpp`):** When `refresh_nonclient_metrics` (`WM_NCCALCSIZE`) changes `client_rect` even though outer window dimensions are unchanged (such as `mode 1 → mode 2`), `set_window_pos` clears `SWP_NOSIZE` / `SWP_NOMOVE` in `WM_WINDOWPOSCHANGED` so `DefWindowProcW` notifies SAI2 to re-layout its workspace children.
4. **Startup-persisted fullscreen origin snap (`runtime/src/gui/user32_wm.cpp`):** In `move_window`, if a maximized top-level window reports borderless `client_rect.left == 0` after `WM_NCCALCSIZE` while positioned at `x < 0`, it snaps cleanly to `(0, 0, desk_w, desk_h)`.

### 4.3 Touch-Only Escape Hatch & Entry Hint Toast for Stage 2

Because Stage `2` hides SFL's menu bar (`File ... Other`), touch-only tablets without a hardware `F11` key need both an entry cue and a guaranteed exit path:

- `RecompNativeBridge.nativeIsPrimaryMenuBarHidden()` observes Stage `2` using the profile-validated read-only `SYSTEMAX-WININFO` fields (`+0xdc` fullscreen-capable flag and `+0xe2` low-nibble stage, requiring zero lifter hooks) and fails closed to pure Win32 geometry (`client_rect.left == 0 && client_rect.top == 0` on the non-empty primary HWND) on unprofiled builds.
- `RecompNativeBridge.nativeGetFullscreenStage2EnterGeneration()` exposes a lock-free rising-edge counter covering runtime `1 → 2` toggles, Classic theme, `SC_RESTORE` resets, and cold-start persisted Stage `2`; on each rising edge, `RecompGameActivity` shows a localized exit-hint Toast (`recomp_toast_fullscreen_mode2_hint` in `en`, `ja`, `zh-rCN`, and `zh-rTW`).
- Pressing Android **Back** whenever the Kotlin top toolbar is hidden **or** `nativeIsPrimaryMenuBarHidden()` is true opens a localized recovery dialog offering **Exit Full Screen** (sends `VK_F11`, cycling out of Stage `2`) and/or **Show Top Toolbar**.
- Physical keyboards also forward `KEYCODE_F11 → VK_F11 (0x7A)`.

## 5. Exit Lifecycle & Recovery Contract

Evaluated by `HostChromeSettings.kt` (coordinated with `Sai2TargetHostAdapter.kt`):

- **Injected mode + clean exit (`File → Exit` or red `[×]`, lifecycle state `2`, no locale restart in progress):** Flushes SAF leases, calls `finishAndRemoveTask()`, and retires the process cleanly to the Android Launcher (preventing single-shot recompiled PE `.data/.bss` global reuse).
- **Dual-bar fallback + clean exit:** Stays in `RecompGameActivity` with **Boot SAI2** available for clean-process relaunch.
- **Abnormal exit / crash (lifecycle state `3`), unready machine identity, or unsupported profile:** Forces the Kotlin top/bottom chrome visible so **Restart SAI2** and **Diag** are immediately accessible.

## 6. Architectural Trade-offs Considered

During device evaluation, two narrower alternatives were compared against the adopted design:

- **Horizontal-only `R`-width pillar insets with `top = bottom = 0` (`mode 1` forced):** Saves no net area on `3392×2400 (R = 78)` (`3236×2400`, same `95.4%` retention as four-sided `33 px`), creates noticeable left/right pillars, places menus/status bars directly inside Android top/bottom system gesture zones, and overrides SAI2's own persisted fullscreen preference.
- **Locking `mode 0` + disabling rounded-corner avoidance + hiding the red `[×]` (`WS_SYSMENU`):** Gives zero-bezel `3392×2400` presentation on the reference tablet where `mode 0`'s `~40 px` title bar buffers the top-left corner, but turns the title bar into a non-interactive decorative strip (yielding nearly the same net canvas height as Option 1 in `mode 1`), overlaps Android top/bottom edge gestures, removes native `mode 1 / 2` flexibility, and generalizes poorly to smaller/higher-radius screens.

Keeping four-corner `DisplaySafeAreaPolicy` framing together with full native `Window → Full Screen` (`0 / 1 / 2`) support preserves standard SAI2 ergonomics while maximizing safe usable canvas across devices.

## 7. Verification Coverage

- **C++ runtime & HLE unit tests (`tests/gui_p2a_tests.cpp`):**
  - `test_sfl_host_menu_injection_and_desktop_resize`: verifies `WM_INITMENUPOPUP` injection, volatile `R8/R9` clobber resilience, `&` escaping, depth-2 `Language` submenu handle stability, `WM_COMMAND` interception vs. native pass-through, live `WinTabManager::set_logical_desktop` rescaling, and safe-point desktop resize.
  - `test_fullscreen_windowposchanging_and_framechanged`: verifies `WM_WINDOWPOSCHANGING` rect override, `mode 0 → 1 → 2 → 0` transitions via `SetWindowPos(..., 0x3f)`, `WM_SIZE` emission on `SWP_FRAMECHANGED` client-rect changes, and `WS_MAXIMIZE` preservation under `apply_sai2_sfl_virtual_style_policy`.
  - `test_fullscreen_stage2_enter_generation_and_profile_fallback` (`[FULLSCREEN-STAGE2-HINT]`): verifies read-only `WININFO+0xdc/+0xe2` Stage `2` rising-edge tracking, cold-start persisted mode `2`, `SC_RESTORE` reset, and unprofiled Win32 `client.top: >0 → 0` fallback.
- **Profile & boundary tests (`tests/test_sai2_profiles.py`):** validates `sfl_other_menu_id`, `WININFO` fullscreen fields in both maintained profiles, fail-closed rejection on malformed entries, and zero SAI2 coupling in the generic Kotlin host layer.
- **Kotlin pure-policy checks:** validates `DisplaySafeAreaPolicy` (API 29–36 cutout + rounded-corner clearance) and `HostChromeSettings` chrome/exit truth tables.
- **On-device ARM64 verification:** 9/9 ARM64 regression suites (`fail_mask = 0x0`, `BENCH_OK` pixel hash `0x3C979C9DB88FA157`) plus live verification on the reference Android 16 tablet (`OPD2413`).
