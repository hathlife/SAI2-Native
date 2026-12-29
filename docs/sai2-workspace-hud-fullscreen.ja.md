# SAI2 ワークスペース上部バー統合・角丸セーフエリア・ネイティブ全画面モード設計

言語：[English](sai2-workspace-hud-fullscreen.en.md) · [简体中文](sai2-workspace-hud-fullscreen.zh-cn.md) · **日本語** · [Русский](sai2-workspace-hud-fullscreen.ru.md)

本文書は、SAI2-Native の Android 向けワークスペース構成（ホストシェル項目の SAI2 SFL **「その他」** メニュー統合、Android API 29–36 のディスプレイカットアウト／角丸セーフエリア対応、SAI2 ネイティブの **「ウィンドウ → 全画面モード (`0 / 1 / 2`)」** 向け Win32/SFL HLE 対応、および正常終了／異常復旧契約）を説明します。

## 1. 設計概要

タブレットやスマートフォン上でホスト操作（IME、スタイラス設定、言語切替、診断、証明書導入）と角丸画面での視認性を損なわずに作業領域を最大化するため、以下の統合アーキテクチャを採用しています。

1. **デュアルモードのホスト UI（SFL「その他」メニュー統合 + Kotlin 上下バーフォールバック）：** SHA-256 検証済み SAI2 profile が `sfl_other_menu_id` を定義している場合、Android Kotlin の上部ツールバーと下部ステータス行を非表示にし、SAI2 自身の **その他** メニューから全ホスト機能へアクセスできます。未対応ビルド・端末識別未初期化・異常終了時は自動的に Kotlin 上下バーへ fail closed します。
2. **四隅の角丸・カットアウト対応セーフエリア（`DisplaySafeAreaPolicy`）：** API 29+ のカットアウトと API 31+ のハードウェア角丸半径に対し、`ceil(R × 0.42)` の余白でサーフェスを保護し、すべてのウィンドウ状態で四隅の UI が欠けないようにします。
3. **SAI2 ネイティブ `ウィンドウ → 全画面モード`（`0 → 1 → 2 → 0`）の完全対応：** 第 1 段階では不要な Win32 タイトルバーと右上 `[×]` を隠しつつ SFL メニューバー（`ファイル ... その他`）を上端に残します。第 2 段階ではメニューバーも非表示にして最大キャンバス領域を確保し、遷移時にローカライズ済み終了ヒント Toast を表示するとともに、タッチ端末向けに Android 戻るキーからの脱出ダイアログ（**「全画面モードを終了」**／**「トップバーを表示」**）を備えます。
4. **ランチャーへのクリーン終了と異常時復旧：** 統合モードで `ファイル → 終了` または右上 `[×]` から正常終了すると SAF リースをフラッシュして Android ランチャーへ cleanly に戻ります。異常終了時は自動的に Kotlin バーを再表示します。

## 2. SFL「その他」メニュー統合とランタイム境界

### 2.1 Profile ゲートと Fail-Closed 保証

メニュー統合は PE 指紋一致済みのビルドのみで有効化し、未知ビルドでメニュー ID を推測しません。

- `apps/sai2/profiles/` 内の検証済み profile（`TimeDateStamp`、`SizeOfImage`、SHA-256 で照合）が `sfl_other_menu_id` と読み取り専用の `SYSTEMAX-WININFO` 全画面観測フィールド（`sfl_wininfo_flags_offset=0xdc`、`sfl_wininfo_fullscreen_flag_mask=0x02`、`sfl_wininfo_fullscreen_offset=0xe2`）を宣言します：
  - Alpha **2026-12-06**（`apps/sai2/profiles/sai2_6b1540f5.json`）：`0x200a8`
  - Alpha **2026-12-21**（`apps/sai2/profiles/sai2_6b28887b.json`）：`0x200aa`
