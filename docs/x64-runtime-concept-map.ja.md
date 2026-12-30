# RA3-Native 旧 runtime ↔ SAI2 x64 runtime 概念対応表

言語：[简体中文](x64-runtime-concept-map.zh-cn.md) · [English](x64-runtime-concept-map.en.md) · [Русский](x64-runtime-concept-map.ru.md) · **日本語**

本書は名前と責務の**由来を記録する対応表**であり、互換レイヤー API のドキュメントではありません。

## 1. 対象範囲と読み方

- **旧側**：`runtime/*.cpp` と `runtime/*.h` に残る、RA3-Native から継承した x86→ARM64 runtime、およびその `runtime/third_party/`。
- **新側**：`runtime/include/` と `runtime/src/` にある SAI2 x64 リコンパイルと Win32/WinTab HLE、さらに `apps/sai2/` にある SAI2 専用 HLE、profile/LPK アダプター、ウィンドウ方針、入力方針。双方ともトップレベル `CMakeLists.txt` でビルドされます。
- 記録時点：RA3-Native `origin/main` = `420f4bf`、`feature/x64-base` = `fe64cf3`。当時 `git diff --name-status origin/main..HEAD -- runtime` は新 runtime の追加のみで、継承した `runtime/*.cpp` / `runtime/*.h` の変更・削除はありませんでした。
- アーキテクチャ移行の更新：
  - **2026-12-24（`9da4c51`）：** SAI2 専用 Win32/WinTab HLE、ウィンドウ方針、profile/LPK アダプター、入力方針を `apps/sai2/` へ移し、runtime は `runtime/include/application_runtime.hpp` の契約を通じてアプリ層を呼びます。重複していた旧 `sai2_base_abi.hpp` は廃止し、共通の Guest 範囲検証は `recomp_helpers.hpp` に統合しました。
  - **2026-12-29（`ffc471d`）：** C++ 境界と対称に Android Kotlin 側へ `RecompTargetHostAdapter` 境界を導入し、SAI2 専用ホストコード（`Sai2TargetHostAdapter`、`Sai2CertificateManager`、`Sai2StylusSlotOverrideUi`、`StylusSlotOverrideSettings`）を `apps/sai2/android/kotlin/com/recomp/host/sai2/` へ分離しました。継承した旧側は凍結したままです。
- 対応の種類：
  - **概念的対応**：責務は近いが、型・ビット幅・スレッドモデル・呼び出し規約は異なる場合があります。
  - **責務の分割・拡張**：旧側の一つのファイルまたは namespace を、新側で複数モジュールに再構成したもの。
  - **新側のみ**：RA3 旧 runtime に同等機能はなく、同名の旧関数を無理に探すべきではありません。

主表は双方向に読めます。左から右は「RA3 のこの処理は x64 runtime のどこへ移ったか」、右から左は「この新しいモジュールはどの旧概念に対応するか」を示します。第3節には新→旧の早見索引があります。

## 2. 双方向の主表

### 2.1 実行モデル、Guest メモリ、モジュール

