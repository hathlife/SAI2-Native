# SAI2-Native LPK Rebuilding

SAI2-Native's `zh-cn` / `zh-tw` packages are **pure-data SLPK dictionaries**,
not Windows `.rc` resources. An LPK binds translations to `.rdata` string
pointer slots in one exact PE build:

```text
SLPK header: magic, version, locale_tag, target_exe_sha256, entry_count, pool_bytes
entries:     { uint32 slot_rva, uint32 string_pool_offset } × entry_count
pool:        UTF-16LE NUL-terminated translations
```

Never change only `target_exe_sha256`: old RVAs can point at unrelated data in
a new Alpha and corrupt `.rdata`. `lpk_patcher.cpp` rejects a mismatched SHA,
which safely disables the old translation but leaves the guest in its native
language.

## Rebind a new PE

`tools/rebind_lpk.py` (Python standard library only) verifies that the source
LPK belongs to `--old-pe`, reads the old slots' source strings, finds aligned
QWORD `.rdata` slots in `--new-pe` pointing at the same source strings, and
writes a new SLPK bound to the new PE SHA with new RVAs.

```bash
python tools/rebind_lpk.py \
  --old-lpk private/lpk-baseline-alpha-20261221/i18n/sai2_zh_cn.lpk \
  --old-pe  private/lpk-baseline-alpha-20261221/sai2.exe \
  --new-pe  private/sai2-alpha-next/extracted/sai2.exe \
  --out     build/lpk/new/sai2_zh_cn.lpk \
  --report  build/lpk/new/sai2_zh_cn.report.json
```

Safety rules:

- A source string with one translation maps to **every** new occurrence with
  the same source text (new build may add references; the meaning is stable).
- A source string with different translations in different contexts (menu,
  tool palette, numeric control, etc.) requires equal old/new occurrence
  counts and maps in address order. The verified 2026.12.06 → 2026.12.21
  transition has 11 such groups; old and new neighboring labels confirm the
  corresponding contexts. A count change raises `ContextMappingError` instead
  of guessing.
- Missing old strings, or fewer new slots for an invariant translation, are
  listed in `unmapped_old`; `--require-all-old` turns that into a failure.
- Only `.rdata` is scanned for slots. Output entries are sorted, duplicate
  output RVAs are rejected, and the new header always carries the new PE hash.

The verified 2026.12.21 rebind transferred `1908` old entries to `1916` new
entries. It covered the 11 context-sensitive groups and 10 additional new
occurrences of already-translated source strings. Two old occurrences have no
safe new slot: `Existing Tools` (source removed) and one `Move` occurrence
(new build has five instead of six). These, plus any newly authored UI string
without an old translation (for example some product/tool labels), remain in
the native language. Rebind is not a new translation service.

Run the synthetic regression suite with:

```bash
python -m unittest tests.test_rebind_lpk -v
```

## Build-time test baseline (R-17)

Extracted translations are internal testing inputs, derived from a locally
supplied localization `userenv.dll`. Per `docs/SBOM.md` and decision R-17:

- never commit `userenv.dll`, extracted `.lpk` payloads, or the LPK PE binary;
- keep baselines in a **private** release/artifact;
- replace them with clean-room authored or explicitly licensed translations
  before a public release, or ship native `en`/`ja` only.

`build/` and `private/` are Git-ignored. The locally generated 2026.12.21
packages are under `build/lpk/new/`; the next baseline archive was made at
`private/sai2-lpk-baseline-20261221.tar.gz`.

### Baseline archive format

`sai2-lpk-baseline.tar.gz` must contain exactly four regular files:

```text
manifest.json
sai2.exe
i18n/sai2_zh_cn.lpk
i18n/sai2_zh_tw.lpk
```

`sai2.exe` is the PE that the two LPKs are bound to; the LPKs' header SHA must
equal its SHA-256. `manifest.json` records:

```json
{
  "schema": 1,
  "label": "alpha-20261221",
  "pe_sha256": "<baseline sai2.exe SHA-256>",
  "files": {
    "sai2.exe": "<same SHA-256>",
    "i18n/sai2_zh_cn.lpk": "<LPK bytes SHA-256>",
    "i18n/sai2_zh_tw.lpk": "<LPK bytes SHA-256>"
  }
}
```

The workflow verifies the archive hash when pinned, validates the manifest
and all member hashes, and checks both LPK headers against the baseline PE.
If the target PE hash equals the baseline hash it reuses the packages. If the
target is a newer Alpha it invokes `rebind_lpk.py` for both locales and writes
reports into `build/lpk/current/`.

### GitHub Actions configuration

Upload the archive to a private release, then set:

| Kind | Name | Value |
|---|---|---|
| Repository variable | `SAI2_LPK_BASELINE_REPO` | owner/repo containing the private release |
| Repository variable | `SAI2_LPK_BASELINE_TAG` | release tag whose asset is `sai2-lpk-baseline.tar.gz` |
| Repository variable | `SAI2_LPK_BASELINE_SHA256` | SHA-256 of the uploaded archive |
| Repository secret | `SAI2_LPK_BASELINE_TOKEN` | token allowed to read that release |

The current local archive SHA-256 is
`4a4c1e16e8f3c5cd5e8afd47410bce3332685623f07ceced744e29b9689ce272`.
After a new Alpha has been built and validated on device, publish its new
packages plus its PE as the next baseline and update the tag/hash variables.

Without the three variables/secret, the workflow still builds an APK but does
not bundle Chinese LPKs. `LocaleShellController` then resolves a requested
`zh-cn`/`zh-tw` to native `ja` when the corresponding asset is absent, so the
HUD and guest no longer advertise different languages.

## Device validation

For 2026.12.21 the rebuilt APK was installed over the previous version and
launched with saved `ui_locale=zh-cn`. Logcat reported
`nativeInitRuntime: runtime=ok ... locale=zh-cn` and the matched new profile;
the HUD, SAI File/Edit/Canvas menus and recovery dialog rendered in Chinese.
The sandbox refreshes read-only `/profiles/`, `/i18n/` and bundled `*.exe`
assets on each launch, so an overwrite install picks up the new PE and LPKs.
Keep user-editable `init/` on its create-if-missing policy.
