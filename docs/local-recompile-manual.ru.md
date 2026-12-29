# Локальная перекомпиляция SAI2-Native x64

Языки: [English](local-recompile-manual.en.md) · [简体中文](local-recompile-manual.zh-cn.md) · [日本語](local-recompile-manual.ja.md) · **Русский**

Это руководство описывает текущий конвейер **Python x64 lifter → CMake/NDK → Ninja → Gradle**. Lifter офлайн статически переводит пользовательский x64 PE32+ файл в C++ chunks; сгенерированный код исполняется на Android ARM64 без эмулятора ПК.

> Репозиторий **не коммитит и не распространяет** бинарники SAI2 и другие проприетарные входы. Используйте их только на законных основаниях. `private/` исключён Git; результаты lift находятся только в `build/`.

## 1. Конвейер

```text
private/sai2/sai2.exe  (пользовательский x64 PE32+)
  → tools/lifter_x64.py + tools/reg_promote_pass.py [Python 3.11+ / Capstone 5.0.9]
  → build/<dir>/gen_sai2/{chunk_*.cpp,dispatch_table.cpp,recomp_decls.hpp,
       chunk_manifest.cmake,eh_anchors_report.json,.lift_args.stamp}
  → CMake RecompModule + Android NDK LLVM (C++20 / ARM64 NEON)
       ├─ librecomp_sai2.so            (рекомпилированный модуль PE)
       └─ librecomp_runtime_core.so    (runtime + apps/sai2)
  → Gradle :app:assembleDebug
  → android/app/build/outputs/apk/debug/app-debug.apk
```

- Общий runtime: `runtime/include/`, `runtime/src/`.
- Специфичные SAI2 HLE, адаптер profile/LPK, политики окон/курсоров/ввода, `apps/sai2/profiles/*.json` и исходники Android Kotlin приложения (`apps/sai2/android/kotlin/`, подключаемые через `apps/sai2/manifest.json`): `apps/sai2/`. Runtime обращается к приложению через `runtime/include/application_runtime.hpp`, а оболочка Android — через `RecompTargetHostAdapter`.
- Lifter — `tools/lifter_x64.py`, помощник — `tools/reg_promote_pass.py`. Старые RA3 C++ `tools/analyze.cpp` / `lift_pe.cpp` в SAI2 не используются.
- CMake вызывает lifter на этапе configure через `cmake/RecompModule.cmake`; заранее запускать его обычно не нужно.

## 2. Требования

| Компонент | Проверено / рекомендуется | Назначение |
|---|---|---|
| Python | 3.11+ | Lifter и утилиты метаданных PE |
| Capstone | Python-пакет `5.0.9` | x86-64 дизассемблирование |
| CMake | ≥3.22; проверено `3.31.6` | Конфигурация ARM64 и вызов lifter |
| Ninja | проверено `1.13.2` | Генератор CMake |
| Android SDK | platform `android-36`, build-tools `36.0.0` | Сборка APK |
| Android NDK | `28.2.13676358` (r28c) | ARM64 toolchain, `libc++_shared.so` |
| JDK | 17 | Gradle / AGP |
| Gradle | `8.13` | AGP `8.11.1`, Kotlin `2.1.20` |
| Git | актуальный | Рекурсивный checkout субмодулей FreeType/HarfBuzz |

Для дополнительных Wine PE нужны LLVM-MinGW UCRT (`23.1.8`) и закреплённое дерево Wine `12.0-rc3` (`c8cb72863a2413b76c292ed9f2bd79cfcd1ecb32`). Обычной сборке только SAI2 Wine host runtime не нужен.

## 3. Приватные входы

```text
private/sai2/
  sai2.exe       обязательно: целевой x64 PE
  sai2.ini / sai2-cn.ini / sai2-ja.ini   по желанию
  init/          по желанию: пресеты кистей/текстур SAI
```

Отслеживаемые профили в `apps/sai2/profiles/` проверяются по загруженному PE (`TimeDateStamp`, `SizeOfImage` и SHA-256):

- **Alpha 2026-12-21 (текущая базовая линия):** `apps/sai2/profiles/sai2_6b28887b.json` (timestamp `0x6b28887b`, SizeOfImage `0x00536000`, SHA-256 `41cbbaa6bc0bbf593031ae5cd1787d520a58e52ae6989de4100bd111dc027109`).
- **Alpha 2026-12-06 (предыдущая базовая линия):** `apps/sai2/profiles/sai2_6b1540f5.json` (timestamp `0x6b1540f5`, SizeOfImage `0x00534000`, SHA-256 `d99005f5c28366b6576eecf2deee714e420a8df54a7e8fd0ef8102d2bb46c491`).