- `apps/sai2/overrides.cpp` は `0x20000..=0x27FFF` の範囲検証を行い、profile ログに `sfl=matched+fs menu=matched(0x...)` を出力します。
- 未一致または不正な profile では `recomp::apps::is_application_host_menu_supported()` が `false` となり、**「バーを隠す」** ボタンを抑止して Kotlin 上下バーを維持します。

### 2.2 汎用ランタイム境界と SAI2 SFL アダプタ

- **汎用境界（`runtime/include/application_runtime.hpp`）：** ターゲット非依存の型・関数（`HostMenuEntry`、`HostMenuActionCallback`、`is_application_host_menu_supported`、`configure_application_host_menu`、`set_application_host_menu_action_callback`、`notify_application_desktop_metrics_changed`、`is_application_fullscreen_chrome_hidden`、`get_application_fullscreen_chrome_hidden_enter_generation`）のみを定義し、`runtime/` 側へ SFL／SAI2 固有知識を漏らしません。Android Kotlin 側でも対称な `RecompTargetHostAdapter` 境界により `android/app/src/main/kotlin/com/recomp/host/` をターゲット中立に保ち、SAI2 固有のメニュー／証明書／スロット UI は `apps/sai2/android/kotlin/com/recomp/host/sai2/`（`Sai2TargetHostAdapter`）へ分離しています。
- **SAI2 専用 SFL アダプタ（`apps/sai2/sai2_sfl_layout.hpp`、`apps/sai2/sai2_win32_iat_hle.cpp`）：**
  - ホスト専用コマンド帯域（`0x28100..=0x281EF`：アクション、`0x281F0..=0x281FD`：第 2 階層サブメニュー、`0x281FE`：区切り線）を確保し、SAI2 組込 ID（`0x20000..0x20FFF`）や `sai2-plugin-framework`（`0x28000..0x280FF`、`0x29001`）と衝突しない設計です。
  - SFL の `SetMenuInfo(MIM_MENUDATA)` タグで **その他** ポップアップ `HMENU` を特定し、`WM_INITMENUPOPUP (0x0117)` で冪等に再構築します（`call_guest_from_host` が `t_current_ctx` を共有して揮発レジスタ `R8/R9` が上書きされ得るため、`send_message` 呼び出し前に `wParam` を退避します）。
  - ラベル内の `&` を `&&` にエスケープし、チェック項目には SFL ネイティブ暗色チェックボックスのセンチネル（`hbmpItem = 3` + `MFS_CHECKED`）を付与します。`GetMenuItemCount` を跨いでサブメニューハンドルを安定保持し、`DestroyMenu` で解放します。
  - `u32_PostMessageW` / `u32_SendMessageW` で 32 ビット `WM_COMMAND (0x0111)` `wParam`（`0x28100..=0x281EF`）を捕捉し、JNI `RecompNativeBridge.onHostMenuAction` 経由で Android UI スレッドへ非同期通知します。

### 2.3 統合されるホストメニュー項目

| 項目 | サブメニュー | 動作 |
|---|---|---|
| ソフトキーボード切替 | — | Android IME の表示／非表示 |
| ペンボタンの割り当て | — | サイドボタン／消しゴム側／予備ツールスロット設定ダイアログ |
| 言語 ▸ | `English`、`日本語`、`简体中文`、`繁體中文` | 現在言語にチェック表示；切替時はクリーンプロセス再起動 |
| ランタイム診断 | — | ライブ診断レポートダイアログを表示 |
| 証明書を追加／変更 | — | SAF 経由で `.slc` 証明書を選択・配置 |
| SAI2再起動 | — | SAF リースをフラッシュして新プロセスで再起動 |
| *(区切り線)* | — | シェル表示切替との境界 |
| トップバーを表示 | — | チェック項目；Kotlin 上下バーレイアウトへ戻す |

## 3. 角丸・ディスプレイカットアウト安全領域

### 3.1 API 29–36 互換ポリシー（`DisplaySafeAreaPolicy.kt`）

