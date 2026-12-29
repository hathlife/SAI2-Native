# SAI2-Native ローカル x64 リコンパイル手順

言語：[English](local-recompile-manual.en.md) · [简体中文](local-recompile-manual.zh-cn.md) · **日本語** · [Русский](local-recompile-manual.ru.md)

本書は現在の **Python x64 lifter → CMake/NDK → Ninja → Gradle** パイプラインを説明します。lifter はユーザー提供の x64 PE32+ 実行ファイルをオフラインで C++ チャンクへ静的変換し、生成コードは PC エミュレータなしで Android ARM64 上で動作します。

> 本リポジトリは SAI2 バイナリ等の専有入力を**コミット・再配布しません**。権利に従って用意してください。`private/` は Git の対象外で、生成コードは `build/` にのみ置かれます。

## 1. パイプライン

```text
private/sai2/sai2.exe（ユーザー提供・x64 PE32+）
  → tools/lifter_x64.py + tools/reg_promote_pass.py [Python 3.11+ / Capstone 5.0.9]
  → build/<dir>/gen_sai2/{chunk_*.cpp,dispatch_table.cpp,recomp_decls.hpp,
       chunk_manifest.cmake,eh_anchors_report.json,.lift_args.stamp}
  → CMake RecompModule + Android NDK LLVM (C++20 / ARM64 NEON)
       ├─ librecomp_sai2.so（生成された重コンパイル PE モジュール）
       └─ librecomp_runtime_core.so（runtime + apps/sai2 アプリ層）
  → Gradle :app:assembleDebug
  → android/app/build/outputs/apk/debug/app-debug.apk
```

- 汎用 runtime：`runtime/include/`, `runtime/src/`
- SAI2 専用 HLE、profile/LPK アダプター、ウィンドウ／カーソル／入力方針、`apps/sai2/profiles/*.json`、および SAI2 専用 Android Kotlin ホストソース（`apps/sai2/android/kotlin/`、`apps/sai2/manifest.json` 経由で組込み）：`apps/sai2/`。runtime は `runtime/include/application_runtime.hpp`、Android シェルは `RecompTargetHostAdapter` の境界を通じてアプリ層を呼びます。
- lifter は `tools/lifter_x64.py`、補助は `tools/reg_promote_pass.py`。旧 RA3 の `tools/analyze.cpp` / `lift_pe.cpp` は SAI2 パイプラインでは使いません。
- CMake configure が `cmake/RecompModule.cmake` 経由で lifter を実行します。通常は事前の手動 lift は不要です。

## 2. 必要なツール

| 構成要素 | 検証済み／推奨 | 用途 |
|---|---|---|
| Python | 3.11+ | lifter と PE メタデータ |
| Capstone | Python パッケージ `5.0.9` | x86-64 逆アセンブル |
| CMake | ≥3.22、検証 `3.31.6` | ARM64 構成と lifter 呼出し |
| Ninja | 検証 `1.13.2` | CMake generator |
| Android SDK | platform `android-36`, build-tools `36.0.0` | APK ビルド |
| Android NDK | `28.2.13676358` (r28c) | ARM64 toolchain、`libc++_shared.so` |
| JDK | 17 | Gradle / AGP |
| Gradle | `8.13` | AGP `8.11.1`, Kotlin `2.1.20` |

任意の Wine PE モジュールには LLVM-MinGW UCRT `23.1.8` と Wine `12.0-rc3`（`c8cb72863a2413b76c292ed9f2bd79cfcd1ecb32`）が必要です。SAI2 のみの通常 APK に Wine host runtime は不要です。

## 3. 専有入力の配置

```text
private/sai2/
  sai2.exe      必須：x64 対象 PE
  sai2.ini / sai2-cn.ini / sai2-ja.ini  任意
  init/         任意のブラシ／テクスチャ初期データ
```

`apps/sai2/profiles/` で追跡しているプロファイルは読み込み時に PE（`TimeDateStamp`、`SizeOfImage`、SHA-256）と厳密に照合されます：