Другая сборка SAI2 может скомпилироваться, но совместимость адресов не гарантируется. Обновляйте профиль только после повторной проверки адресов и layout. Для неизвестной сборки привязанные к профилю функции (stylus-slot POC, встраивание меню SFL, семантическое определение инструментов текста/курсора кисти и наблюдение полноэкранного режима WININFO) безопасно отключаются (fail closed), без отката к устаревшим адресам.

## 4. Windows: штатный локальный workflow

В PowerShell из корня репозитория:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\p0-workflow.ps1 -Action doctor
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\p0-workflow.ps1 -Action build-debug-apk `
  -TargetApp sai2 -PeFile C:\Users\you\sai2-input\sai2.exe
```

При уже заполненном Gradle-кэше добавьте `-Offline`. Если автопоиск инструментов не сработал, скопируйте `scripts/toolchain.local.psd1.example` в игнорируемый `scripts/toolchain.local.psd1` и укажите Python, Android SDK/NDK, CMake, Ninja, Java/Gradle и при необходимости LLVM-MinGW. `doctor` покажет найденные инструменты и Python-модули.

`build-debug-apk`:

1. `tools/pe_version.py` определяет ProductVersion PE, добавляет к `versionName` суффикс из 7 строчных hex-символов короткого Git-коммита (например `2026.12.21-<7hex>`, оставляя `versionCode` вычисляемым из базовой версии PE) и метаданные manifest.
2. CMake конфигурирует `build/apk-arm64` с NDK toolchain и `RECOMP_EXTRA_PE_MODULES=sai2|<абсолютный PE>`.
3. `RecompModule` запускает Python lifter; Ninja собирает `recomp_runtime_core` и `recomp_sai2`.
4. Runtime, module `.so` и NDK `libc++_shared.so` копируются в `build/apk-jniLibs/arm64-v8a/`, а PE, дополнительные INI/`init/` и `apps/sai2/profiles/` — в `build/apk-assets/sai2/`.
5. Gradle запускает `:app:assembleDebug` с `targetApp=sai2`, prebuilt JNI и assets.
6. Результат: `android/app/build/outputs/apk/debug/app-debug.apk`.

## 5. Прямой Python + CMake + Gradle (Linux/macOS/Git Bash)

Этим путём идёт CI на Ubuntu. Используйте абсолютные пути и не добавляйте бинарники в Git.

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

# Только просмотр PE, без генерации C++
python tools/lifter_x64.py --input "$PE" --inspect-only
```

Сборка переносимого runtime и тестов без проприетарного входа (CI выполняет её всегда):

```bash
cmake -S . -B build/local-runtime-arm64 -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
  -DCMAKE_MAKE_PROGRAM="$(command -v ninja)" -DPython3_EXECUTABLE="$PYTHON_EXE" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-34 -DANDROID_STL=c++_shared \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DTARGET_APP=sai2 \
  -DRECOMP_BUILD_CLI=ON -DRECOMP_BUILD_TESTS=ON -DRECOMP_STRIP_APK_SO=OFF
cmake --build build/local-runtime-arm64 --parallel 2
```

Конфигурация APK с lift; список модулей содержит `|` и `;`, поэтому его необходимо заключить в кавычки:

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

Разместите файлы в ожидаемом Gradle layout и соберите APK:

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

Результат: `android/app/build/outputs/apk/debug/app-debug.apk`. При `-PpeFile` без явных version-свойств Gradle выводит `versionName`/`versionCode` из PE и добавляет суффикс `-<7hex>` к `versionName` из `-PgitCommit` / `-PbuildId` / `GITHUB_SHA` / `git rev-parse --short=7 HEAD` (`versionCode` зависит только от базовой версии PE). На macOS при другом host-каталоге NDK замените `linux-x86_64` в `PREBUILT` на `darwin-x86_64` и т. п.

### Вызов lifter и инкрементность

Для каждого модуля CMake выполняет эквивалент:

```bash
python tools/lifter_x64.py --input "$PE" \
  --out-dir build/local-apk-arm64/gen_sai2 \
  --emit-trace-hooks off --opt-promote on --chunk-max-funcs 200 \
  --emit-line-directives \
  --emit-cmake-manifest build/local-apk-arm64/gen_sai2/chunk_manifest.cmake
