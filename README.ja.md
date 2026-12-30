# SAI2-Native

**実験的な、アプリごとに拡張可能な Windows x64 PE → Android ARM64 静的リコンパイル／パッケージングツールチェーン。現在のエンドツーエンド参照ターゲット：PaintTool SAI Ver.2 x64。**

言語：[English](README.md) · [简体中文](README.zh-cn.md) · **日本語** · [Русский](README.ru.md)

> [!IMPORTANT]
> **ここでは公開 SAI2-Native APK を配布しておらず、一般ユーザー向けダウンロードページでもありません。**実験的な開発・研究用ワークスペースです。合法に入手した互換 SAI2 x64 実行ファイルを用意して自分でビルドし、下記のビルドごとの制約を理解する必要があります。

> [!WARNING]
> 本研究は非公式の相互運用性研究であり、SYSTEMAX Software Development と提携・承認・スポンサー関係はありません。PaintTool SAI は SYSTEMAX の製品・商標です。本リポジトリには SAI 実行ファイル、ライセンス、証明書、アートワーク、第三者の翻訳パックをコミットしていません。プライベートビルドや CI artifact にはテスト用に提供されたベンダーバイナリが含まれる場合があります。再配布せず、公開配布許諾済みとみなさないでください。

> [!NOTE]
> **継承関係：** SAI2-Native は、Red Alert 3 向けの先行プロジェクト **[RA3-Native](https://github.com/blackorange-sketch/RA3-Native)** のコードベースと実験的 runtime の基盤を引き継いでいます。継承された RA3 runtime/GPU ソースの一部はツリーに残りますが、現在の方向性、ターゲット統合、ビルド経路、検証ベースラインは SAI2-Native に移っています。この共通の歴史は由来を示すもので、推奨や保証ではなく、RA3 のゲームプレイや旧リリース手順が現在も保守・検証済みであることを意味しません。本 README は継承した RA3 のトップページを置き換えるものです。

## 目次

- [プロジェクトの状態](#プロジェクトの状態)
- [参照開発端末](#参照開発端末)
- [実装済みの内容](#実装済みの内容)
- [開発者向けクイックスタート](#開発者向けクイックスタート)
- [入力と HUD](#入力と-hud)
- [仕組み](#仕組み)
- [リポジトリ構成](#リポジトリ構成)
- [プライベートなビルド入力](#プライベートなビルド入力)
- [ビルドと CI](#ビルドと-ci)
- [既知の制限](#既知の制限)
- [ライセンス](#ライセンス)
- [法的情報と商標](#法的情報と商標)
- [ドキュメント](#ドキュメント)

## プロジェクトの状態

**成熟度：開発・研究用プレビュー。**荒削りな部分、検証端末の不足、Alpha ごとに変わる API/profile 前提が残っています。安定インストーラー、広範なハードウェア互換、スケジュールは保証しません。

アーキテクチャはアプリごとの manifest、hook、runtime 境界を中心に一般化を進めています。これは方向性であり、汎用互換を実現済みという主張ではありません。現在エンドツーエンドで検証済みの `android_gui` ターゲットは `apps/sai2` のみです。`apps/7za_cli` と `apps/sqlite3_cli` は `cli_only` の runtime/loader 検証キャリアで、任意の Windows GUI アプリの実行や Android APK 化を証明するものではありません。

現在維持されている SAI2 profile：

| 対象 | Profile | 検証レベル |
|---|---|---|
| Alpha **2026-12-21**（`sai2.exe`） | `apps/sai2/profiles/sai2_6b28887b.json` | 現在の検証済みベースライン。lift/ビルド、APK 起動、profile 一致のタイトルバー方針、スタイラス工具スロット POC、ローカライズ UI を開発端末で確認 |
| Alpha **2026-12-06**（前回の x64 ベースライン） | `apps/sai2/profiles/sai2_6b1540f5.json` | 前回の動作ベースライン。検証済み profile と SFL 方針を保持 |

Profile は対象 manifest に記録した PE の `TimeDateStamp`、`SizeOfImage`、SHA-256 で照合します。別の SAI2 Alpha は PE レイアウトが互換なら lifter とコンパイルを通過する可能性がありますが、新しい profile を解析・検証するまでアプリ固有の検出と override は **fail closed** になります。あらゆる SAI バージョンで汎用的に動くビルドではありません。

## 参照開発端末

現在の SAI2 Android ベースラインは以下のハードウェアで動作確認しています（2026-12-24 に ADB で確認）。これは開発時の参照スナップショットであり、最低要件、推奨端末一覧、互換性保証ではありません。

| 構成 | 参照構成 |
|---|---|
| タブレット | OnePlus Pad 2 Pro（中国市場名「一加平板 2 Pro」）、型番 OPD2413（`OP615EL1`）、物理ディスプレイ 2400×3392・420 dpi |
| プラットフォーム | Android 16（API 36）、arm64-v8a、Qualcomm SM8750P、Adreno 830 |
| スタイラス | Bluetooth 接続の OnePlus Pencil Pro。アクティブペン入力は内蔵 `touchpanel_pen` デジタイザ層（`TOUCHSCREEN` と `STYLUS` ソース、筆圧・傾き・向き軸あり）から入り、ペン本体は HID の “OnePlus Pencil Pro Mouse” / “Keyboard” endpoint も公開します |
| その他のペアリング入力 | OnePlus Pad 2 Pro Keyboard。参照構成で観測したもので、広範なキーボード検証ではありません |
| 外付けペンタブレット | **Wacom Intuos Pro M**、USB 接続（Wacom USB `056a:0357`）。Linux 入力層には三つの論理デバイスが現れます：`Wacom Intuos Pro M Pen`（筆圧 0–8191、傾き、距離、ホイール、ペン先／消しゴム／サイドボタンのキーイベント）、`Wacom Intuos Pro M Pad`（ExpressKeys／ホイール操作）、`Wacom Intuos Pro M Finger`（マルチタッチパッド） |

数位板は USB で列挙され上記の軸／ボタンを公開していますが、各軸・操作の SAI 側での完全な動作は個別の実機テストが必要です。現在の証拠として扱えるのは、この参照構成で観測した挙動だけです。再検証なしに筆圧、ボタン割当、遅延、GPU 結果を他のタブレット、ペン、ペンタブレットに一般化しないでください。

## 実装済みの内容

再利用可能なフレームワーク部分と、現在の SAI2 参照ターゲットに対する検証は分けて扱う必要があります：

| 領域 | 現在の状態 |
|---|---|
| x64 lifter と ARM64 ビルド | `tools/lifter_x64.py` が C++ チャンク、dispatch テーブル、manifest、unwind メタデータを生成し、CMake/NDK が `librecomp_sai2.so` と `librecomp_runtime_core.so` をビルド。現在の Alpha では 10,662 関数、78 チャンク、未対応命令 0。 |
| Android アプリ | 独自 Kotlin/JNI Activity（`jp.systemax.painttool.sai2`）が SurfaceView 上で SAI ウィンドウをホスト。debug APK は開発端末にインストールして起動確認済み。単一端末の開発ベースラインであり互換性マトリックスではありません。 |
| Win32/プラットフォーム runtime | clean-room C++ runtime が Win32/GDI/User32/IME/WinTab/SAF/Shell HLE（FileViewer 改名／削除とネイティブ削除確認、PE `RT_CURSOR` デコードを含む）、持続的 low-39-bit guest memory、profile バインド SAI2 ポリシーを提供。継承 RA3 runtime と GPU コードは残っていますが SAI2 の主経路ではありません。 |
| 入力と UI シェル | ターゲット中立の Kotlin/JNI シェル（`RecompTargetHostAdapter`）と `apps/sai2/android/kotlin/` へ分離された SAI2 アダプタ。ペン／タッチ経路、WinTab 筆圧経路、物理キーボード Pre-IME ショートカット通過＋画面上 IME bridge、外付け USB ペンタブ向けキャンバス専用ツールカーソル（`PointerIcon.TYPE_NULL`＋GPU ハードウェアレイヤー重畳）、スタイラスボタン設定、実験的代替工具スロット POC を実機検証中です。 |
| ビルド時アセット | PE フィンガープリント、SFL タイトルバー機能、profile、LPK 再バインド、ICO→Android launcher icon 生成はビルド入力です。LPK/ICO 素材はプライベートでコミットしません。 |
| CI | Android workflow はベンダーバイナリ不要の ARM64 runtime/tests を先にコンパイルし、固定された公式 SYSTEMAX Alpha ZIP（ZIP と PE の SHA-256 照合）を取得して lifter を実行し debug APK artifact を作成します。LPK とアイコンは任意のプライベート入力です。 |

「実装済み」は全機能が完成したことや、すべてのペン、キーボード、GPU、Android 版、OEM ROM で検証済みであることを意味しません。現在の根拠はリンクされたマニュアルのテストと端末記録です。

## 開発者向けクイックスタート

### 必要条件

- 標準 `scripts/p0-workflow.ps1` は Windows 10/11 x64 と PowerShell。Linux/macOS はローカル再コンパイル手順書の直接コマンドを参照してください。
- Python 3.11+、Capstone **5.0.9** を CMake に渡す**同じ** Python に導入。
- CMake ≥ 3.22（3.31.6 で確認）、Ninja、サブモジュール対応 Git。
- Android SDK platform/build-tools 36、NDK **28.2.13676358**、JDK 17、Gradle **8.13**。
- 対応 Alpha から合法的に入手した x64 `sai2.exe` と端末テスト用の Android arm64 端末。`minSdk` 29（Android 10+）、`targetSdk` 34。

### Windows での開発ビルド

以下のコマンドは現在の SAI2 Android 参照ターゲットをビルドします。リポジトリルートで：

```powershell
git submodule update --init --recursive
powershell -ExecutionPolicy Bypass -File scripts\p0-workflow.ps1 -Action doctor
powershell -ExecutionPolicy Bypass -File scripts\p0-workflow.ps1 -Action build-debug-apk `
  -TargetApp sai2 -PeFile C:\path\to\sai2.exe
```

自動検出できない場合は `scripts/toolchain.local.psd1.example` を Git 無視対象の `scripts/toolchain.local.psd1` にコピーし、ローカルパスを設定。`-Action doctor` が Python/Android/CMake/Ninja/Java/Gradle の解決結果を表示します。

標準ローカルビルド：

1. PE からバージョンメタデータを解決；
2. NDK toolchain と `RECOMP_EXTRA_PE_MODULES=sai2|<絶対PEパス>` で `build/apk-arm64` を設定；
3. CMake から Python lifter を呼び、`recomp_runtime_core` と `recomp_sai2` をコンパイル；
4. JNI ライブラリ、PE、任意の INI/`init/`、profile を配置；
5. Gradle を実行し `android/app/build/outputs/apk/debug/app-debug.apk` を出力。

生成コードは `build/` のみに置かれ、プライベート実行ファイルはコミットされません。詳細な前提、直接 CMake コマンド、実機確認、トラブルシューティング：

- [ローカル x64 リコンパイル手順（日本語）](docs/local-recompile-manual.ja.md)
- [English](docs/local-recompile-manual.en.md)
- [简体中文](docs/local-recompile-manual.zh-cn.md)
- [Русский](docs/local-recompile-manual.ru.md)

## 入力と HUD

現在のシェルは SAI2 とスタイラス・タッチ入力を使う Android タブレット/スマートフォン向けです：

- **スタイラスと筆圧：** guest WinTab/WM_POINTER bridge 経由。実際の筆圧とペン動作は端末依存で、まだ実機検証中です。
- **外付け USB ペンタブ向け専用ツールカーソル：** キャンバス上の OS ポインタは `PointerIcon.TYPE_NULL` に固定し（接地時に既定矢印がちらつく Android `TYPE_CUSTOM` の Binder ビットマップ転送を回避）、SAI2 の PE `.rsrc` からデコードした専用ツールカーソル（選択枠・投げ縄・自動選択・移動・文字・ズーム・手のひら・スポイト・バケツ・グラデーション等）を SurfaceView 上の GPU ハードウェアレイヤーオーバーレイで描画します。ブラシ円ツールは SAI2 自前のブラシ円描画のみを維持し、ツールバー／パネルは Android 標準ポインタ、内蔵アクティブペンは従来挙動を維持します。
- **タッチジェスチャー：** HUD/runtime にキャンバスジェスチャー認識とタッチ経路があります。端末固有の結果は issue に明記してください。
- **画面上 IME と物理キーボードショートカット：** ウィンドウ単位の IMM32 追跡とセマンティック PE ツール表による文字ツール判定でテキスト入力を橋渡しし、外付け Bluetooth/USB キーボードのショートカットは `dispatchKeyEventPreIme` で IME を通過させます（キュー同期キー状態および物理キーボード接続時のソフトキーボード自動抑止に対応）。HUD の入力方式ボタンからも手動切替できます。
- **スタイラスボタン設定：** HUD で主ボタン、副ボタン、物理消しゴム端の動作を設定できます。
- **代替工具スロット POC：** そのダイアログの checkbox が SAI の主工具スロットを一時的に `Eraser` に変更します。メモリ内のみで、無効化/終了で保存済み値に戻ります。対応 SAI profile が必要で、検証済みビルドだけが対象です。一般的な再マップ機能を約束するものではありません。
- **HUD ボタンとワークスペース全画面：** 言語切替/再起動、IME、スタイラス設定、ライブ診断、既存の証明書置換研究経路を提供します。profile 一致ビルドではホスト項目を SAI2 の SFL **その他** メニューへ統合し、Kotlin 上下バーを非表示にできます（四隅カットアウト／角丸セーフエリア、ランチャーへの正常終了、ネイティブ `ウィンドウ → 全画面モード` `0/1/2`、第 2 段階遷移時の終了ヒント Toast、戻るキー脱出に対応）。詳細は [ワークスペース上部バー統合・角丸セーフエリア・ネイティブ全画面モード設計](docs/sai2-workspace-hud-fullscreen.ja.md) を参照してください。

別の SAI Android プロジェクトの未記載ジェスチャーやショートカットを前提にしないでください。シェルと guest は異なる入力経路を使い、未確認の組み合わせは実験的です。

## 仕組み

```text
user-supplied private/sai2-alpha-<version>/sai2.exe  (x64 PE32+)
        │
        ▼
tools/lifter_x64.py + tools/reg_promote_pass.py   [Python 3.11+, Capstone 5.0.9]
        │  invoked during CMake configure for each RECOMP_EXTRA_PE_MODULES entry
        ▼
build/<config>/gen_sai2/
  chunk_*.cpp + dispatch_table.cpp + recomp_decls.hpp
  chunk_manifest.cmake + unwind metadata + .lift_args.stamp
        │
        ▼
CMake RecompModule + Android NDK LLVM (ARM64/NEON)
        ├── librecomp_sai2.so
        └── librecomp_runtime_core.so  (runtime + apps/sai2 policies)
        │
        ▼
Kotlin/JNI Activity + Gradle :app:assembleDebug
        │
        ▼
android/app/build/outputs/apk/debug/app-debug.apk
```

- SAI2 x64 コードは**オフラインで**静的変換し ARM64 へコンパイル。この実行経路に Winlator、Box64、x64 CPU インタープリタはありません。
- Win32 user32/GDI/IME/WinTab、SAF/COM 等の OS サービスは clean-room runtime HLE が提供。SAI2 固有 hook と検証済み profile は `apps/sai2/` にあります。
- 任意の Wine PE モジュールは制御された LLVM/MinGW で別個にビルドし `RECOMP_EXTRA_PE_MODULES` で渡せます。完全な Wine の実行とは異なり、検証済み recipe/artifact のみ対象です。
- 継承 RA3 の D3D9/OpenGL/Vulkan ソースは互換のためツリーに残りますが、SAI2 がその経路を使用する証拠ではありません。

### ランタイムアーキテクチャ

下図は、Windows x64 ホスト向けアーキテクチャ計画から抽出した製品 runtime の論理階層です。上記の Windows x64 開発ホストとビルド経路は意図的に含みません。ルート名は原計画の表記を引き継いでいます。

```text
┌─ Android ARM64 ホスト ────────────────────────────────────────────────────────
│  ホストシェル：Activity / GameActivity（ルート B）または独自薄型シェル（ルート A）
│  SurfaceView / ANativeWindow / Choreographer / SAF / InputMethodManager
│  ネイティブサービス：Skia CPU + FreeType/HarfBuzz、WinTab HLE、HLE スタブ、フォント、クリップボード
├─ ABI・スケジューリング境界 ───────────────────────────────────────────────────
│  MS x64 ↔ AAPCS64 Thunk；call_guest_from_host；4段階メッセージキュー；SPSC 入力リング
│  GuestHeap / GuestVma（下位39ビット、TBIなし）；COM Proxy；SAF シャドウパス lease
├─ Guest x64 セマンティック実行層 ──────────────────────────────────────────────
│  再コンパイル済み ARM64 コードと Lifter 出力、CPUContext、例外展開、モジュール管理、HLE ディスパッチ
│  ファイル／ダイアログ HLE、Win32 状態機械（ウィンドウ、HDC、IMM32）、WinTab コンテキストとパケット封包
└────────────────────────────────────────────────────────────────────────────────
```

詳細な境界と対応は [ランタイム概念マップ](docs/x64-runtime-concept-map.ja.md) を参照。

## リポジトリ構成

| パス | 目的 |
|---|---|
| `runtime/include/`、`runtime/src/` | 汎用 C++ runtime：loader、JNI bridge、Win32/GDI/IME/WinTab HLE、メモリ/スレッド、入力経路 |
| `apps/sai2/` | SAI2 manifest、override、SFL／ウィンドウ／カーソル／ジェスチャ方針、PE フィンガープリント profile、および SAI2 専用 Kotlin ホストアダプタ（`apps/sai2/android/kotlin/`） |
| `apps/7za_cli/`、`apps/sqlite3_cli/` | loader/runtime の `cli_only` 検証キャリア。Android GUI/APK ターゲットではありません |
| `tools/` | Python x64 lifter/PE メタデータ、LPK 抽出/再バインド、任意の Wine PE ビルド補助 |
| `cmake/` | RecompModule 統合、生成ソースビルド、SDK strip 補助 |
| `android/`、manifest 経由の `apps/sai2/{res,android/kotlin}` | ターゲット中立の Kotlin/JNI シェル（`RecompTargetHostAdapter`）、Gradle プロジェクト、リソース、ビルド時 launcher icon 生成 |
| `scripts/` | Windows `p0-workflow.ps1`、toolchain 検出、ローカル設定例 |
| `tests/` | ホスト/端末独立の検証、ARM64 実機回帰スイート |
| `docs/` | アーキテクチャ対応、ADR、SBOM、4言語手順書、アセット経路の文書 |
| `.github/workflows/android.yml` | ソースのみの ARM64 検査、固定 payload の lift/APK ビルド、artifact アップロード |

## プライベートなビルド入力

以下は意図的に**コミットしません**（`.gitignore` 参照）：

| 入力 | 場所 / 理由 |
|---|---|
| SAI2 x64 実行ファイル | `private/.../sai2.exe` または `-PeFile` で指定。lift に必要でバージョン情報も PE から取得 |
| 任意の INI と `init/` | ローカルビルドでは PE と同じ場所。存在すれば APK assets にコピー |
| ローカライズ LPK ベースライン | ローカルのローカライズ `userenv.dll` から内部生成。再配布不可でコミットしません。`tools/rebind_lpk.py` が翻訳を新 PE のポインタスロットへ再バインド。未設定なら中国語辞書を同梱せず、HUD は公式ネイティブ `ja` に一貫してフォールバックします。 |
| Launcher アート | `private/.../sai-icon.ico`（または `-PlauncherIconIco=<path>`）。Kotlin ビルドタスクが `ic_launcher_sai2` を生成。無ければ継承アイコンを維持し警告します。 |

**R-17 / リリースゲート：** 抽出翻訳、プライベート ICO、生成 launcher PNG、ベンダーバイナリは内部開発/テスト専用で、**公開再配布は未許可**です。公開前に clean-room 作成または明示的に許諾された素材に置き換えるか削除してください。詳細は [SBOM](docs/SBOM.md)、[LPK 再バインド](docs/localization-lpk.md)、[launcher icons](docs/sai2-launcher-icons.md)。

## ビルドと CI

[`.github/workflows/android.yml`](.github/workflows/android.yml) は次の処理を行います。

1. Python 3.11 + Capstone 5.0.9、JDK 17、Gradle 8.13、Android SDK 36、NDK 28.2.13676358 を導入しサブモジュールを再帰 checkout；
2. 最初にベンダーバイナリ不要の ARM64 runtime と test executables をソースからコンパイル；
3. **固定された SYSTEMAX 公式 Alpha ZIP** を取得して SHA-256 を確認し、Git 無視対象の `private/` にだけ展開、PE SHA-256 も検証して CMake 経由で lifter を実行し debug APK を組み立て；
4. 任意でプライベート LPK ベースラインを取得し、対象 PE 向けに再利用または翻訳を再バインド；
5. 同じプライベート release から任意で `sai-icon.ico` を取得して launcher icon を生成；
6. 短期間保存の Actions artifact として debug APK と SHA-256 をアップロード。

LPK ベースラインは repository variables `SAI2_LPK_BASELINE_REPO`、`SAI2_LPK_BASELINE_TAG`、`SAI2_LPK_BASELINE_SHA256` と secret `SAI2_LPK_BASELINE_TOKEN` で設定します。アイコンの pin は `SAI2_LAUNCHER_ICON_SHA256`。LPK 未設定なら中国語辞書を同梱せず、アイコン未設定なら継承アイコンのままです。取得したベンダー PE を含む CI artifact は**プライベート/管理下のテスト成果物**であり公開リリース経路ではありません。ホスト runner は ARM64 テストをコンパイルしても実機実行はできません。

## 既知の制限

- **まだ任意の Windows アプリを Android に変換できる汎用ツールではありません。** 再利用可能なコアとターゲット manifest の仕組みはありますが、Android GUI/APK のエンドツーエンド検証を完了しているのは現在 SAI2 参照ターゲットのみです。新しい GUI ターゲットには固有の manifest/profile、HLE 対応、入力/UI 統合、実機検証が必要です。
- **開発プレビュー。** 未完成機能、端末固有問題、互換性を破る変更があり得ます。
- **ビルド固有 profile。** 新しい SAI2 Alpha は fingerprint、SFL style capability の offset/mask、tool state field を再検証する必要があります。未対応ビルドではアドレスを推測せず fail closed。
- **検証端末が限定的。** このワークスペースの開発・確認は主に1台の ARM64 Android 端末。他社 Adreno/Mali/PowerVR GPU、OEM ROM、Android 版、ペン、キーボード、コントローラーは広く検証されていません。
- **ローカライズは部分的・条件的。** 再バインド翻訳は既存 1908 エントリのテストコーパス由来です。新しい文字列やすべての未収録ラベルはネイティブ言語のままになることがあります。R-17 により LPK データは公開再配布できません。
- **Launcher アートとベンダーバイナリは公開アセットではない。** 生成アイコンは対象固有のビルド時素材です。公開ビルド前に削除するか、プライベート/許諾済みに交換してください。
- **任意 Wine モジュールは recipe ごと。** `tools/build_wine_pe.py` の明示 recipe は現状 `version` のみ。SBOM の一覧がすべて自動生成される保証ではありません。
- **Windows PowerShell が標準ローカル経路。** Linux/macOS の直接 CMake/Gradle 手順は文書化されていますが、このワークスペースでの検証は少なめです。
- ルート直下の継承レガシー `runtime/*.cpp` は現行 SAI2 の設計ガイドではありません。最新文書と現在の CMake ソース一覧を使ってください。

## ライセンス

明記がない限り、リポジトリ作者のコードは [GNU General Public License v3.0](LICENSE) です。サードパーティは各自のライセンスを保持します。FreeType（FTL）、HarfBuzz（MIT）、AndroidX GameActivity（Apache-2.0）、任意の Skia/mimalloc、別個ビルドの Wine PE モジュール（該当するものは LGPL-2.1-or-later）等の通知・ソース・再リンク義務は [SBOM](docs/SBOM.md) を参照してください。リポジトリライセンスを SAI2 本体、商標、ベンダー証明書、私有翻訳、借用アートの権利付与と解釈しないでください。

## 法的情報と商標

非公式・非商業の研究プロジェクトであり、SYSTEMAX Software Development と提携、承認、スポンサー関係はありません。**PaintTool SAI** は SYSTEMAX の製品・商標です。SAI は SYSTEMAX の公式経路から取得し、自身のライセンスで使用してください。本リポジトリには SAI 実行ファイルやライセンスを含みません。ライセンス回避に使わず、プライベート APK や抽出したベンダーアセットを再配布しないでください。

## ドキュメント

- [SBOM とライセンス対応表](docs/SBOM.md)
- [ランタイム概念マップ](docs/x64-runtime-concept-map.ja.md)（[English](docs/x64-runtime-concept-map.en.md)、[简体中文](docs/x64-runtime-concept-map.zh-cn.md)、[Русский](docs/x64-runtime-concept-map.ru.md)）
- [ワークスペース上部バー統合・角丸セーフエリア・ネイティブ全画面モード設計](docs/sai2-workspace-hud-fullscreen.ja.md)（[English](docs/sai2-workspace-hud-fullscreen.en.md)、[简体中文](docs/sai2-workspace-hud-fullscreen.zh-cn.md)、[Русский](docs/sai2-workspace-hud-fullscreen.ru.md)）
- [LPK ローカライズ再バインド](docs/localization-lpk.md)
- [Kotlin launcher icon 生成](docs/sai2-launcher-icons.md)
- [Android workflow](.github/workflows/android.yml)
- [ローカル x64 リコンパイル手順](docs/local-recompile-manual.ja.md)

再現可能な不具合報告には、端末機種、Android 版、GPU/ペン、正確な SAI2 Alpha ビルド/profile fingerprint、LPK/アイコンの有無、関連する `SAI2 Profile:`/クラッシュログ行を含めてください。公開 issue にプロプライエタリな SAI ファイルや証明書を添付しないでください。