- **Edge-to-Edge 取得の確実化：** API 30+ で常に `window.setDecorFitsSystemWindows(false)` を呼び出し（`targetSdk = 34` を Android 15/16 で動かす場合も物理インセットを取得するため）、`window.decorView` でインセットを監視します。
- **複数インセット源の統合：**
  - **API 29–30：** `WindowInsets.displayCutout` と `Display.cutout` の最大値を採用。
  - **API 31–36：** さらに四隅の `WindowInsets.getRoundedCorner(...)` と `Display.getRoundedCorner(...)` の半径を統合。
- **余白計算：** 半径 `R` に対して `roundedCornerChordInset(R) = ceil(R × 0.42)` を適用します。真円の 45° 接点 `(1 - √2/2) × R ≈ 0.293 R` を上回るため、連続曲率（スクワークル）角丸タブレットでも四隅の操作要素が欠けません。
- **パディング配分：**
  - **Kotlin 上下バー表示時：** 上下バーが角丸余白を吸収し、`surfaceTop = 0`・`surfaceBottom = 0`、`surfaceLeft/Right` はカットアウト分のみ適用して左右の無駄を省きます。
  - **統合モード（Kotlin バー非表示時）：** `surfaceContainer` の四辺に `max(cutout, ceil(R × 0.42))` を適用します。参照タブレット `3392×2400`（`R = 78 px`）では四辺 `33 px` となり、有効領域 `3326×2334`（従来の二重バー `2216 px` 比で高さ `+118 px`）を確保しつつ四隅の UI を完全に保護します。

### 3.2 動的リサイズと座標整合の不変条件

Kotlin バー切替時は SAI2 を再起動せずに `SurfaceView` サイズが変わります。画面欠けやペン座標ズレを防ぐため、3 つの不変条件を保持しています。

1. **BLAST バッファ幾何追跡（`runtime/src/core/android_jni_bridge.cpp`）：** Android 16 の BLAST `SurfaceView` では `ANativeWindow_getWidth/Height` が新しいビュー寸法を返してもバッファ寸法が前回の `ANativeWindow_setBuffersGeometry` に固定されたままになることがあります。`nativePresentToSurface` は直近適用済みの `(ANativeWindow*, width, height)` を追跡して確実に再設定し、引き伸ばしや下部クリップを防ぎます。
2. **Guest UI スレッド安全点でのリサイズ（`apps/sai2/sai2_win32_iat_hle.cpp`）：** `nativeResizeCanvas` は保留フラグを立てて `WM_NULL` で起床するだけとし、`u32_GetMessageW` / `u32_PeekMessageW` 内の Guest スレッド上で `apply_pending_primary_desktop_resize()` を実行します。
3. **WinTab コンテキストの動的再スケール（`runtime/include/wintab_hle.hpp`）：** `WinTabManager::set_logical_desktop(w, h)` が既存のオープン済み `WinTabContext::lc`（`lcInExtX/Y`、符号保持 `lcOutExtX/Y`、`lcSysExtX/Y`）を即時更新し、ホバー／接地座標の 1:1 整合を維持します。

## 4. ネイティブ `ウィンドウ → 全画面モード` 対応（`mode 0 / 1 / 2`）

### 4.1 SAI2 の 3 段階全画面ステートマシン

SAI2 の **ウィンドウ → 全画面モード**（`0x201aa`、既定ショートカット `F11`）は `SYSTEMAX-WININFO+0xe2` を `0 → 1 → 2 → 0` で循環させ、次回起動時にも設定を復元します。

| モード (`WININFO+0xe2`) | タイトルバー & `[×]` | SFL メニューバー (`ファイル ... その他`) | 動作・用途 |
|---|---|---|---|
| `0`（通常最大化） | 表示 | 表示 | 左右の不可視リサイズ枠（`-frame_x`）を持つ通常最大化；四隅はセーフエリア内に収まる |
| `1`（全画面 第 1 段階） | **非表示** | **表示（上端へ移動）** | 約 `40 px` のタイトルバー高さを回収しつつ **その他** メニューを直接操作可能；厳密なモニター矩形 `(0, 0, W, H)` |
| `2`（全画面 第 2 段階） | **非表示** | **非表示** | 最大キャンバス領域（`client_rect.top == 0`）；パネルは「全ての操作パネルを表示」に連動；戻るキーまたは `F11` で復帰 |