```

При наличии metadata в spec добавляется `--metadata <file>`. Параметры кэшируются в `gen_sai2/.lift_args.stamp`; изменение PE, lifter, metadata path или опций запускает новый lift. Chunks используют write-if-changed, поэтому изменения только runtime пересобираются инкрементально. Для принудительного lift удалите `gen_sai2/` либо смените build-каталог. Дополнительные опции lifter описаны в docstring исходника. Верхний CMake использует trace hooks off, register promotion on и до 200 функций на chunk.

## 6. Дополнительные рекомпилированные Wine PE

`RECOMP_EXTRA_PE_MODULES` — список через `;` из `module_name|pe_path[|metadata_path]`. Например:

```bash
python tools/build_wine_pe.py --wine-src /path/to/pinned/wine-12.0-rc3 \
  --dll version --out-dir build/wine_version
```

Затем добавьте `wine_version|$PWD/build/wine_version/version.dll|$PWD/build/wine_version/version.meta.json` к цитируемому `RECOMP_EXTRA_PE_MODULES` рядом с `sai2|$PE`. Windows `p0-workflow.ps1 -Action build-debug-apk` сейчас собирает только основной `sai2`; для дополнительных модулей используйте CMake напрямую. В `tools/build_wine_pe.py` сейчас есть явный recipe только для `version`. Обычный SAI2 runtime на HLE не требует Wine toolchain.

## 7. GitHub Actions

[`.github/workflows/android.yml`](../.github/workflows/android.yml) — workflow SAI2. Сначала он всегда собирает ARM64 runtime и тесты без проприетарных входов, затем скачивает закреплённый официальный Alpha ZIP, проверяет SHA-256 как ZIP, так и PE, запускает Python lifter через CMake и загружает debug APK artifact.

Закреплённые значения этой ревизии:

- URL: `https://www.systemax.jp/bin/sai2-Alpha-20261221-64bit-ja.zip` (при проверке 2026-12-24 HTTP 200, 3,543,750 байт).
- ZIP SHA-256: `b26a0da225a632d500b9ac623980d111514079759b4337c3e5899d43c87f8898`.
- Извлечённый `sai2.exe`: 5,271,040 байт, SHA-256 `41cbbaa6bc0bbf593031ae5cd1787d520a58e52ae6989de4100bd111dc027109`, timestamp `0x6b28887b`, SizeOfImage `0x536000`, ProductVersion `2026.12.21`.
- Загрузка хранится только в игнорируемом Git `private/payload`; бинарник не коммитится, а artifact `sai2-native-debug-<sha>` содержит только APK/sha256 и имеет короткий срок хранения.

URL публичный и не требует secret. Доступность контролирует поставщик; при изменении URL или байтов одновременно обновите три pin и соответствующий `apps/sai2/profiles/sai2_<timestamp>.json`. Запускайте только в закрытом/контролируемом repo или fork с допустимыми правилами видимости artifacts и соблюдая условия поставщика; не распространяйте APK как публичный release. Ubuntu runner компилирует ARM64 tests, но не исполняет их; проверка на оборудовании остаётся ручной на Android.

## 8. Проверка на устройстве

```bash
adb -s <device> push build/local-runtime-arm64/p2b_wintab_tests /data/local/tmp/
adb -s <device> shell 'cd /data/local/tmp && chmod 755 p2b_wintab_tests && LD_LIBRARY_PATH=. ./p2b_wintab_tests'
```

9 наборов: `p0_constraints_probe`, `recomp_cli`, `eh_tests`, `gui_p2a_tests`, `p2b_wintab_tests`, `p3_multimod_saf_tests`, `p4_gfx_diag_tests`, `tier1_on_arm64`, `bench_on_fast_arm64`; рядом нужны `librecomp_runtime_core.so` и assets (`p3_assets`, `p4_assets`, `p4_work`). Успешная сборка не заменяет проверку на устройстве: проверьте `SAI2 Profile: matched(... text=semantic+vma slot=matched sfl=matched+fs menu=matched(...))` для нужного PE в logcat и ручную работу пером/графическим планшетом/клавиатурой после изменений ввода, курсоров или настроек.

## 9. Устранение проблем и воспроизводимость

- `ModuleNotFoundError: capstone`: установите `capstone==5.0.9` именно в тот Python, который передан CMake через `-DPython3_EXECUTABLE`.
- Ошибка lifter на configure: сначала `python tools/lifter_x64.py --input "$PE" --inspect-only`; ищите ошибку PE/metadata.
- Устаревший сгенерированный код: проверьте `RECOMP_EXTRA_PE_MODULES` и `.lift_args.stamp`, затем удалите `gen_sai2/` и перенастройте.
- Отсутствие `init/` или INI лишь уменьшает наборы пресетов/локализацию; важны `sai2.exe` и `apps/sai2/profiles/`.
- Не коммитьте пользовательский PE, извлечённые словари, Wine PE и артефакты `build/`. `private/` исключён Git. При изменении workflow или CLI lifter обновляйте все четыре языковые версии.