| 概念 | RA3-Native 旧 runtime | SAI2 x64 runtime | 対応関係と境界 |
|---|---|---|---|
| Guest アドレス空間とページコミット | `runtime/guest.h`：`namespace guest`、`base`、`init()`、`commit(addr,size)`、`host(addr)` | `runtime/include/guest_vma.hpp`：`recomp::mem::GuestVmaManager`、`virtual_alloc/free/protect/query`、`VmaRegion`、`MemoryBasicInformation64` | **概念的対応／拡張**。旧側は 32bit Guest、約 4 GiB の窓を直接コミット。新側は 64bit で下位39bit 制約の VA を reserve/commit/protect/query します。 |
| Guest メモリアクセス | `runtime/guest.h`：`guest::load<T>(uint32_t)`、`guest::store<T>(uint32_t,T)`、`runtime/cpu.h` の `G8/G16/G32/S8/S16/S32` | `runtime/include/recomp_helpers.hpp`：`recomp::mem_r<T>(uint64_t)`、`mem_w<T>`、`mem_r_probed/mem_w_probed` | **概念的対応**。アドレス幅が32→64bitになり、フォールトプローブ経路も追加。旧マクロ／関数を新テンプレートへ一括改名してはいけません。 |
| リコンパイル済み関数のマシン状態 | `runtime/cpu.h`：`struct CPU`、`struct X128`、`using LiftedFn = void (*)(CPU*)` | `runtime/include/recomp_helpers.hpp`：`struct CPUContext`、`using RecompFn = void (*)(CPUContext*)` | **直接の概念上の後継だがレイアウト非互換**。旧側は32bit GPRと x87/MMX/XMM。新側は Win64 GPR/RIP/RFLAGS/XMM などを明示的に保持。名前の違いは意図的です。 |
| Windows の unwind コンテキスト | `runtime/cpu.h` には unwind 意味論を持たない `GuestLongjmp` のみ | `runtime/include/guest_unwind.hpp`：`Context64`、`ExceptionRecord64`、`RuntimeFunction`、`rtl_virtual_unwind`、`hle_RtlUnwindEx`、`runtime/src/os/guest_seh.cpp` | **主に新側のみ**。旧 `longjmp` は RA3 ゲーム固有の局所規約。新側は Win64 x64 SEH、ハードウェア例外、MSVC C++ EH のコンテキストを実装します。`Context64` は `CPUContext` の別名ではありません。 |
| 間接呼び出し／ジャンプ | `runtime/cpu.h`：`call_target(CPU*,uint32_t)`、`call_target_ic`、`LiftedEntry lifted_table[]`、`ICALL` | `runtime/include/recomp_helpers.hpp`：`recomp::dispatch_indirect(CPUContext*,uint64_t)`、`ModuleManager::resolve_code_va/try_dispatch_hle` | **類似役割／拡張**。旧側は RA3 の静的 lifted table と import stub を探索。新側はリコンパイル PE、HLE 組込みモジュール、エクスポートも横断します。 |
| ホストから Guest へ再入 | 生成 runner が `LiftedFn(CPU*)` で lifted 関数を呼ぶ | `runtime/src/core/abi_thunks.cpp`：`call_guest_from_host`、`current_guest_tid`、`runtime/src/os/guest_thread.cpp` のコールバック経路 | **概念的対応**。新側は Win64 の引数・戻り値を明示的に橋渡しし、現在のスレッドが Guest コードを実行可能か確認します。 |
| PE イメージ表現と読み込み | `runtime/pe_loader.h/.cpp`：`pe::Image`、`pe::Section`、`pe::load(path,img,err)`、`runtime/launch.h`：`rt::launch` | `runtime/include/module_manager.hpp`：`RecompModuleDesc`、`LoadedModule`、`ModKind`、`ModuleManager`、`runtime/include/pe_runner.hpp`：`run_recompiled_pe_exe` | **責務の拡張**。旧側は単一 RA3 runner 用にイメージを準備。新側は HLE 組込み／リコンパイル PE／データ専用モジュールを、エクスポート転送・リソース・リロケーションと共に管理します。 |
| 実行エントリ／ランナー | `runtime/runner.cpp`、`loadtest.cpp`、`launch.cpp`、外部 `LIFTED_DIR` の `lifted_*.cpp` から `ra3run` を生成 | `runtime/src/core/main_cli.cpp`、`recomp_exe_main.cpp`、`pe_runner.cpp` | **類似の役割**。旧側は RA3 単一ターゲット用。新側は単独 CLI、複数モジュールのリコンパイル PE、Android ホストを扱います。 |
| 汎用ホストヒープ割り当て | `runtime/heap.cpp`：`gmalloc`、`gfree`、`grealloc`、`gsize`、`heapInit` | `runtime/include/guest_heap.hpp`：`recomp::mem::init_guest_heap`、`hle_malloc/calloc/realloc/free` | **混同しやすいが直接対応ではない**。旧 `g*` は RA3 Guest ヒープ管理、新 `hle_*` は HLE／新 runtime 用ホスト割り当て。単に「heap」だから同名にするべきではありません。 |

### 2.2 Win32 HLE、スレッド、エラー状態

