# RA3-Native legacy runtime ↔ SAI2 x64 runtime concept map

Languages: [简体中文](x64-runtime-concept-map.zh-cn.md) · **English** · [Русский](x64-runtime-concept-map.ru.md) · [日本語](x64-runtime-concept-map.ja.md)

This is a naming and responsibility **provenance map**, not documentation for a compatibility-layer API.

## 1. Scope and how to read

- **Legacy side**: the inherited x86→ARM64 runtime kept in `runtime/*.cpp` and `runtime/*.h`, plus its `runtime/third_party/`.
- **New side**: SAI2 x64 recompilation and Win32/WinTab HLE in `runtime/include/` and `runtime/src/`, with SAI2-specific HLE, profile/LPK adapters, window policy, and input policy under `apps/sai2/`. Both are built by the top-level `CMakeLists.txt`.
- Snapshot baseline: RA3-Native `origin/main` = `420f4bf`; at the time of writing, `feature/x64-base` = `fe64cf3`. Then `git diff --name-status origin/main..HEAD -- runtime` added new-runtime files only; it did not modify or delete inherited `runtime/*.cpp` / `runtime/*.h`.
- Architecture migration update (2026-12-24, `9da4c51`): SAI2-specific Win32/WinTab HLE, window policy, profile/LPK adapters, and input policy moved to `apps/sai2/`; the runtime calls the application layer through `runtime/include/application_runtime.hpp`. The duplicate legacy `sai2_base_abi.hpp` was retired in favor of canonical helpers in `recomp_helpers.hpp`. The inherited legacy side remains frozen.
- Relationship labels:
  - **Conceptual counterpart**: similar responsibility, but types, width, thread model, or calling convention may differ.
  - **Split/expanded responsibility**: one legacy file or namespace was reorganized into several new modules.
  - **New-side only**: the RA3 legacy runtime has no equivalent; do not invent a same-named legacy function.

The main tables read in both directions: left to right answers “where did this RA3 logic go in the x64 runtime?”, and right to left answers “which legacy concept does this new module resemble?”. Section 3 provides a new→legacy quick index.

## 2. Bidirectional main tables

### 2.1 Execution model, Guest memory, and modules