### 4.2 全画面切替を成立させる 4 つの Win32/SFL HLE 修正

1. **`SYSTEMAX-WININFO+0xc0` の `WS_MAXIMIZE` 保持（`apps/sai2/sai2_win32_iat_hle.cpp`）：** `sfl_sync_primary_caption_controls()` は最小化／最大化ボタンを制御する `WS_MINIMIZEBOX | WS_MAXIMIZEBOX` のみを除去し、`WS_MAXIMIZE` は維持します。これにより `SflSetFullScreenMode` が `was_maximized` を正しく記録し、空振りする `ShowWindow(SW_SHOWMAXIMIZED)` ではなく `SetWindowPos(..., 0x3f)` 経路を通ります。
2. **`WM_WINDOWPOSCHANGING (0x0046)` の配送（`runtime/src/gui/user32_wm.cpp`）：** `WindowManager::set_window_pos` がジオメトリ適用前に `WM_WINDOWPOSCHANGING` を送信し、SFL が書き換えた矩形（全画面時の `(0, 0, W, H)` 等）を尊重します。
3. **`SWP_FRAMECHANGED` でのクライアント領域変化に対する `WM_SIZE`／`WM_MOVE` 発火（`runtime/src/gui/user32_wm.cpp`）：** 外枠寸法が変わらない切替（`mode 1 → mode 2`）でも `WM_NCCALCSIZE` 後に `client_rect` が変化していれば `WM_WINDOWPOSCHANGED` の `SWP_NOSIZE` / `SWP_NOMOVE` を解除し、`DefWindowProcW` から `WM_SIZE` を届けて子パネルを再配置します。
4. **起動時復元全画面の原点補正（`runtime/src/gui/user32_wm.cpp`）：** `move_window` で最大化トップレベルウィンドウが `WM_NCCALCSIZE` 後に枠なし（`client_rect.left == 0`）を返し `x < 0` の場合、`(0, 0, desk_w, desk_h)` へ整列します。

### 4.3 第 2 段階（`mode 2`）向け終了ヒント Toast とタッチ脱出経路

第 2 段階では SFL メニューバーも非表示になるため、物理 `F11` キーのないタブレットでも迷わず戻れる通知と脱出経路を設けています。

- `RecompNativeBridge.nativeIsPrimaryMenuBarHidden()` は profile 検証済みの読み取り専用 `SYSTEMAX-WININFO` フィールド（`+0xdc` の全画面対応フラグと `+0xe2` の下位ニブル段階；lifter hook 不要）を優先参照し、未検証ビルドでは純粋な Win32 幾何（非空の主ウィンドウで `client_rect.left == 0 && client_rect.top == 0`）へ fail closed フォールバックします。
- `RecompNativeBridge.nativeGetFullscreenStage2EnterGeneration()` はロックフリーの立ち上がりエッジ世代カウンタ（実行中の `1 → 2` 切替、クラシックテーマ、`SC_RESTORE` 復帰、コールドスタート時の永続 `mode 2` を網羅）を公開し、遷移ごとに `RecompGameActivity` が 4 言語対応の終了ヒント Toast（`recomp_toast_fullscreen_mode2_hint`：`en`／`ja`／`zh-rCN`／`zh-rTW`）を表示します。
- Kotlin 上部バー非表示中 **または** `nativeIsPrimaryMenuBarHidden()` が真の状態で Android の **戻る** を押すと復旧ダイアログが開き、**「全画面モードを終了」**（`VK_F11` 送信）と **「トップバーを表示」** を選択できます。
- 物理キーボードからも `KEYCODE_F11 → VK_F11 (0x7A)` を転送します。