| 概念 | RA3-Native 旧 runtime | SAI2 x64 runtime | 対応関係と境界 |
|---|---|---|---|
| Win32 インポート登録とディスパッチ | `runtime/imports.h/.cpp`：`namespace imports`、`HostFn=void(*)(CPU*)`、`Entry`、`registerFn`、`registerData`、`bind`、`addDynamic`、`lookup` | `runtime/include/module_manager.hpp`：`register_hle_module`、`register_hle_export`、`lookup_hle_stub_va`、`try_dispatch_hle`、`get_proc_address`、`apps/sai2/sai2_win32_iat_hle.cpp` の `reg(...)` 表と `k32_*`／`u32_*` | **責務の拡張**。旧側は RA3 の IAT／動的 stub バインド寄り。新側は静的 Win32 IAT を保ち、DLL フォワーダーやモジュールも解決します。x64 thunk は `CPU*` 引数を使いません。 |
| Kernel32／OS API HLE | `runtime/kernel32.cpp`、`runtime/misc.cpp`、必要に応じ `dsound.cpp`、`ws2.cpp` | `runtime/include/ntdll_kernel_hle.hpp`、`runtime/src/os/ntdll_kernel_hle.cpp`、`apps/sai2/sai2_win32_iat_hle.cpp` | **責務の分割**。旧側は RA3 が必要なサブセットとゲーム固有処理。新側は汎用 ntdll／カーネルオブジェクト、ファイル、レジストリ、同期と SAI2 専用インポート層を分離。API はファイル名ではなく登録表で対応させます。 |
| TEB、LastError、スレッド識別 | `runtime/cpu.h`：`CPU::fsbase`、`runtime/kernel32.cpp` の `lastErrorAddr()`、`setLastError`、`getLastError` が共有ゲーム TEB を読み書き、`imports.cpp`：`thread_local Entry* current` | `CPUContext::gs_base`、`t_current_ctx`、`current_guest_tid`（`abi_thunks.cpp`／`guest_thread.cpp`）、`ntdll_kernel_hle.cpp` の `t_last_error`、`hle_GetLastError/setLastError` | **同じ役割、異なる機構**。x86 FS/TEB は x64 GS/TEB オフセットへ。LastError はスレッドローカル状態を Guest TEB に同期します。旧 `CPU::fsbase` 名に依存できません。 |
| Guest スレッドと終了コールバック | 旧 runtime はゲームスレッドをホスト上で直接実行し、詳細は `kernel32.cpp` などに分散。独立した x64 風スレッド抽象はなし | `runtime/src/os/guest_thread.cpp`：`call_guest_from_host`、`current_guest_tid`、`FlsManager::run_thread_exit_callbacks`、`runtime/include/guest_fls.hpp`、`guest_sync.hpp` | **新側での再構成／拡張**。旧側の類似物は TEB と kernel32 スレッド API。新側はホストスレッドと Guest TID を明確に分け、FLS コールバック意味論も実装します。 |
| クリティカルセクション／SRW ロック | 旧側は `runtime/kernel32.cpp` のインライン／ゲーム専用実装。独立した同名型なし | `runtime/include/guest_sync.hpp`：`RtlCriticalSection64`、`SrwLock64`、`hle_enter/leave_critical_section`、`hle_acquire/release_srw_lock_*`、実装は `guest_thread.cpp` | **概念的対応／新側の WOW 意味論拡張**。名前の違いは妥当。新 futex／SRW 実装を旧簡略クリティカルセクションに置き換えないでください。 |
| 例外とクラッシュ診断 | 独立 SEH サブシステムなし。`runtime/cpu.h` の `GuestLongjmp` のみ。診断は主に `rt::log`／trace | `runtime/src/os/guest_seh.cpp`、`crash_reporter.cpp`、`runtime/include/crash_reporter.hpp`、`tests/eh_tests.cpp` の障害注入 | **新側のみ**。新側は Win64 unwind、C++ EH、ハードウェア障害、デュアルスタック報告を扱います。`GuestLongjmp` は代替インターフェースではありません。 |

### 2.3 入力、ウィンドウ、GDI、グラフィックス