| Concept | RA3-Native legacy runtime | SAI2 x64 runtime | Relationship and boundaries |
|---|---|---|---|
| Guest address window and page commit | `runtime/guest.h`: `namespace guest`, `base`, `init()`, `commit(addr,size)`, `host(addr)` | `runtime/include/guest_vma.hpp`: `recomp::mem::GuestVmaManager`, `virtual_alloc/free/protect/query`, `VmaRegion`, `MemoryBasicInformation64` | **Conceptual counterpart/expanded**. The legacy side commits directly into a 32-bit Guest window of roughly 4 GiB; the new side manages reserve/commit/protect/query for a 64-bit, low-39-bit-restricted VA space. |
| Guest memory access | `runtime/guest.h`: `guest::load<T>(uint32_t)`, `guest::store<T>(uint32_t,T)`; `G8/G16/G32/S8/S16/S32` in `runtime/cpu.h` | `runtime/include/recomp_helpers.hpp`: `recomp::mem_r<T>(uint64_t)`, `mem_w<T>`, `mem_r_probed/mem_w_probed` | **Conceptual counterpart**. Addressing widens from 32 to 64 bits and gains fault-probing paths; do not wholesale rename legacy macros/functions to the new templates. |
| Machine state of a recompiled function | `runtime/cpu.h`: `struct CPU`, `struct X128`, `using LiftedFn = void (*)(CPU*)` | `runtime/include/recomp_helpers.hpp`: `struct CPUContext`, `using RecompFn = void (*)(CPUContext*)` | **Direct conceptual successor, not layout-compatible**. Legacy state holds 32-bit GPRs plus x87/MMX/XMM; new state explicitly holds Win64 GPR/RIP/RFLAGS/XMM and related state. The different names are intentional. |
| Windows unwind context | `runtime/cpu.h` only has `GuestLongjmp`, which has no unwinding semantics | `runtime/include/guest_unwind.hpp`: `Context64`, `ExceptionRecord64`, `RuntimeFunction`, `rtl_virtual_unwind`, `hle_RtlUnwindEx`; `runtime/src/os/guest_seh.cpp` | **Mostly new-side only**. Legacy `longjmp` is a local RA3 game convention; the new side supplies Win64 x64 SEH, hardware faults, and MSVC C++ EH contexts. `Context64` is not an alias for `CPUContext`. |
| Indirect call/jump dispatch | `runtime/cpu.h`: `call_target(CPU*,uint32_t)`, `call_target_ic`, `LiftedEntry lifted_table[]`, `ICALL` | `runtime/include/recomp_helpers.hpp`: `recomp::dispatch_indirect(CPUContext*,uint64_t)`; `ModuleManager::resolve_code_va/try_dispatch_hle` | **Analogous/expanded**. Legacy dispatch searches RA3’s static lifted table and import stubs; the new side also crosses recompiled PEs, HLE built-in modules, and exports. |
| Re-entering Guest from the host | The generated runner calls lifted functions through `LiftedFn(CPU*)` | `runtime/src/core/abi_thunks.cpp`: `call_guest_from_host`, `current_guest_tid`; callback paths in `runtime/src/os/guest_thread.cpp` | **Conceptual counterpart**. The new side explicitly bridges Win64 arguments and return values and checks whether the current thread may execute Guest code. |
| PE image representation and loading | `runtime/pe_loader.h/.cpp`: `pe::Image`, `pe::Section`, `pe::load(path,img,err)`; `runtime/launch.h`: `rt::launch` | `runtime/include/module_manager.hpp`: `RecompModuleDesc`, `LoadedModule`, `ModKind`, `ModuleManager`; `runtime/include/pe_runner.hpp`: `run_recompiled_pe_exe` | **Expanded responsibility**. Legacy loading prepares an image for the single RA3 runner; the new side manages HLE built-in, recompiled-PE, and data-only modules together with export forwarding, resources, and relocations. |
| Executable entry/runner | `runtime/runner.cpp`, `loadtest.cpp`, `launch.cpp`, plus externally generated `lifted_*.cpp` from `LIFTED_DIR` producing `ra3run` | `runtime/src/core/main_cli.cpp`, `recomp_exe_main.cpp`, `pe_runner.cpp` | **Analogous role**. Legacy is a single-target RA3 runner; the new side serves the standalone CLI, multi-module recompiled PEs, and the Android host. |
| General host heap allocation | `runtime/heap.cpp`: `gmalloc`, `gfree`, `grealloc`, `gsize`, `heapInit` | `runtime/include/guest_heap.hpp`: `recomp::mem::init_guest_heap`, `hle_malloc/calloc/realloc/free` | **Easily confused; not a direct mapping**. Legacy `g*` manages the RA3 Guest heap; new `hle_*` is host allocation machinery for HLE/new runtime objects. Sharing the word “heap” is not a reason to give them identical names. |

### 2.2 Win32 HLE, threads, and error state

