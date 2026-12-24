# SAI2 Launcher Icons (Kotlin Build-Time Generator)

The Android launcher artwork is generated from the user-supplied ICO at:

```text
private/sai2-alpha-20261221/sai-icon.ico
```

`private/` is Git-ignored. The artwork and generated PNGs are internal build
inputs, not redistributable source assets. No generated launcher PNG is checked in.

## Design

The implementation follows the policy of
`vera20k-shell/android/tools/make_launcher_icons.py` without depending on
Python or Pillow:

- `android/buildSrc/src/main/kotlin/org/ra3native/icons/GenerateSai2LauncherIcons.kt`
  is a Kotlin/JVM Gradle task using JDK `BufferedImage`/`ImageIO` only for PNG
  encoding and embedded-PNG decoding.
- The supplied ICO has eight uncompressed 32bpp DIB frames (256, 128, 96, 64,
  48, 32, 24, 16). The Kotlin decoder handles bottom-up BGRA DIB frames, the
  legacy 1bpp AND-mask fallback when alpha is all zero, and embedded PNG frames.
- For each density, legacy 48dp uses the smallest available ICO frame at least
  that size; adaptive art is rendered at 72dp inside a transparent 108dp
  foreground canvas (the safe zone used by the reference).
- Resampling is a pure Kotlin separable Lanczos3 with premultiplied alpha and
  scale-aware support (important for 256→72 reduction).
- The adaptive background is the per-channel median of opaque pixels
  (`alpha > 200`). For the supplied ICO this is `#C3C3A1`; the color wheel
  remains transparent around its rim in the foreground layer.

Generated resource name is target-specific: `ic_launcher_sai2`. This avoids
conflicting with the inherited RA3 red-star `ic_launcher` resources. The target
manifest uses `${appIcon}` placeholders; `-PtargetApp=sai2` selects
`@mipmap/ic_launcher_sai2`, other targets keep `@mipmap/ic_launcher`.

## Gradle integration

`apps/sai2/manifest.json` declares:

```json
"launcherIconIco": "private/sai2-alpha-20261221/sai-icon.ico",
"launcherIconName": "ic_launcher_sai2"
```

`android/app/build.gradle` registers `generateSai2LauncherIcons`, adds its
generated res directory to the `main` source set, and wires `preBuild` to it.
The task's `@InputFile`/`@OutputDirectory` drives up-to-date checks.

```powershell
# Normal target build: automatically runs generator because preBuild depends on it
gradle -p android -PtargetApp=sai2 -PprebuiltJniLibsDir=<dir> `
  -PprebuiltAssetsDir=<dir> :app:assembleDebug

# Standalone generation / verification
gradle -p android -PtargetApp=sai2 :app:generateSai2LauncherIcons --offline

# Override the default private ICO path
gradle -p android -PtargetApp=sai2 -PlauncherIconIco=C:\path\to\sai-icon.ico `
  :app:generateSai2LauncherIcons

# Kotlin algorithm tests (decode, AND mask, median, frame pick, Lanczos)
gradle -p android/buildSrc test
```

The normal build outputs under `android/app/build/generated/launcherIcons/sai2/res/`
(or the configured Gradle build directory), which is ignored:

```text
mipmap-mdpi/ic_launcher_sai2.png                    48px
mipmap-hdpi/ic_launcher_sai2.png                    72px
mipmap-xhdpi/ic_launcher_sai2.png                   96px
mipmap-xxhdpi/ic_launcher_sai2.png                 144px
mipmap-xxxhdpi/ic_launcher_sai2.png                192px
mipmap-{mdpi..xxxhdpi}/ic_launcher_sai2_foreground.png  108/162/216/324/432px
mipmap-anydpi-v26/ic_launcher_sai2.xml
values/ic_launcher_sai2_backgrounds.xml
```

If the default private ICO is absent, `-PtargetApp=sai2` logs a warning and
keeps the inherited icon. An explicitly passed `-PlauncherIconIco` that does
not exist is a hard configuration error.

## GitHub Actions

The private ICO cannot be committed, so CI treats it as an optional private
asset in the same release as the LPK baseline. Upload the local ICO as asset
`sai-icon.ico` (the local file is
`private/sai2-alpha-20261221/sai-icon.ico`, SHA-256
`16bdb6b4e6027acb6759fb41c42bc7eebd1aa266e8af07cb0f096503701c7462`).
The existing `SAI2_LPK_BASELINE_REPO/TAG` and `SAI2_LPK_BASELINE_TOKEN`
configuration lets workflow download it to the expected path. Pin it with
repository variable `SAI2_LAUNCHER_ICON_SHA256` (set it to the hash above).
If the asset or baseline configuration is absent, CI keeps the inherited icon
with an explicit warning; build-time Chinese LPK/localization behavior is
unchanged.

This is a build-time derivation only. R-17/SBOM still prohibit committing
user-supplied SAI artwork or extracted/generated icon payloads; replace or
omit them before any public release.