- **Alpha 2026-12-21（現行ベースライン）：** `apps/sai2/profiles/sai2_6b28887b.json`（timestamp `0x6b28887b`、SizeOfImage `0x00536000`、SHA-256 `41cbbaa6bc0bbf593031ae5cd1787d520a58e52ae6989de4100bd111dc027109`）。
- **Alpha 2026-12-06（旧ベースライン）：** `apps/sai2/profiles/sai2_6b1540f5.json`（timestamp `0x6b1540f5`、SizeOfImage `0x00534000`、SHA-256 `d99005f5c28366b6576eecf2deee714e420a8df54a7e8fd0ef8102d2bb46c491`）。

別ビルドはコンパイルできても runtime アドレス互換とは限りません。プロファイルを更新する前にアドレスとレイアウトを再検証してください。未知ビルドでは stylus-slot POC、SFL メニュー統合、セマンティック文字／ブラシカーソル判定、WININFO 全画面監視などの profile 依存機能が安全に fail closed され、古いアドレスへフォールバックしません。

## 4. Windows：標準ローカルワークフロー

PowerShell（リポジトリルート）：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\p0-workflow.ps1 -Action doctor
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\p0-workflow.ps1 -Action build-debug-apk `
  -TargetApp sai2 -PeFile C:\Users\you\sai2-input\sai2.exe
```

Gradle キャッシュが既にある場合は `-Offline` を追加します。ツール自動検出に失敗する場合は `scripts/toolchain.local.psd1.example` を無視対象の `scripts/toolchain.local.psd1` にコピーし、Python、Android SDK/NDK、CMake、Ninja、Java/Gradle、任意の LLVM-MinGW のパスを設定します。

この Action は PE バージョン／manifest を解決して `versionName` へ 7 桁小文字の Git コミット短縮ハッシュ（例：`2026.12.21-<7hex>`、`versionCode` は基礎 PE バージョン由来を維持）を付与し、`build/apk-arm64` を NDK で構成して `RECOMP_EXTRA_PE_MODULES=sai2|<絶対パス>` を渡します。CMake が Python lifter を呼び、Ninja が `recomp_runtime_core` と `recomp_sai2` をビルドし、JNI/asset を `build/apk-jniLibs`・`build/apk-assets` に配置して Gradle `:app:assembleDebug` を実行します。出力は `android/app/build/outputs/apk/debug/app-debug.apk` です。

## 5. Python + CMake + Gradle を直接使う（Linux/macOS/Git Bash）

CI は Ubuntu でこの経路を使います。絶対パスを使い、バイナリを Git に入れないでください。

```bash
git submodule update --init --recursive
python3 -m venv .venv
. .venv/bin/activate
python -m pip install "capstone==5.0.9"
python -c 'import capstone; print(capstone.__version__)'

export ANDROID_HOME="${ANDROID_HOME:-$HOME/Android/Sdk}"
export ANDROID_NDK_HOME="${ANDROID_NDK_HOME:-$ANDROID_HOME/ndk/28.2.13676358}"
export PREBUILT="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64"
export PE="$PWD/private/sai2/sai2.exe"
export PYTHON_EXE="$(command -v python3)"
test -f "$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake"
test -f "$PE"

python tools/lifter_x64.py --input "$PE" --inspect-only
```

SAI2 バイナリなしで runtime/tests を構成・ビルド（CI が常時実行）：

```bash
cmake -S . -B build/local-runtime-arm64 -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
  -DCMAKE_MAKE_PROGRAM="$(command -v ninja)" -DPython3_EXECUTABLE="$PYTHON_EXE" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-34 -DANDROID_STL=c++_shared \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DTARGET_APP=sai2 \
  -DRECOMP_BUILD_CLI=ON -DRECOMP_BUILD_TESTS=ON -DRECOMP_STRIP_APK_SO=OFF
cmake --build build/local-runtime-arm64 --parallel 2
```

lift を含む APK の構成（`|` と `;` があるためモジュールリスト全体を引用符で囲む）：