## 5. 終了ライフサイクルと復旧契約

`HostChromeSettings.kt`（および `Sai2TargetHostAdapter.kt`）の状態表で一貫管理しています。

- **統合モード + 正常終了（`ファイル → 終了` または `[×]`、状態 `2`、言語再起動中でない）：** SAF リースをフラッシュし `finishAndRemoveTask()` とプロセス終了で Android ランチャーへ戻ります（単発前提のリコンパイル済み PE `.data/.bss` の再利用を防止）。
- **Kotlin 二重バー + 正常終了：** ホスト Activity に留まり、**「SAI2起動」** ボタンから新プロセスで再起動できます。
- **異常終了／クラッシュ（状態 `3`）、端末識別未準備、未対応 profile：** Kotlin 上下バーを自動表示し、**「SAI2再起動」** と **「診断」** へのアクセスを確保します。

## 6. 比較検討した代替案と選定理由

実機評価では次の 2 案も比較しました。

- **左右のみ角丸半径 `R` の黒帯・上下端密着（`mode 1` 固定）：** `3392×2400 (R = 78)` で `3236×2400` となり面積維持率（`95.4%`）は四辺 `33 px` 案と変わらず左右黒帯が目立つ上、上下端が Android システムジェスチャー帯域と直接干渉し、SAI2 の全画面設定永続化も上書きしてしまいます。
- **`mode 0` 固定 + 角丸回避無効 + `WS_SYSMENU` 除去による右上 `[×]` 非表示：** 参照タブレットでは `3392×2400` 全面表示しつつ `mode 0` タイトルバーで左上角丸を緩衝できますが、`~40 px` のタイトルバーが操作不能な装飾帯になるため実効キャンバス高は本案の `mode 1` とほぼ同等であり、上下端のシステムジェスチャー誤爆や大角丸端末への汎化性、ネイティブ `mode 1 / 2` の柔軟性で劣ります。

そのため、四隅 `DisplaySafeAreaPolicy` 保護とネイティブ `ウィンドウ → 全画面モード`（`0 / 1 / 2`）および SFL「その他」メニュー統合を組み合わせた現行構成を標準として保持します。

## 7. 検証・自動テスト範囲

- **C++ ランタイム／HLE テスト（`tests/gui_p2a_tests.cpp`）：** `test_sfl_host_menu_injection_and_desktop_resize`（`WM_INITMENUPOPUP` 統合、`R8/R9` 破壊回帰、`&` エスケープ、第 2 階層サブメニュー安定性、`WM_COMMAND` 捕捉、WinTab 動的リサイズ）、`test_fullscreen_windowposchanging_and_framechanged`（`WM_WINDOWPOSCHANGING`、`mode 0 → 1 → 2 → 0`、`SWP_FRAMECHANGED` 時の `WM_SIZE`、`WS_MAXIMIZE` 保持）、および `test_fullscreen_stage2_enter_generation_and_profile_fallback`（`[FULLSCREEN-STAGE2-HINT]`：読み取り専用 `WININFO+0xdc/+0xe2` 立ち上がりエッジ検知、起動時永続 `mode 2`、`SC_RESTORE` リセット、未検証時の Win32 `client.top: >0 → 0` フォールバック）。
- **Profile／境界テスト（`tests/test_sai2_profiles.py`）：** `sfl_other_menu_id` と `WININFO` 全画面フィールドの妥当性、不正値時の fail-closed、および汎用 Kotlin ホスト層の SAI2 非依存ガードを検証。
- **Kotlin ポリシー検証：** `DisplaySafeAreaPolicy`（API 29–36）と `HostChromeSettings` の表示／終了真理値表を検証。
- **ARM64 実機回帰：** 9/9 スイート全件合格（`fail_mask = 0x0`、`BENCH_OK` ハッシュ `0x3C979C9DB88FA157`）および参照 Android 16 タブレット（`OPD2413`）での実機動作確認済み。