| Concept | RA3-Native legacy runtime | SAI2 x64 runtime | Relationship and boundaries |
|---|---|---|---|
| Win32 import registration and dispatch | `runtime/imports.h/.cpp`: `namespace imports`, `HostFn=void(*)(CPU*)`, `Entry`, `registerFn`, `registerData`, `bind`, `addDynamic`, `lookup` | `runtime/include/module_manager.hpp`: `register_hle_module`, `register_hle_export`, `lookup_hle_stub_va`, `try_dispatch_hle`, `get_proc_address`; `reg(...)` tables and `k32_*`/`u32_*` in `apps/sai2/sai2_win32_iat_hle.cpp` | **Expanded responsibility**. Legacy focuses on RA3 IAT/dynamic stub binding; the new side also keeps static Win32 IATs and resolves DLL forwarders/modules. x64 thunks no longer use the `CPU*` signature. |
| Kernel32/OS API HLE | `runtime/kernel32.cpp`, `runtime/misc.cpp` (plus `dsound.cpp`, `ws2.cpp` as needed) | `runtime/include/ntdll_kernel_hle.hpp`, `runtime/src/os/ntdll_kernel_hle.cpp`, `apps/sai2/sai2_win32_iat_hle.cpp` | **Split responsibility**. Legacy is the subset and game-specific behavior RA3 needs; the new side separates generic ntdll/kernel objects, files, registry, and synchronization from the SAI2-specific import layer. Map APIs via registrations, not filenames. |
| TEB, LastError, thread identity | `runtime/cpu.h`: `CPU::fsbase`; `lastErrorAddr()`, `setLastError`, `getLastError` in `runtime/kernel32.cpp` read/write shared game TEB state; `imports.cpp`: `thread_local Entry* current` | `CPUContext::gs_base`; `t_current_ctx`, `current_guest_tid` (`abi_thunks.cpp`/`guest_thread.cpp`); `t_last_error`, `hle_GetLastError/setLastError` in `ntdll_kernel_hle.cpp` | **Same role, different mechanism**. x86 FS/TEB maps to x64 GS/TEB offsets; LastError synchronizes thread-local state with the Guest TEB. Do not rely on the legacy `CPU::fsbase` field name. |
| Guest threads and thread-exit callbacks | The legacy runtime hosts game threads directly, with details spread across `kernel32.cpp`; there is no separate x64-style thread abstraction | `runtime/src/os/guest_thread.cpp`: `call_guest_from_host`, `current_guest_tid`, `FlsManager::run_thread_exit_callbacks`; `runtime/include/guest_fls.hpp`, `guest_sync.hpp` | **Reorganized/expanded on the new side**. Legacy analogs are the TEB and kernel32 thread APIs; the new side explicitly separates host threads from Guest TIDs and implements FLS callback semantics. |
| Critical sections/SRW locks | Legacy behavior is inline/game-specific in `runtime/kernel32.cpp`; there are no separately named types | `runtime/include/guest_sync.hpp`: `RtlCriticalSection64`, `SrwLock64`, `hle_enter/leave_critical_section`, `hle_acquire/release_srw_lock_*`; implemented in `guest_thread.cpp` | **Conceptual counterpart/new-side WOW semantics**. Different names are appropriate; do not replace the new futex/SRW implementation with the simplified legacy critical section. |
| Exceptions and crash diagnosis | No dedicated SEH subsystem; only `GuestLongjmp` in `runtime/cpu.h`; diagnostics mainly use `rt::log`/trace | `runtime/src/os/guest_seh.cpp`, `crash_reporter.cpp`, `runtime/include/crash_reporter.hpp`; injected fault tests in `tests/eh_tests.cpp` | **New-side only**. The new side handles Win64 unwind, C++ EH, hardware faults, and dual-stack reports; `GuestLongjmp` is not a substitute interface. |

### 2.3 Input, windows, GDI, and graphics