| 概念 | RA3-Native 旧 runtime | SAI2 x64 runtime | 対応関係と境界 |
|---|---|---|---|
| Android 入力から Guest 入力へ | `runtime/input.h/.cpp`：`namespace input`、`onTouch`、`onMouse`、`onKey`、`onChar`、`setViewProj`、`dragTick`、`keyEvent`、RA3 HUD／ミニマップのジェスチャ状態 | `runtime/src/input/agdk_stylus_bridge.cpp`、`runtime/include/wintab_hle.hpp`、`guest_pointer_dispatch.cpp`／`.hpp`、`pointer_hle.hpp`、`canvas_gesture.hpp`（汎用ジェスチャ状態機械と `CanvasGesturePolicy` 契約） | **役割は類似、実装は分化**。旧側は Android 入力を RA3 のゲーム操作や少数の Win32 メッセージへ直接変換。新側は pen/finger/mouse を正規化し、WinTab、Windows Ink `WM_POINTER`、レガシー mouse、キャンバスジェスチャへ分岐（SAI2 のキャンバス判定と操作方針は `apps/sai2/sai2_canvas_gesture.cpp` に分離）。旧 `onTouch` は新 HLE の入口の代替ではありません。 |
| IME／テキスト入力・物理キーボード | 旧 `runtime/input.cpp` の `onChar` と小規模なメッセージ模擬。完全な IMM32 ブリッジなし | `runtime/include/ime_bridge.hpp`、`runtime/src/input/ime_bridge.cpp`、`RecompGameActivity.kt` と `Win32VirtualKey.kt` の Pre-IME 経路 | **新側のみ／拡張**。ウィンドウ単位の IMM32 分離、物理キーボードショートカットの Pre-IME 通過、キュー同期 `GetKeyState`/`GetKeyboardState`、`TranslateMessage` を実装。旧 `onChar` を IME API として扱わないでください。 |
| Win32 カーソルとキャンバスカーソル重畳 | 旧側に独立したカーソルリソースデコーダや `WM_SETCURSOR` 経路はなし | `runtime/include/cursor_manager.hpp`、`runtime/src/gui/cursor_manager.cpp`（`recomp::gui::CursorManager`）、`user32_wm.cpp` のホバー統合 `WM_SETCURSOR (0x0020)`、`RecompGameActivity.kt` の `PointerIcon.TYPE_NULL`＋GPU ハードウェアレイヤー重畳 JNI 連携 | **新側のみ**。PE の多 DPI `RT_GROUP_CURSOR`/`RT_CURSOR` を 1bpp XOR 縁取り付きでデコードし、ロックフリー経路でアプリ側の非表示述語を動的評価します（`apps/sai2` はブラシ円カーソルを非表示にし、外付け USB ペンタブ向けに `TYPE_CUSTOM` 接地時フラッシュなしで選択／文字／ツールカーソルを表示）。 |
| ウィンドウツリー、メッセージキュー、ボタン／キー状態 | 旧 `runtime/misc.cpp`、`input.cpp` で RA3 が必要なハンドル／メッセージだけを模擬。`GetMessageA/PeekMessageA` がゲームループに直接対応 | `runtime/include/user32_queue.hpp`、`runtime/src/gui/user32_wm.cpp`：`WindowManager`、`WinMsg64`、`ThreadMessageQueue`、`VisibleWindowSnap`、`def_window_proc_w`、capture/focus/atomic 状態は `guest_thread.cpp`、`ime_bridge.cpp` と連携 | **責務の置換／拡張**。旧側に完全な WindowManager の対応物はなく、新側は SAI2/SFL が実際に依存する Win32 ウィンドウモデルです。 |
| GDI／フォント／オフスクリーンラスタライズ | 独立した GDI/FreeType/HarfBuzz HLE はなく、主に `gfx`／Direct3D 経路 | `runtime/include/gdi_cpu.hpp`、`runtime/src/gui/gdi_skia.cpp`、`font_registry.hpp`、`font_harfbuzz.cpp`、`runtime/src/dialog/com_file_dialog.cpp` など | **新側のみ**。`third_party/freetype` と `third_party/harfbuzz` が共通の字形計測とアンチエイリアス字形ビットマップを提供し、トップレベル `third_party/skia` は任意の CPU ラスタ依存です。旧 `runtime/third_party/etcpak/vma` は関係ありません。 |
| 最終表示／合成の入口 | `runtime/gfx.h`：`namespace gfx` の `setWindow`、`acquire/release`、`beginFrame/swap`、`drawOverlayAndPresent`、`runtime/gfx_gles.cpp` | `runtime/include/hybrid_compositor.hpp`、`runtime/src/gfx/hybrid_compositor.cpp`、`runtime/src/core/android_jni_bridge.cpp` の present／JNI 呼び出し | **類似の役割**。旧側は RA3 の egl/vulkan ウィンドウとフレーム表示を管理。新側は GDI+3D 混在サーフェス、Android Surface 表示、入力／描画スレッド調整を担当。インターフェースとスレッド規約は異なります。 |
| Direct3D／GPU API 変換 | `runtime/d3d9.h`、`runtime/d3d9*.cpp`、`d3d9_fx*`、`d3d9_sh*`、`d3d9_ui*`：RA3 の D3D9 オブジェクト層、例 `d3d::Obj`、`d3d::makeSurface` | `runtime/include/d3d11_dxvk_proxy.hpp`、`runtime/src/gfx/d3d11_dxvk_proxy.cpp`、`wgl_angle_proxy.hpp`、`src/gfx/wgl_angle_proxy.cpp` | **役割の一部が対応、移植関係ではない**。旧側は RA3 の D3D9/D3DX9 向け。新プロキシは D3D11/DXGI→DXVK/Vulkan と WGL→ANGLE/GLES で、SAI2 のオプション GPU 経路を担当。旧 `d3d::` 記号を新プロキシ名へ移さないでください。 |
| ファイル／ダイアログ／SAF と Shell 操作 | 主に `kernel32.cpp` の列挙・読み書き。SAF リースや Shell 改名／削除モデルなし | `runtime/src/dialog/com_file_dialog.cpp`、`saf_lease_table.cpp`、`include/saf_lease_table.hpp`、`ntdll_kernel_hle.cpp` の GuestHandleTable、`apps/sai2/sai2_win32_iat_hle.cpp` の `IShellFolder::SetNameOf`／`SHFileOperationW`（ネイティブ削除確認） | **部分的に重複、全体は拡張**。基本ファイルハンドルの役割は近いが、SAF/COM ダイアログや Android 側の削除確認は Android ホスト固有の新概念です。 |