```bash
cmake -S . -B build/local-apk-arm64 -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
  -DCMAKE_MAKE_PROGRAM="$(command -v ninja)" -DPython3_EXECUTABLE="$PYTHON_EXE" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-34 -DANDROID_STL=c++_shared \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DTARGET_APP=sai2 \
  -DRECOMP_BUILD_CLI=OFF -DRECOMP_BUILD_TESTS=OFF -DRECOMP_STRIP_APK_SO=ON \
  -DRECOMP_ENABLE_TRACE=OFF -DRECOMP_FAST_PMULHRSW=OFF \
  "-DRECOMP_EXTRA_PE_MODULES=sai2|$PE"
cmake --build build/local-apk-arm64 --target recomp_runtime_core recomp_sai2 --parallel 2

ls -lh build/local-apk-arm64/librecomp_runtime_core.so \
       build/local-apk-arm64/librecomp_sai2.so
ls build/local-apk-arm64/gen_sai2/chunk_manifest.cmake
```

Gradle 用に配置し assemble します。

```bash
JNI_DIR="$PWD/build/local-jniLibs/arm64-v8a"
ASSET_DIR="$PWD/build/local-assets/sai2"
mkdir -p "$JNI_DIR" "$ASSET_DIR"
cp build/local-apk-arm64/librecomp_runtime_core.so "$JNI_DIR/"
cp build/local-apk-arm64/librecomp_sai2.so "$JNI_DIR/"
cp "$PREBUILT/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so" "$JNI_DIR/"
cp "$PE" "$ASSET_DIR/sai2.exe"
cp -R apps/sai2/profiles "$ASSET_DIR/profiles"
for ini in sai2.ini sai2-cn.ini sai2-ja.ini; do
  [ -f "private/sai2/$ini" ] && cp "private/sai2/$ini" "$ASSET_DIR/$ini"
done
[ -d private/sai2/init ] && cp -R private/sai2/init "$ASSET_DIR/init"

gradle --no-daemon -p android :app:assembleDebug \
  -PtargetApp=sai2 -PpeFile="$PE" -PbuildId=local \
  -PprebuiltJniLibsDir="$PWD/build/local-jniLibs" \
  -PprebuiltAssetsDir="$PWD/build/local-assets"
```

出力は `android/app/build/outputs/apk/debug/app-debug.apk`。`-PpeFile` を指定し明示的な version 指定をしない場合、Gradle が PE から `versionName`/`versionCode` を求め、`-PgitCommit`／`-PbuildId`／`GITHUB_SHA`／`git rev-parse --short=7 HEAD` の順で `versionName` 末尾に `-<7hex>` を付与します（`versionCode` は PE バージョンのみから算出）。macOS の NDK host ディレクトリが異なる場合は `PREBUILT` の `linux-x86_64` を `darwin-x86_64` 等の実際の値に変えます。

### Lifter 呼出しと増分ビルド

CMake は各モジュールに次と等価な処理を行います。

```bash
python tools/lifter_x64.py --input "$PE" \
  --out-dir build/local-apk-arm64/gen_sai2 \
  --emit-trace-hooks off --opt-promote on --chunk-max-funcs 200 \
  --emit-line-directives \
  --emit-cmake-manifest build/local-apk-arm64/gen_sai2/chunk_manifest.cmake
```

metadata 付き spec では `--metadata <file>` も付きます。呼出し条件は `gen_sai2/.lift_args.stamp` にキャッシュされ、PE・lifter・metadata パス・オプション変更で再 lift します。チャンクは write-if-changed なので runtime だけの変更は増分ビルドされます。強制再 lift は `gen_sai2/` を消すか新しい build ディレクトリを使います。高度な lifter オプションはソース docstring を参照してください。トップレベル CMake は現状 trace hooks off、register promotion on、1 chunk 200 関数です。

## 6. 任意の再コンパイル済み Wine PE モジュール

`RECOMP_EXTRA_PE_MODULES` はセミコロン区切りの `module_name|pe_path[|metadata_path]`。例：

```bash
python tools/build_wine_pe.py --wine-src /path/to/pinned/wine-12.0-rc3 \
  --dll version --out-dir build/wine_version
```