| Concept | RA3-Native legacy runtime | SAI2 x64 runtime | Relationship and boundaries |
|---|---|---|---|
| Android input to Guest input | `runtime/input.h/.cpp`: `namespace input`, `onTouch`, `onMouse`, `onKey`, `onChar`, `setViewProj`, `dragTick`, `keyEvent`, RA3 HUD/minimap gesture state | `runtime/src/input/agdk_stylus_bridge.cpp`, `runtime/include/wintab_hle.hpp`; `guest_pointer_dispatch.cpp`/`guest_pointer_dispatch.hpp`; `pointer_hle.hpp`, `canvas_gesture.hpp` (generic gesture state machine + `CanvasGesturePolicy` contract) | **Similar role, different implementation**. Legacy converts Android input directly into RA3 game actions and a few Win32 messages; the new side normalizes pen/finger/mouse, then dispatches WinTab, Windows Ink `WM_POINTER`, legacy mouse, and canvas gestures (SAI2 canvas detection and pan/zoom policy live in `apps/sai2/sai2_canvas_gesture.cpp`). Legacy `onTouch` is not a replacement entry point for the new HLE. |
| IME/text input | `onChar` and small message simulations in legacy `runtime/input.cpp`; no complete IMM32 bridge | `runtime/include/ime_bridge.hpp`, `runtime/src/input/ime_bridge.cpp` | **New-side only/expanded**. Do not treat legacy `onChar` as an IME API. |
| Window tree, message queues, button/key state | Legacy `runtime/misc.cpp` and `input.cpp` simulate only the handles/messages RA3 needs; `GetMessageA/PeekMessageA` serve the game loop directly | `runtime/include/user32_queue.hpp`, `runtime/src/gui/user32_wm.cpp`: `WindowManager`, `WinMsg64`, `ThreadMessageQueue`, `VisibleWindowSnap`, `def_window_proc_w`; capture/focus/atomic state coordinated with `guest_thread.cpp` and `ime_bridge.cpp` | **Replacement/expanded responsibility**. Legacy has no complete WindowManager counterpart; the new side is the real Win32 window model SAI2/SFL relies on. |
| GDI/fonts/offscreen rasterization | No separate GDI/FreeType/HarfBuzz HLE; mostly `gfx`/Direct3D paths | `runtime/include/gdi_cpu.hpp`, `runtime/src/gui/gdi_skia.cpp`, `font_registry.hpp`, `font_harfbuzz.cpp`, `runtime/src/dialog/com_file_dialog.cpp`, etc. | **New-side only**. `third_party/freetype` and `third_party/harfbuzz` provide shared glyph measurement and antialiased glyph bitmaps; top-level `third_party/skia` is an optional CPU raster dependency. Legacy `runtime/third_party/etcpak/vma` does not serve them. |
| Final presentation/composition entry points | `runtime/gfx.h`: `namespace gfx` functions `setWindow`, `acquire/release`, `beginFrame/swap`, `drawOverlayAndPresent`; `runtime/gfx_gles.cpp` | `runtime/include/hybrid_compositor.hpp`, `runtime/src/gfx/hybrid_compositor.cpp`; present/JNI calls in `runtime/src/core/android_jni_bridge.cpp` | **Analogous role**. Legacy owns the RA3 egl/vulkan window and frame presentation; the new side owns GDI+3D mixed surfaces, Android Surface presentation, and input/render-thread coordination. Interfaces and thread contracts differ. |
| Direct3D/GPU API translation | `runtime/d3d9.h`, `runtime/d3d9*.cpp`, `d3d9_fx*`, `d3d9_sh*`, `d3d9_ui*`: RA3 D3D9 object layer such as `d3d::Obj`, `d3d::makeSurface` | `runtime/include/d3d11_dxvk_proxy.hpp`, `runtime/src/gfx/d3d11_dxvk_proxy.cpp`, `wgl_angle_proxy.hpp`, `src/gfx/wgl_angle_proxy.cpp` | **Partial role correspondence, not a port**. Legacy targets RA3’s D3D9/D3DX9; new proxies are D3D11/DXGI→DXVK/Vulkan and WGL→ANGLE/GLES, serving optional SAI2 GPU paths. Do not move legacy `d3d::` symbols into the new proxy names. |
| Files/dialogs/SAF | Legacy file enumeration/read/write mainly through `kernel32.cpp`; no SAF lease model | `runtime/src/dialog/com_file_dialog.cpp`, `saf_lease_table.cpp`, `include/saf_lease_table.hpp`, plus GuestHandleTable/file mappings in `ntdll_kernel_hle.cpp` | **Partial overlap, expanded overall**. Basic file-handle roles are similar; SAF/COM file dialogs are Android-host-specific concepts. |

### 2.4 SAI2 application layer and runtime boundary

| Concept | RA3-Native legacy runtime | SAI2 x64 runtime | Relationship and boundaries |
|---|---|---|---|
| Application adaptation and platform-service boundary | No separate application layer; RA3-specific behavior is embedded in the legacy runtime | `runtime/include/application_runtime.hpp` defines the contract; `apps/sai2/application_runtime.cpp` implements Win32 HLE registration/telemetry, profile/LPK setup, input policy, and canvas gesture policy injection | **New-side only**. Generic callers depend only on the contract; SAI2-private paths must not move back into `runtime/`. |
| SAI2-specific HLE, window/gesture policy, and PE profiles | No SAI2/SFL layer on the legacy side | `apps/sai2/sai2_win32_iat_hle.{cpp,hpp}`, `sai2_owned_window_policy.hpp`, `sai2_canvas_gesture.cpp`, `overrides.cpp`, `application_runtime.cpp`, `profiles/*.json` | **Target application layer**. Win32 IAT registration, SAI2/SFL window policy, and canvas gesture policy live with the app; JSON layouts are PE-fingerprinted and validated on load. |
| Shared Win32 HRESULT vocabulary | Legacy modules use literal `0x8007xxxx` values or file-local constants | `runtime/include/win32_status.hpp`: signed `recomp::win32::HRESULT`, `E_*`/`S_*` constants, `hresult_from_win32()`, `hresult_to_guest_rax()` | **Shared runtime vocabulary**. Active HLE paths use the common types; domain-specific D3D/DSound codes, bit flags, and LastError values stay separate. |
| Shared Win32 window-style vocabulary | Legacy code spells styles as literals or file-local values | `runtime/include/win32_window_styles.hpp`: unsigned typed `kWs*` / `kWsEx*` constants and combination masks | **Shared ABI constants**. WindowManager, SAI2 HLE, and tests share them; this separates `WS_EX_NOPARENTNOTIFY=0x4` from `WS_EX_DLGMODALFRAME=0x1`. SFL-private style bits and menu/other flags stay separate. |