### 2.4 SAI2 アプリ層とランタイムの境界

| 概念 | RA3-Native 旧 runtime | SAI2 x64 runtime | 対応関係と境界 |
|---|---|---|---|
| アプリケーション適応とプラットフォームサービス境界（C++・Kotlin） | 旧側には独立したアプリ層がなく、RA3 固有処理は旧 runtime や Activity に直接あります | C++：`runtime/include/application_runtime.hpp` ↔ `apps/sai2/application_runtime.cpp`、Kotlin：`android/app/src/main/kotlin/com/recomp/host/RecompTargetHostAdapter.kt` ↔ `apps/sai2/android/kotlin/com/recomp/host/sai2/Sai2TargetHostAdapter.kt` | **新側のみ**。共通 C++/Kotlin 呼び出し元は狭い契約だけに依存し、SAI2 固有パスを `runtime/` や `android/app/src/main/kotlin/com/recomp/host/` に戻してはいけません。 |
| SAI2 専用 HLE、SFL／カーソル／ジェスチャ方針、PE profile、Kotlin アダプタ | 旧側に対応する SAI2/SFL 層はありません | `apps/sai2/sai2_win32_iat_hle.{cpp,hpp}`、`sai2_sfl_layout.hpp`、`sai2_owned_window_policy.hpp`、`sai2_canvas_gesture.cpp`、`overrides.cpp`、`application_runtime.cpp`、`profiles/*.json`、`android/kotlin/com/recomp/host/sai2/*.kt` | **対象アプリ層**。Win32 IAT 登録、SFL 仮想スタイル／メニュー／全画面／ツール種別レイアウト、キャンバスジェスチャ方針、Android ホストアダプタは app 側に置き、JSON は PE 指紋で fail-closed 検証します。 |
| 共通 Win32 ABI 定数語彙 | 旧側の各モジュールは `0x8007xxxx` や style／VK／Shell 定数を直接記述 | `runtime/include/win32_status.hpp`、`win32_window_styles.hpp`、`win32_input_constants.hpp`、`win32_shell_constants.hpp` | **共有 ABI 定数**。signed `HRESULT`、typed `WS_*`/`WS_EX_*`、`VK_*`／入力フラグ、`SFGAO_*`/`FO_*`/`FOF_*` を一元化し、SFL 固有ビットは `apps/sai2/` に留めます。 |

### 2.5 サードパーティ依存の境界