引用符付き `RECOMP_EXTRA_PE_MODULES` に `wine_version|$PWD/build/wine_version/version.dll|$PWD/build/wine_version/version.meta.json` を `sai2|$PE` と共に追加します。Windows の `p0-workflow.ps1 -Action build-debug-apk` は現在メイン `sai2` のみをビルドするので、追加モジュールは直接 CMake を使ってください。`tools/build_wine_pe.py` の明示 recipe は現在 `version` のみです。通常の HLE ベース SAI2 runtime に Wine ツールチェーンは不要です。

## 7. GitHub Actions ワークフロー

[`.github/workflows/android.yml`](../.github/workflows/android.yml) は SAI2 用です。まず専有ファイル不要の ARM64 runtime/tests を常時コンパイルし、その後、固定した公式 Alpha ZIP を取得して ZIP と PE の両 SHA-256 を検証し、CMake 経由の Python lifter で PE を lift し、debug APK artifact をアップロードします。

今回の固定値:

- URL: `https://www.systemax.jp/bin/sai2-Alpha-20261221-64bit-ja.zip`（2026-12-24 検証時 HTTP 200、3,543,750 bytes）。
- ZIP SHA-256: `b26a0da225a632d500b9ac623980d111514079759b4337c3e5899d43c87f8898`。
- 展開した `sai2.exe`: 5,271,040 bytes、SHA-256 `41cbbaa6bc0bbf593031ae5cd1787d520a58e52ae6989de4100bd111dc027109`、timestamp `0x6b28887b`、SizeOfImage `0x536000`、ProductVersion `2026.12.21`。
- ダウンロードは Git 対象外の `private/payload` のみ。バイナリはコミットせず、短寿命 Actions artifact `sai2-native-debug-<sha>` に APK と sha256 のみ保存します。

公開 URL なので secret は不要です。URL と内容はベンダー管理であり、変わった場合は3つの pin と対応する `apps/sai2/profiles/sai2_<timestamp>.json` を同時更新してください。Actions artifact の可視性を管理でき、ベンダー規約に従える非公開 repo/fork でのみ実行し、公開 release として APK を再配布しないでください。Ubuntu runner は ARM64 tests をコンパイルできますが実機実行はしないため、ハードウェア検証は Android 上で行います。

## 8. 実機確認

```bash
adb -s <device> push build/local-runtime-arm64/p2b_wintab_tests /data/local/tmp/
adb -s <device> shell 'cd /data/local/tmp && chmod 755 p2b_wintab_tests && LD_LIBRARY_PATH=. ./p2b_wintab_tests'
```

9 つのテストスイートは `p0_constraints_probe`、`recomp_cli`、`eh_tests`、`gui_p2a_tests`、`p2b_wintab_tests`、`p3_multimod_saf_tests`、`p4_gfx_diag_tests`、`tier1_on_arm64`、`bench_on_fast_arm64`。`librecomp_runtime_core.so` と各 asset（p3/p4）を一緒に push します。ビルド成功だけでなく、logcat の期待 PE に対する `SAI2 Profile: matched(... text=semantic+vma slot=matched sfl=matched+fs menu=matched(...))` と、入力・カーソル・設定変更時の実機ペン／液タブ・板タブ／物理キーボード確認を行ってください。

## 9. トラブルシューティング

- `ModuleNotFoundError: capstone`：CMake の `-DPython3_EXECUTABLE` と同じ Python に `capstone==5.0.9` を導入します。
- CMake configure 中の lifter 失敗：まず `python tools/lifter_x64.py --input "$PE" --inspect-only`。PE 解析／metadata のエラーを確認します。
- 古い生成コード：`RECOMP_EXTRA_PE_MODULES` と `.lift_args.stamp` を確認し、生成的 `gen_sai2/` を消して再構成します。
- `init/` や INI が無い場合はプリセット／ローカライズが減るだけです。重要な入力は PE と `apps/sai2/profiles/` です。
- 専有 PE・抽出辞書・Wine PE・`build/` の生成物はコミットしません。`private/` は無視対象です。workflow や lifter CLI を変えたら四言語版を同期します。