### 2.5 Third-party dependency boundary

| Dependency location | Legacy runtime counterpart | New runtime counterpart | Conclusion |
|---|---|---|---|
| `runtime/third_party/etcpak` | DXT→ETC2 conversion dependency of the RA3 x86 runtime | No new x64 call sites; still part of inherited legacy runtime | Keep unchanged to match the RA3-Native tree. |
| `runtime/third_party/vma` | Legacy gfx/Vulkan dependency | No corresponding SAI2 x64 dependency | Do not move or delete merely because it is a runtime dependency. |
| Top-level `third_party/freetype`, `harfbuzz`, `mimalloc`, `skia`, `gfx` | No legacy runtime counterpart | Top-level SAI2 x64 CMake dependencies (glyph shaping, low-39-bit heap, GDI/CPU raster, GPU proxies); FreeType/HarfBuzz are pinned to release tags | New-side only; keep at top level and out of inherited `runtime/third_party`. |

## 3. New→legacy quick index

| SAI2 x64 file/module | Legacy RA3 runtime counterpart/reference | Notes |
|---|---|---|
| `runtime/include/recomp_helpers.hpp`, `src/core/abi_thunks.cpp` | `runtime/cpu.h`, lifted calls from the legacy runner | Machine state is `CPUContext`; no structural replacement for legacy `ICALL`. |
| `runtime/include/guest_vma.hpp` | `runtime/guest.h/.cpp` `namespace guest` | Direct conceptual successor for memory management. |
| `runtime/include/guest_heap.hpp`, `src/mem/guest_heap.cpp` | Only role-adjacent to `runtime/heap.cpp` | **Not** a direct successor to `gmalloc`; do not force identical names. |
| `runtime/include/module_manager.hpp`, `src/core/module_manager.cpp` | Combined roles of `runtime/pe_loader.*`, `imports.*`, `launch.*` | Unified loading, exports, and built-in HLE modules. |
| `runtime/include/pe_runner.hpp`, `src/core/pe_runner.cpp` | `runtime/pe_loader.*`, `runner.cpp`/`loadtest.cpp` | Recompiled-entry executor for the new runtime. |
| `runtime/include/user32_queue.hpp`, `src/gui/user32_wm.cpp` | Snippets of window-message simulation in `runtime/misc.cpp`/`input.cpp` | No complete legacy equivalent; this is the real window/queue/AWM HLE. |
| `runtime/include/gdi_cpu.hpp`, `src/gui/gdi_skia.cpp`, `font_registry.hpp`, `font_harfbuzz.cpp` | No dedicated legacy GDI/font HLE; only presentation role in `runtime/gfx*` | New-side only; do not invent legacy symbol aliases. |
| `runtime/include/ntdll_kernel_hle.hpp`, `src/os/ntdll_kernel_hle.cpp` | OS shims such as `runtime/kernel32.cpp`, `misc.cpp`, `ws2.cpp` | Reorganized generic Win32/ntdll object and HLE layer. |
| `apps/sai2/sai2_win32_iat_hle.cpp` | Binding/dispatch idea from `runtime/imports.cpp`; no RA3 counterpart for the concrete APIs | SAI2-specific; `k32_*`/`u32_*` prefixes are intentional layering. |
| `runtime/include/application_runtime.hpp`, `apps/sai2/application_runtime.cpp`, `apps/sai2/sai2_canvas_gesture.cpp`, `apps/sai2/overrides.cpp`, `apps/sai2/profiles/*.json` | No separate application layer or PE-fingerprinted profile on the legacy side | SAI2 HLE, window policy, canvas gesture policy, profile/LPK, and input policy enter through a generic boundary; the generic runtime does not include SAI2 application headers. |
| `runtime/include/win32_status.hpp` | File-local constants or direct literals in legacy modules | Signed HRESULT vocabulary; Win32 facility statuses come from `hresult_from_win32`, and guest RAX uses the zero-extension helper. |
| `runtime/include/win32_window_styles.hpp` | Legacy code writes window styles as local values or literals | Central typed constexpr for `WS_*` and `WS_EX_*`; shared by WindowManager, SAI2 HLE, and GUI/WinTab tests, while SFL-private bits stay in the app. |
| `runtime/src/os/guest_thread.cpp`, `include/guest_sync.hpp`, `guest_fls.hpp` | Thread/LS/synchronization pieces in `kernel32.cpp`, `thread_local current` in `imports.cpp` | Explicit Win64 extensions; no same-named legacy function-by-function equivalent. |
| `runtime/src/os/guest_seh.cpp`, `include/guest_unwind.hpp`, `crash_reporter.cpp` | `GuestLongjmp` in `runtime/cpu.h` is only a loose reference | Win64 EH/SEH and diagnostics are new-side facilities. |
| `runtime/src/input/agdk_stylus_bridge.cpp`, `pointer_hle.hpp`, `wintab_hle.hpp`, `guest_pointer_dispatch.cpp`, `ime_bridge.cpp`, `canvas_gesture.hpp` | Android→input bridge role in `runtime/input.h/.cpp` | Device, pointer, and gesture models are split; `canvas_gesture.hpp` keeps only the generic state machine while the app supplies the gesture policy; legacy `onTouch` is not the new API. |
| `runtime/src/gfx/hybrid_compositor.cpp`, `d3d11_dxvk_proxy.cpp`, `wgl_angle_proxy.cpp` | Presentation/GPU roles in `runtime/gfx.h`, `gfx_gles.cpp`, `d3d9*.cpp` | Target graphics APIs differ; only the “translate and present” role is shared. |
| `runtime/src/dialog/com_file_dialog.cpp`, `saf_lease_table.cpp`, `lpk_patcher.cpp`, `android_jni_bridge.cpp` | No legacy runtime counterpart | SAI2/Android host-specific. |
| x64 regressions under `tests/*` (EH, GUI, WinTab, SAF, D3D11/GL, constraints, performance hash) | Differential/runtime testing ideas in legacy RA3 `tests/` | Names and layers follow new-risk boundaries, not same-name ports. |