| 依存の位置 | 旧 runtime の対応 | 新 runtime の対応 | 結論 |
|---|---|---|---|
| `runtime/third_party/etcpak` | RA3 x86 runtime の DXT→ETC2 変換依存 | 新しい x64 呼び出し元なし。継承した旧 runtime に属する | RA3-Native とのツリー一致のため変更せず保持。 |
| `runtime/third_party/vma` | 旧 gfx/Vulkan 依存 | SAI2 x64 の対応依存なし | runtime 依存という理由だけで移動・削除しない。 |
| トップレベル `third_party/freetype`、`harfbuzz`、`mimalloc`、`skia`、`gfx` | 旧 runtime に対応なし | トップレベル SAI2 x64 CMake の依存（字形整形、下位39bit ヒープ、GDI/CPU ラスタ、GPU プロキシ）。FreeType/HarfBuzz はリリースタグに固定 | 新側のみ。トップレベルに置き、継承した `runtime/third_party` には入れない。 |

## 3. 新→旧の早見索引

| SAI2 x64 の新ファイル／モジュール | 継承した RA3 の対応物／参考 | 注記 |
|---|---|---|
| `runtime/include/recomp_helpers.hpp`、`src/core/abi_thunks.cpp` | `runtime/cpu.h`、旧 runner の lifted 呼び出し | マシン状態は `CPUContext`。旧 `ICALL` の構造的代替はありません。 |
| `runtime/include/guest_vma.hpp` | `runtime/guest.h/.cpp` の `namespace guest` | メモリ管理の直接の概念上の後継。 |
| `runtime/include/guest_heap.hpp`、`src/mem/guest_heap.cpp` | `runtime/heap.cpp` とは役割が近いだけ | `gmalloc` の直接の後継では**ない**。名前を無理に合わせない。 |
| `runtime/include/module_manager.hpp`、`src/core/module_manager.cpp` | `pe_loader.*`、`imports.*`、`launch.*` を合わせた役割 | 読み込み、エクスポート、HLE 組込みモジュールを統合。 |
| `runtime/include/pe_runner.hpp`、`src/core/pe_runner.cpp` | `runtime/pe_loader.*`、`runner.cpp`／`loadtest.cpp` | 新側のリコンパイル入口実行器。 |
| `runtime/include/user32_queue.hpp`、`src/gui/user32_wm.cpp` | `runtime/misc.cpp`／`input.cpp` のウィンドウメッセージ模擬片 | 旧側に完全な対応物なし。本物のウィンドウ／キュー／AWM HLE（`WM_SETCURSOR`、`WM_WINDOWPOSCHANGING` を含む）。 |
| `runtime/include/cursor_manager.hpp`、`src/gui/cursor_manager.cpp` | 旧 runtime に対応物なし | 汎用 PE `RT_GROUP_CURSOR`/`RT_CURSOR` 多 DPI デコーダ、1bpp XOR 縁取り出力、Android `PointerIcon.TYPE_NULL`＋GPU オーバーレイ向けロックフリー状態／ビットマップブリッジ。 |
| `runtime/include/gdi_cpu.hpp`、`src/gui/gdi_skia.cpp`、`font_registry.hpp`、`font_harfbuzz.cpp` | 独立した旧 GDI／フォント HLE なし。`runtime/gfx*` の表示役割だけ類似 | 新側のみ。旧シンボルの別名を作らない。 |
| `runtime/include/ntdll_kernel_hle.hpp`、`src/os/ntdll_kernel_hle.cpp` | `runtime/kernel32.cpp`、`misc.cpp`、`ws2.cpp` などの OS シム | 汎用 Win32/ntdll オブジェクトと HLE 層へ再構成。 |
| `apps/sai2/sai2_win32_iat_hle.cpp` | `runtime/imports.cpp` のバインド／ディスパッチ思想。具体的 API の RA3 対応物なし | SAI2 専用。`k32_*`／`u32_*` は意図した層分け。 |
| `runtime/include/application_runtime.hpp`、`apps/sai2/application_runtime.cpp`、`sai2_sfl_layout.hpp`、`sai2_canvas_gesture.cpp`、`overrides.cpp`、`profiles/*.json`、Kotlin `RecompTargetHostAdapter.kt` ↔ `apps/sai2/android/kotlin/com/recomp/host/sai2/*.kt` | 旧側には独立したアプリ層も PE フィンガープリント profile もありません | SAI2 専用 HLE、SFL／カーソル／ウィンドウ／ジェスチャ方針、profile/LPK、Android Kotlin ホストアダプタを共通 C++/Kotlin 境界から注入し、`runtime/` や `android/app/src/main/kotlin/com/recomp/host/` は SAI2 内部に依存しません。 |
| `runtime/include/win32_status.hpp`、`win32_window_styles.hpp`、`win32_input_constants.hpp`、`win32_shell_constants.hpp` | 旧側のモジュール内局所定数または直接リテラル | 共通 Win32 ABI 定数（signed HRESULT、`WS_*`/`WS_EX_*`、`VK_*`、`SFGAO_*`/`SHFileOperationW` フラグ）。SFL 固有ビットは `apps/sai2/` に残します。 |
| `runtime/src/os/guest_thread.cpp`、`include/guest_sync.hpp`、`guest_fls.hpp` | `kernel32.cpp` のスレッド／LS／同期、`imports.cpp` の `thread_local current` | 明示的な Win64 拡張。関数単位の同名旧 API はありません。 |
| `runtime/src/os/guest_seh.cpp`、`include/guest_unwind.hpp`、`crash_reporter.cpp` | `runtime/cpu.h` の `GuestLongjmp` は遠い参考のみ | Win64 EH/SEH と診断は新側の機能。 |
| `runtime/src/input/agdk_stylus_bridge.cpp`、`pointer_hle.hpp`、`wintab_hle.hpp`、`guest_pointer_dispatch.cpp`、`ime_bridge.cpp`、`canvas_gesture.hpp` | `runtime/input.h/.cpp` の Android→入力ブリッジ役割 | デバイス、ポインタ、ジェスチャのモデルを分割。`canvas_gesture.hpp` は汎用状態機械のみを持ち、アプリ固有方針は app 層から供給。旧 `onTouch` は新 API ではない。 |
| `runtime/src/gfx/hybrid_compositor.cpp`、`d3d11_dxvk_proxy.cpp`、`wgl_angle_proxy.cpp` | `runtime/gfx.h`、`gfx_gles.cpp`、`d3d9*.cpp` の表示／GPU 役割 | 対象グラフィックス API は異なり、「変換して表示」の役割だけが共通。 |
| `runtime/src/dialog/com_file_dialog.cpp`、`saf_lease_table.cpp`、`lpk_patcher.cpp`、`android_jni_bridge.cpp` | 旧 runtime に対応物なし | SAI2/Android ホスト固有。 |
| `tests/*` の x64 回帰（EH、GUI、WinTab、SAF、D3D11/GL、制約、性能ハッシュ） | 旧 RA3 の `tests/` における差分／実行テストの考え方 | 名前と層は新リスクに合わせて再構成。同名移植ではありません。 |