## 4. Naming rules

1. **Freeze the inherited side**: do not rewrite `guest::`, `pe::`, `imports::`, `input::`, `gfx::`, or `d3d::` names in `runtime/*.h`, and do not move legacy files into `runtime/src/`. This keeps direct diff, blame, and build verification against upstream RA3-Native.
2. **Use new types and namespaces on the new side**: names under `recomp::`, `recomp::mem::`, `recomp::os::`, `recomp::eh::`, `recomp::gui::`, `recomp::input::`, and `recomp::gfx::` express new contracts. Do not rename `CPUContext`, `Context64`, `GuestVmaManager`, `RecompFn`, or `hle_malloc` into legacy short names merely to look similar.
3. **ABI names must be exact**: Win32/WinTab/PE exports such as `CreateFileW`, `GetMessageW`, `WM_POINTER*`, `GetPointerPenInfo`, and `Wtk*` follow external specifications, independent of internal naming style.
4. **Map concepts through this table**: when a new module inherits an old concept, add a row and label it direct, split, or role-only. When copying an old algorithm instead of rewriting it, cite the old path/function and rationale in source comments.
5. **Do not keep two same-named implementations**: share code only when it is genuinely the same implementation. Otherwise keep distinct names and use this map, so legacy x86 `CPU*`/`uint32_t` Guest addresses are not confused with x64 `CPUContext*`/`uint64_t` VAs.

## 5. Maintenance

When adding, splitting, or renaming x64 runtime modules, update the main tables and reverse index; keep the conceptual mapping if only implementation details change. Check the inherited boundary with:

```powershell
git diff --name-status origin/main..HEAD -- runtime
```

Inherited `runtime/*.cpp`, `runtime/*.h`, and `runtime/third_party/` should not show modifications or deletions. If the upstream legacy runtime truly needs a fix, commit it separately and update the affected rows here.