## 4. 命名規則

1. **継承側を凍結する**：`runtime/*.h` の `guest::`、`pe::`、`imports::`、`input::`、`gfx::`、`d3d::` 名を書き換えず、旧ファイルを `runtime/src/` へ移さない。上流 RA3-Native との直接 diff、blame、ビルド検証を保つためです。
2. **新側は新しい型と namespace を使う**：`recomp::`、`recomp::mem::`、`recomp::os::`、`recomp::eh::`、`recomp::gui::`、`recomp::input::`、`recomp::gfx::` は新しい契約を表します。見た目を似せるためだけに `CPUContext`、`Context64`、`GuestVmaManager`、`RecompFn`、`hle_malloc` を旧短名へ改名しないでください。
3. **ABI 名は厳密に**：`CreateFileW`、`GetMessageW`、`WM_POINTER*`、`GetPointerPenInfo`、`Wtk*` などの Win32/WinTab/PE エクスポートは外部仕様に従い、内部の命名様式とは独立です。
4. **概念は本表で対応付ける**：新モジュールが旧概念を引き継ぐ場合、行を追加し、直接対応・分割・役割のみのいずれかを記します。旧アルゴリズムを書き直さずコピーした場合は、旧パス／関数と理由をソースコメントに残します。
5. **同名実装を二重管理しない**：本当に同じ実装の場合だけ共通化し、それ以外は別名と本対応表を維持します。旧 x86 の `CPU*`／`uint32_t` Guest アドレスと、新 x64 の `CPUContext*`／`uint64_t` VA を混同しないためです。

## 5. メンテナンス

x64 runtime のモジュールを追加・分割・改名したら、主表と逆索引を更新します。実装詳細だけの変更なら概念対応はそのままです。継承境界の確認：

```powershell
git diff --name-status origin/main..HEAD -- runtime
```

継承した `runtime/*.cpp`、`runtime/*.h`、`runtime/third_party/` に変更・削除が現れないようにします。上流の旧 runtime を実際に修正する必要がある場合は別コミットにし、本書の該当行も更新してください。
