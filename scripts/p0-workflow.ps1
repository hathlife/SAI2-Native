# Unified local P0 workflow entrypoint for SAI2-Native (Windows x64 host -> Android ARM64 target).
# Compatible with PowerShell 7 (pwsh) and Windows PowerShell 5.1.
#
# Examples:
#   powershell -File scripts/p0-workflow.ps1 -Action doctor
#   powershell -File scripts/p0-workflow.ps1 -Action resolve-app-meta -TargetApp sai2 -PeFile <path-to-sai2.exe>
#   powershell -File scripts/p0-workflow.ps1 -Action android-kotlin -Offline
#   powershell -File scripts/p0-workflow.ps1 -Action android-kotlin -TargetApp sai2 -PeFile <path-to-sai2.exe> -Offline
#   powershell -File scripts/p0-workflow.ps1 -Action build-debug-apk -TargetApp sai2 -Offline
#   powershell -File scripts/p0-workflow.ps1 -Action p0-probe-build
#   powershell -File scripts/p0-workflow.ps1 -Action verify-simd
#   powershell -File scripts/p0-workflow.ps1 -Action disasm-hotspot -Binary build/bench_sai2_arm64 -Symbol f_00001000
#   powershell -File scripts/p0-workflow.ps1 -Action symbolize -LogFile crash.txt -SymDir build/symbols/arm64-v8a -PeDir build

[CmdletBinding()]
param(
    [ValidateSet('doctor', 'resolve-app-meta', 'android-kotlin', 'build-debug-apk', 'p0-probe-build', 'verify-simd', 'verify-eh', 'disasm-hotspot', 'symbolize')]
    [string]$Action = 'doctor',
    [switch]$Offline,
    [switch]$FastPmulhrsw,
    [string]$TargetApp = '',
    [string]$PeFile = '',
    [string]$Binary = '',
    [string]$Symbol = '',
    [string]$LogFile = '',
    [string]$SymDir = '',
    [string]$PeDir = '',
    [string]$MetaDir = '',
    [string]$PdbDir = '',
    [string]$JsonOut = ''
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

. (Join-Path $PSScriptRoot 'toolchain.ps1')
$tc = Resolve-Sai2Toolchain

function Invoke-Checked {
    param(
        [string]$FilePath,
        [string[]]$Arguments,
        [string]$Label
    )
    Write-Host "[RUN ] $Label" -ForegroundColor Cyan
    & $FilePath @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "$Label failed with exit code $LASTEXITCODE"
    }
}

function Resolve-TargetAppMeta {
    param(
        [string]$AppName,
        [string]$OverridePePath
    )
    if (-not $tc.PythonExe) { throw 'Python 3 not found.' }
    $manifestPath = Join-Path $tc.RepoRoot ("apps\{0}\manifest.json" -f $AppName)
    if (-not (Test-Path -LiteralPath $manifestPath)) {
        throw "App manifest not found: $manifestPath"
    }
    $resolvedPe = if (-not [string]::IsNullOrWhiteSpace($OverridePePath)) {
        $OverridePePath
    } else {
        $tc.TargetPeFile
    }
    $script = Join-Path $tc.RepoRoot 'tools\pe_version.py'
    $pyArgs = @($script, '--manifest', $manifestPath)
    if (-not [string]::IsNullOrWhiteSpace($resolvedPe)) {
        $pyArgs += @('--pe', $resolvedPe)
    }
    if (-not [string]::IsNullOrWhiteSpace($tc.GitSha) -and $tc.GitSha -ne 'unknown') {
        $pyArgs += @('--commit-sha', $tc.GitSha)
    }
    $jsonText = (& $tc.PythonExe @pyArgs) -join "`n"
    if ($LASTEXITCODE -ne 0) {
        throw "pe_version.py failed with exit code $LASTEXITCODE"
    }
    return ($jsonText | ConvertFrom-Json)
}

function Invoke-Doctor {
    $checks = @(
        [PSCustomObject]@{ Component = 'Host OS / Arch'; Required = 'P0'; Status = $(if ($tc.Architecture -eq 'AMD64') { 'READY' } else { 'WARN' }); Detail = "$($tc.OsVersion) [$($tc.Architecture)] / PS $($tc.PowerShellVer)" },
        [PSCustomObject]@{ Component = 'Git Worktree'; Required = 'P0'; Status = $(if ($tc.GitExe) { 'READY' } else { 'MISSING' }); Detail = "$($tc.GitBranch) @ $($tc.GitSha)" },
        [PSCustomObject]@{ Component = 'Python 3'; Required = 'P0'; Status = $(if ($tc.PythonExe) { 'READY' } else { 'MISSING' }); Detail = $(if ($tc.PythonExe) { (Get-ToolVersionLine $tc.PythonExe @('--version')) } else { 'Install Python 3.11+' }) },
        [PSCustomObject]@{ Component = 'Python capstone'; Required = 'P0'; Status = $(if ($tc.PythonModules['capstone']) { 'READY' } else { 'MISSING' }); Detail = $(if ($tc.PythonModules['capstone']) { 'import ok' } else { 'pip install capstone' }) },
        [PSCustomObject]@{ Component = 'Python pefile'; Required = 'Optional (stdlib fallback)'; Status = $(if ($tc.PythonModules['pefile']) { 'READY' } else { 'OPTIONAL' }); Detail = $(if ($tc.PythonModules['pefile']) { 'import ok' } else { 'pip install pefile (pe_version/lifter inspect use stdlib; needed for full symbolize_crash)' }) },
        [PSCustomObject]@{ Component = 'Python unicorn'; Required = 'Optional (oracle)'; Status = $(if ($tc.PythonModules['unicorn']) { 'READY' } else { 'OPTIONAL' }); Detail = $(if ($tc.PythonModules['unicorn']) { 'import ok' } else { 'pip install unicorn (CPU instruction oracle)' }) },
        [PSCustomObject]@{ Component = 'LLVM-MinGW x64'; Required = 'P0 (WP0.4 / Wine PE)'; Status = $(if ($tc.X64Clang) { 'READY' } else { 'MISSING' }); Detail = $(if ($tc.X64Clang) { (Get-ToolVersionLine $tc.X64Clang @('--version')) } else { 'Set LLVM_MINGW_ROOT or scripts/toolchain.local.psd1' }) },
        [PSCustomObject]@{ Component = 'Android SDK'; Required = 'P0'; Status = $(if ($tc.AndroidSdkRoot) { 'READY' } else { 'MISSING' }); Detail = $(if ($tc.AndroidSdkRoot) { "platforms: $($tc.SdkPlatforms -join ', ')" } else { 'Set ANDROID_HOME' }) },
        [PSCustomObject]@{ Component = 'Android NDK ARM64'; Required = 'P0'; Status = $(if ($tc.ArmClang) { 'READY' } else { 'MISSING' }); Detail = $(if ($tc.ArmClang) { (Get-ToolVersionLine $tc.ArmClang @('--version')) } else { 'Set ANDROID_NDK_HOME' }) },
        [PSCustomObject]@{ Component = 'NDK LLVM Tools'; Required = 'P0'; Status = $(if ($tc.LlvmObjdump -and $tc.LlvmStrip -and $tc.LlvmSymbolizer) { 'READY' } else { 'MISSING' }); Detail = "objdump=$([bool]$tc.LlvmObjdump) strip=$([bool]$tc.LlvmStrip) symbolizer=$([bool]$tc.LlvmSymbolizer)" },
        [PSCustomObject]@{ Component = 'Gradle + JDK'; Required = 'P0 (Kotlin shell)'; Status = $(if ($tc.GradleBat -and $tc.JavaExe) { 'READY' } else { 'MISSING' }); Detail = $(if ($tc.GradleBat -and $tc.JavaExe) { (Get-ToolVersionLine $tc.JavaExe @('-version')) } else { 'Set GRADLE_HOME and JAVA_HOME (JDK 17-21)' }) },
        [PSCustomObject]@{ Component = 'CMake'; Required = 'P0'; Status = $(if ($tc.CmakeExe) { 'READY' } else { 'MISSING' }); Detail = $(if ($tc.CmakeExe) { (Get-ToolVersionLine $tc.CmakeExe @('--version')) } else { 'Install CMake 3.22+' }) },
        [PSCustomObject]@{ Component = 'Ninja'; Required = 'P0 (WP0.1 / WP4.4)'; Status = $(if ($tc.NinjaExe) { 'READY' } else { 'MISSING' }); Detail = $(if ($tc.NinjaExe) { (Get-ToolVersionLine $tc.NinjaExe @('--version')) } else { 'Install ninja.exe into PATH or tools\ninja\' }) },
        [PSCustomObject]@{ Component = 'ccache'; Required = 'Optional (P0/P4)'; Status = $(if ($tc.CcacheExe) { 'READY' } else { 'OPTIONAL' }); Detail = $(if ($tc.CcacheExe) { (Get-ToolVersionLine $tc.CcacheExe @('--version')) } else { 'Install ccache.exe for fast incremental rebuilds' }) },
        [PSCustomObject]@{ Component = 'adb'; Required = 'P0 (device gate)'; Status = $(if ($tc.AdbExe) { 'READY' } else { 'MISSING' }); Detail = $(if ($tc.AdbExe) { (Get-ToolVersionLine $tc.AdbExe @('version')) } else { 'Missing platform-tools\adb.exe' }) },
        [PSCustomObject]@{ Component = 'Wine Source'; Required = 'P0/D-03 (Wine PE)'; Status = $(if ($tc.WineSrcDir -and $tc.WineGitRef -eq 'wine-12.0-rc3') { 'READY' } elseif ($tc.WineSrcDir) { 'WARN' } else { 'MISSING' }); Detail = $(if ($tc.WineSrcDir) { "$($tc.WineGitRef) @ $($tc.WineGitSha) (expected wine-12.0-rc3)" } else { 'Shallow-clone wine-mirror/wine tag wine-12.0-rc3 to ..\wine or set WINE_SRC_DIR' }) }
    )

    Write-Host "=== SAI2-Native P0 Windows x64 Toolchain Preflight ===" -ForegroundColor Yellow
    $checks | Format-Table -AutoSize

    $outDir = Join-Path $tc.RepoRoot 'build\p0'
    New-Item -ItemType Directory -Path $outDir -Force | Out-Null
    $reportPath = Join-Path $outDir 'env-report.json'
    $report = [ordered]@{
        generated_utc = (Get-Date).ToUniversalTime().ToString('o')
        host_profile  = $tc.HostProfile
        os_version    = $tc.OsVersion
        arch          = $tc.Architecture
        powershell    = $tc.PowerShellVer
        git_branch    = $tc.GitBranch
        git_sha       = $tc.GitSha
        sdk_platforms = $tc.SdkPlatforms
        python_mods   = $tc.PythonModules
        checks        = $checks
    }
    $report | ConvertTo-Json -Depth 5 | Set-Content -Path $reportPath -Encoding UTF8
    Write-Host "[OK  ] Environment report written to $reportPath" -ForegroundColor Green

    $missingReq = @($checks | Where-Object { $_.Status -eq 'MISSING' })
    if ($missingReq.Count -gt 0) {
        Write-Host "[INFO] $($missingReq.Count) required P0 tool(s) still missing (see table above)." -ForegroundColor Yellow
    }
}

function Invoke-ResolveAppMeta {
    $app = if ([string]::IsNullOrWhiteSpace($TargetApp)) { 'sai2' } else { $TargetApp }
    $meta = Resolve-TargetAppMeta -AppName $app -OverridePePath $PeFile
    Write-Host "=== Resolved App Metadata ($app) ===" -ForegroundColor Yellow
    $meta | ConvertTo-Json -Depth 6 | Write-Host
}

function Invoke-AndroidKotlinCheck {
    if (-not $tc.GradleBat) { throw 'Gradle not found. Set GRADLE_HOME or scripts/toolchain.local.psd1.' }
    if (-not $tc.AndroidSdkRoot) { throw 'Android SDK not found. Set ANDROID_HOME.' }

    $androidDir = Join-Path $tc.RepoRoot 'android'
    $javaFiles = @(Get-ChildItem -LiteralPath (Join-Path $androidDir 'app\src\main') -Recurse -Filter '*.java' -ErrorAction SilentlyContinue)
    if ($javaFiles.Count -gt 0) {
        throw "Found $($javaFiles.Count) legacy .java file(s) under android/app/src/main."
    }

    $env:ANDROID_HOME = $tc.AndroidSdkRoot
    $env:ANDROID_SDK_ROOT = $tc.AndroidSdkRoot
    if ($tc.GradleUserHome) { $env:GRADLE_USER_HOME = $tc.GradleUserHome }
    if ($tc.JavaHome) { $env:JAVA_HOME = $tc.JavaHome }

    $gradleArgs = New-Object System.Collections.Generic.List[string]
    $gradleArgs.Add('-p')
    $gradleArgs.Add($androidDir)

    $checkMainClass = ''
    if (-not [string]::IsNullOrWhiteSpace($TargetApp)) {
        $meta = Resolve-TargetAppMeta -AppName $TargetApp -OverridePePath $PeFile
        Write-Host "[META] targetApp=$TargetApp applicationId=$($meta.applicationId) versionName=$($meta.versionName) versionCode=$($meta.versionCode) source=$($meta.versionSource)" -ForegroundColor Green
        $gradleArgs.Add("-PtargetApp=$TargetApp")
        $gradleArgs.Add("-PversionName=$($meta.versionName)")
        $gradleArgs.Add("-PversionCode=$($meta.versionCode)")
        if (-not [string]::IsNullOrWhiteSpace($tc.GitSha) -and $tc.GitSha -ne 'unknown') {
            $gradleArgs.Add("-PbuildId=$($tc.GitSha)")
        }
        $gradleArgs.Add(':app:processDebugMainManifest')
        $gradleArgs.Add(':app:compileDebugKotlin')
        $checkMainClass = Join-Path $androidDir 'app\build\tmp\kotlin-classes\debug\org\ra3native\MainActivity.class'
        $label = "Gradle Kotlin + Manifest check (targetApp=$TargetApp)"
    } else {
        $gradleArgs.Add(':app:compileClassicDebugKotlin')
        $gradleArgs.Add(':app:compileSteamDebugKotlin')
        $checkMainClass = Join-Path $androidDir 'app\build\tmp\kotlin-classes\classicDebug\org\ra3native\MainActivity.class'
        $label = 'Gradle Kotlin compile (classic + steam)'
    }

    $gradleArgs.Add('--no-daemon')
    if ($Offline) { $gradleArgs.Add('--offline') }
    Invoke-Checked -FilePath $tc.GradleBat -Arguments ($gradleArgs.ToArray()) -Label $label

    if ($tc.JavapExe -and (Test-Path -LiteralPath $checkMainClass)) {
        Write-Host "[RUN ] Verifying MainActivity JNI signatures via javap" -ForegroundColor Cyan
        $sig = (& $tc.JavapExe -p $checkMainClass) -join "`n"
        foreach ($expected in @(
            'static final native void nativeChar(int)',
            'static final native void nativeKey(int, boolean)',
            'static final native void nativeViewSize(int, int)',
            'public final void toggleKeyboard()',
            'public final void haptic()'
        )) {
            if ($sig -notlike "*$expected*") {
                throw "MainActivity JNI contract mismatch: missing '$expected'"
            }
        }
        Write-Host "[OK  ] All 5 JNI signatures verified on org.ra3native.MainActivity." -ForegroundColor Green
    }
}

function Invoke-P0ProbeBuild {
    if (-not $tc.ArmClang) { throw 'Android NDK ARM64 clang++ not found. Set ANDROID_NDK_HOME.' }
    $outDir = Join-Path $tc.RepoRoot 'build\p0'
    New-Item -ItemType Directory -Path $outDir -Force | Out-Null
    $src = Join-Path $tc.RepoRoot 'runtime\src\p0_constraints_probe.cpp'
    $inc = Join-Path $tc.RepoRoot 'runtime\include'
    $outBin = Join-Path $outDir 'p0_constraints_probe_arm64'

    $args = @(
        '-O2', '-std=c++20', '-march=armv8-a+crc', '-Wall', '-Wextra',
        "-I$inc", $src, '-pthread', '-o', $outBin
    )
    Invoke-Checked -FilePath $tc.ArmClang -Arguments $args -Label 'NDK ARM64 cross-compile WP0.2 constraints probe'
    Write-Host "[OK  ] Built $outBin" -ForegroundColor Green
}

function Invoke-VerifySimd {
    if (-not $tc.X64Clang) { throw 'LLVM-MinGW x86_64-w64-mingw32-clang.exe not found. Configure LLVM_MINGW_ROOT first (WP0.1/WP0.4).' }
    if (-not $tc.PythonExe) { throw 'Python 3 not found.' }

    $outDir = Join-Path $tc.RepoRoot 'build\p0'
    New-Item -ItemType Directory -Path $outDir -Force | Out-Null

    # 1. Compile and run Tier-1 Bits 0..7 semantics & SAI 2 16-bit fixed-point SIMD traps
    $tier1Src = Join-Path $tc.RepoRoot 'tests\tier1_semantics.c'
    $tier1Exe = Join-Path $outDir 'tier1_semantics.exe'
    $tier1Flags = @(
        '-O2', '-msse4.2', '-mno-avx', '-fno-builtin',
        '-nostdlib', '-Wl,-e,tier1_entry', '-Wl,--image-base,0x140000000',
        $tier1Src, '-lkernel32', '-o', $tier1Exe
    )
    Invoke-Checked -FilePath $tc.X64Clang -Arguments $tier1Flags -Label 'Compile x64 tier1_semantics.exe (LLVM-MinGW UCRT)'

    Write-Host "[RUN ] Execute native Windows x64 tier1_semantics.exe (Bits 0..7 gate)" -ForegroundColor Cyan
    & $tier1Exe
    $tier1Exit = $LASTEXITCODE
    if ($tier1Exit -ne 0) { throw "tier1_semantics.exe failed with fail_mask=0x$($tier1Exit.ToString('X'))" }
    Write-Host "[OK  ] tier1_semantics.exe exited 0 (Bits 0..7 all passed)" -ForegroundColor Green

    # 2. Compile and run SAI 2 16-bit Q15 Alpha blend throughput & pixel hash benchmark
    $benchSrc = Join-Path $tc.RepoRoot 'tests\bench_sai2_blend.c'
    $benchExe = Join-Path $outDir 'bench_sai2_blend.exe'
    $benchFlags = @(
        '-O2', '-msse4.2', '-mno-avx', '-fno-builtin', '-fno-unroll-loops',
        '-nostdlib', '-Wl,-e,bench_entry', '-Wl,--image-base,0x140000000',
        $benchSrc, '-lkernel32', '-o', $benchExe
    )
    Invoke-Checked -FilePath $tc.X64Clang -Arguments $benchFlags -Label 'Compile x64 bench_sai2_blend.exe (LLVM-MinGW UCRT)'

    Write-Host "[RUN ] Execute native Windows x64 golden benchmark (3 runs)" -ForegroundColor Cyan
    $runs = @()
    $goldenHash = ''
    for ($r = 1; $r -le 3; $r++) {
        $line = (& $benchExe) -join ''
        if ($LASTEXITCODE -ne 0) { throw "Golden benchmark run #$r failed ($LASTEXITCODE)" }
        Write-Host "  run #$r : $line"
        $elapsedMs = if ($line -match 'elapsed_ms=(\d+)') { [int]$Matches[1] } else { 0 }
        $mpix = if ($line -match 'throughput=(\d+)') { [int]$Matches[1] } else { 0 }
        $mbps = if ($line -match 'bw=(\d+)') { [int]$Matches[1] } else { 0 }
        $hash = if ($line -match 'hash=(0x[0-9A-Fa-f]+)') { $Matches[1] } else { '' }
        if ($goldenHash -and $hash -ne $goldenHash) {
            throw "Non-deterministic pixel hash across runs: $goldenHash vs $hash"
        }
        $goldenHash = $hash
        $runs += [ordered]@{
            run           = $r
            elapsed_ms    = $elapsedMs
            mpixels_per_s = $mpix
            mb_per_s      = $mbps
            pixel_hash    = $hash
        }
    }

    $lifter = Join-Path $tc.RepoRoot 'tools\lifter_x64.py'
    $tier1Inspect = ((& $tc.PythonExe $lifter --inspect-only --input $tier1Exe) -join "`n") | ConvertFrom-Json
    if ($LASTEXITCODE -ne 0) { throw "lifter_x64 inspect failed for tier1_semantics.exe" }
    $benchInspect = ((& $tc.PythonExe $lifter --inspect-only --input $benchExe) -join "`n") | ConvertFrom-Json
    if ($LASTEXITCODE -ne 0) { throw "lifter_x64 inspect failed for bench_sai2_blend.exe" }

    # 3. Archive sanitized windows-native golden baseline (no local absolute paths)
    $baseDir = Join-Path $tc.RepoRoot 'tests\x64\baselines\windows-native'
    New-Item -ItemType Directory -Path $baseDir -Force | Out-Null
    $baseFile = Join-Path $baseDir 'wp04-golden.json'
    $sortedMpix = @($runs | ForEach-Object { $_.mpixels_per_s } | Sort-Object)
    $sortedMs = @($runs | ForEach-Object { $_.elapsed_ms } | Sort-Object)
    $baseline = [ordered]@{
        schema_version  = 1
        host_profile    = 'windows-native'
        generated_utc   = (Get-Date).ToUniversalTime().ToString('o')
        git_branch      = $tc.GitBranch
        git_sha         = $tc.GitSha
        os_version      = $tc.OsVersion
        arch            = $tc.Architecture
        compiler        = (Get-ToolVersionLine $tc.X64Clang @('--version'))
        tier1_semantics = [ordered]@{
            exit_code               = $tier1Exit
            image_base              = $tier1Inspect.image_base
            entry_rva               = $tier1Inspect.entry_rva
            low39_image_base_ok     = $tier1Inspect.low39_image_base_ok
            pdata_runtime_functions = $tier1Inspect.pdata_runtime_functions
            imported_dlls           = $tier1Inspect.imported_dlls
        }
        bench_sai2_blend = [ordered]@{
            canvas                  = '2048x2048 BGRA8 x 64 iters (268.4 MPixels)'
            golden_pixel_hash       = $goldenHash
            median_elapsed_ms       = $sortedMs[1]
            median_mpixels_per_s    = $sortedMpix[1]
            runs                    = $runs
            image_base              = $benchInspect.image_base
            entry_rva               = $benchInspect.entry_rva
            low39_image_base_ok     = $benchInspect.low39_image_base_ok
            pdata_runtime_functions = $benchInspect.pdata_runtime_functions
            imported_dlls           = $benchInspect.imported_dlls
        }
    }
    $baseline | ConvertTo-Json -Depth 6 | Set-Content -Path $baseFile -Encoding UTF8
    Write-Host "[OK  ] Golden baseline archived to tests/x64/baselines/windows-native/wp04-golden.json (hash=$goldenHash)" -ForegroundColor Green
}

function Invoke-VerifyEh {
    if (-not $tc.X64Clang) { throw 'LLVM-MinGW x86_64-w64-mingw32-clang.exe not found.' }
    if (-not $tc.PythonExe) { throw 'Python 3 not found.' }

    $x64ClangPp = Join-Path (Split-Path -Parent $tc.X64Clang) 'x86_64-w64-mingw32-clang++.exe'
    if (-not (Test-Path -LiteralPath $x64ClangPp)) { throw "x86_64-w64-mingw32-clang++.exe not found beside $($tc.X64Clang)" }

    $outDir = Join-Path $tc.RepoRoot 'build\p1'
    New-Item -ItemType Directory -Path $outDir -Force | Out-Null

    $sehSrc = Join-Path $tc.RepoRoot 'tests\eh_seh_ref.c'
    $sehExe = Join-Path $outDir 'eh_seh_ref.exe'
    Invoke-Checked -FilePath $tc.X64Clang -Arguments @('-O2', '-fms-extensions', $sehSrc, '-o', $sehExe) -Label 'Compile x64 eh_seh_ref.exe (EH-1/2/5)'

    Write-Host "[RUN ] Execute native Windows x64 eh_seh_ref.exe" -ForegroundColor Cyan
    $sehOut = & $sehExe
    $sehRc = $LASTEXITCODE
    $sehOut | ForEach-Object { Write-Host "  $_" }
    if ($sehRc -ne 0) { throw "eh_seh_ref.exe failed (rc=$sehRc)" }

    $cxxSrc = Join-Path $tc.RepoRoot 'tests\eh_win64_ref.cpp'
    $cxxExe = Join-Path $outDir 'eh_win64_ref.exe'
    Invoke-Checked -FilePath $x64ClangPp -Arguments @('-O2', '-std=c++20', '-static', $cxxSrc, '-o', $cxxExe) -Label 'Compile x64 eh_win64_ref.exe (EH-3/4)'

    Write-Host "[RUN ] Execute native Windows x64 eh_win64_ref.exe" -ForegroundColor Cyan
    $cxxOut = & $cxxExe
    $cxxRc = $LASTEXITCODE
    $cxxOut | ForEach-Object { Write-Host "  $_" }
    if ($cxxRc -ne 0) { throw "eh_win64_ref.exe failed (rc=$cxxRc)" }

    $lifter = Join-Path $tc.RepoRoot 'tools\lifter_x64.py'
    $genDir = Join-Path $outDir 'gen_eh_seh_ref'
    $manifestCmake = Join-Path $genDir 'chunk_manifest.cmake'
    $liftOut = ((& $tc.PythonExe $lifter --input $sehExe --out-dir $genDir --emit-line-directives --emit-cmake-manifest $manifestCmake) -join "`n") | ConvertFrom-Json
    if ($LASTEXITCODE -ne 0) { throw 'lifter_x64.py codegen failed for eh_seh_ref.exe' }

    $baseDir = Join-Path $tc.RepoRoot 'tests\x64\baselines\windows-native'
    New-Item -ItemType Directory -Path $baseDir -Force | Out-Null
    $baseFile = Join-Path $baseDir 'wp15-eh-golden.json'
    $report = [ordered]@{
        schema_version  = 1
        host_profile    = 'windows-native'
        generated_utc   = (Get-Date).ToUniversalTime().ToString('o')
        git_branch      = $tc.GitBranch
        git_sha         = $tc.GitSha
        os_version      = $tc.OsVersion
        arch            = $tc.Architecture
        compiler        = (Get-ToolVersionLine $tc.X64Clang @('--version'))
        eh_seh_ref      = [ordered]@{
            exit_code = $sehRc
            lines     = @($sehOut)
        }
        eh_win64_ref    = [ordered]@{
            exit_code = $cxxRc
            lines     = @($cxxOut)
        }
        lifter_eh_check = $liftOut
    }
    $report | ConvertTo-Json -Depth 6 | Set-Content -Path $baseFile -Encoding UTF8
    Write-Host "[OK  ] WP1.5 Windows EH golden baseline archived to tests/x64/baselines/windows-native/wp15-eh-golden.json" -ForegroundColor Green
}

function Invoke-DisasmHotspot {
    if (-not $tc.LlvmObjdump) { throw 'NDK llvm-objdump.exe not found.' }
    if ([string]::IsNullOrWhiteSpace($Binary) -or [string]::IsNullOrWhiteSpace($Symbol)) {
        throw 'Specify -Binary <arm64_elf> and -Symbol <func_symbol>.'
    }
    $out = & $tc.LlvmObjdump -d "--disassemble-symbols=$Symbol" $Binary
    if ($LASTEXITCODE -ne 0) { throw "llvm-objdump failed ($LASTEXITCODE)" }
    $out | ForEach-Object { Write-Host $_ }

    $x0Mem = @($out | Select-String -Pattern '\b(ldr|str)\b.*\[x0\b')
    $vecSpill = @($out | Select-String -Pattern '\b(ldr|str)\s+q[0-9]+.*\[sp\b')
    Write-Host "[CHECK] x0 memory ops = $($x0Mem.Count), vector stack spills = $($vecSpill.Count)" -ForegroundColor Yellow
}

function Invoke-Symbolize {
    if (-not $tc.PythonExe) { throw 'Python 3 not found.' }
    if (-not $tc.LlvmSymbolizer) { throw 'NDK llvm-symbolizer.exe not found.' }
    if ([string]::IsNullOrWhiteSpace($LogFile) -or [string]::IsNullOrWhiteSpace($SymDir) -or [string]::IsNullOrWhiteSpace($PeDir)) {
        throw 'Specify -LogFile <path> -SymDir <unstripped_so_dir> -PeDir <pe_dir>.'
    }
    $script = Join-Path $tc.RepoRoot 'tools\symbolize_crash.py'
    $symArgs = @(
        $script, '--log', $LogFile, '--sym-dir', $SymDir, '--pe-dir', $PeDir,
        '--meta-dir', $(if (-not [string]::IsNullOrWhiteSpace($MetaDir)) { $MetaDir } else { $PeDir }),
        '--llvm-symbolizer', $tc.LlvmSymbolizer
    )
    if (-not [string]::IsNullOrWhiteSpace($PdbDir)) { $symArgs += @('--pdb-dir', $PdbDir) }
    if (-not [string]::IsNullOrWhiteSpace($JsonOut)) { $symArgs += @('--json-out', $JsonOut) }
    Invoke-Checked -FilePath $tc.PythonExe -Arguments $symArgs -Label 'Symbolize ARM64 crash log to x64 RVA / Wine source'
}

function Invoke-BuildDebugApk {
    if (-not $tc.GradleBat) { throw 'Gradle not found. Set GRADLE_HOME or scripts/toolchain.local.psd1.' }
    if (-not $tc.AndroidSdkRoot) { throw 'Android SDK not found. Set ANDROID_HOME.' }
    if (-not $tc.AndroidNdkHome) { throw 'Android NDK not found. Set ANDROID_NDK_HOME.' }
    if (-not $tc.CmakeExe -or -not $tc.NinjaExe) { throw 'CMake and Ninja are required to build arm64-v8a runtime.' }

    $app = if ([string]::IsNullOrWhiteSpace($TargetApp)) { 'sai2' } else { $TargetApp }
    $meta = Resolve-TargetAppMeta -AppName $app -OverridePePath $PeFile
    Write-Host "[META] targetApp=$app applicationId=$($meta.applicationId) versionName=$($meta.versionName) versionCode=$($meta.versionCode)" -ForegroundColor Green

    $nativeBuildDir = Join-Path $tc.RepoRoot 'build\apk-arm64'
    $jniLibsRoot = Join-Path $tc.RepoRoot 'build\apk-jniLibs'
    $jniArm64 = Join-Path $jniLibsRoot 'arm64-v8a'
    $assetsRoot = Join-Path $tc.RepoRoot 'build\apk-assets'
    New-Item -ItemType Directory -Path $jniArm64 -Force | Out-Null

    $env:ANDROID_NDK_HOME = $tc.AndroidNdkHome
    $env:CCACHE_DIR = Join-Path $tc.RepoRoot 'build\apk-ccache'
    $env:CCACHE_SLOPPINESS = 'pch_defines,time_macros,include_file_mtime,include_file_ctime'
    $env:CCACHE_BASEDIR = $tc.RepoRoot

    $hasRealPe = (-not [string]::IsNullOrWhiteSpace($PeFile)) -and (Test-Path -LiteralPath $PeFile)
    $toolchainFile = Join-Path $tc.AndroidNdkHome 'build\cmake\android.toolchain.cmake'
    $cmakeArgs = @(
        '-S', $tc.RepoRoot, '-B', $nativeBuildDir, '-G', 'Ninja',
        "-DCMAKE_TOOLCHAIN_FILE=$toolchainFile",
        "-DCMAKE_MAKE_PROGRAM=$($tc.NinjaExe)",
        "-DPython3_EXECUTABLE=$($tc.PythonExe)",
        '-DANDROID_ABI=arm64-v8a', '-DANDROID_PLATFORM=android-34', '-DANDROID_STL=c++_shared',
        '-DCMAKE_BUILD_TYPE=RelWithDebInfo', "-DTARGET_APP=$app",
        '-DRECOMP_BUILD_CLI=OFF', '-DRECOMP_BUILD_TESTS=OFF', '-DRECOMP_STRIP_APK_SO=ON'
    )
    if ($hasRealPe) {
        $peNorm = ($PeFile -replace '\\', '/')
        $cmakeArgs += "-DRECOMP_EXTRA_PE_MODULES=${app}|${peNorm}"
    }
    Invoke-Checked -FilePath $tc.CmakeExe -Arguments $cmakeArgs -Label "Configure arm64-v8a native runtime ($app)"

    $ninjaTargets = @('recomp_runtime_core')
    if ($hasRealPe) { $ninjaTargets += "recomp_${app}" }
    Invoke-Checked -FilePath $tc.NinjaExe -Arguments (@('-C', $nativeBuildDir) + $ninjaTargets) -Label "Build arm64-v8a native targets ($($ninjaTargets -join ', '))"

    $libcpp = Join-Path $tc.AndroidNdkHome 'toolchains\llvm\prebuilt\windows-x86_64\sysroot\usr\lib\aarch64-linux-android\libc++_shared.so'
    Copy-Item -LiteralPath $libcpp -Destination (Join-Path $jniArm64 'libc++_shared.so') -Force
    Copy-Item -LiteralPath (Join-Path $nativeBuildDir 'librecomp_runtime_core.so') -Destination (Join-Path $jniArm64 'librecomp_runtime_core.so') -Force
    $appAssetDir = Join-Path $assetsRoot $app
    if ($hasRealPe) {
        $modSo = Join-Path $nativeBuildDir "librecomp_${app}.so"
        Copy-Item -LiteralPath $modSo -Destination (Join-Path $jniArm64 "librecomp_${app}.so") -Force
        New-Item -ItemType Directory -Path $appAssetDir -Force | Out-Null
        Copy-Item -LiteralPath $PeFile -Destination (Join-Path $appAssetDir "${app}.exe") -Force
        $peParent = Split-Path -Parent $PeFile
        foreach ($optFile in @('sai2.ini', 'sai2-cn.ini', 'sai2-ja.ini')) {
            $cand = Join-Path $peParent $optFile
            if (Test-Path -LiteralPath $cand) {
                $dstName = if ($optFile -eq 'sai2.ini') { 'sai2.ini' } else { $optFile }
                Copy-Item -LiteralPath $cand -Destination (Join-Path $appAssetDir $dstName) -Force
            }
        }
        $initDir = Join-Path $peParent 'init'
        if (Test-Path -LiteralPath $initDir) {
            Copy-Item -LiteralPath $initDir -Destination $appAssetDir -Recurse -Force
        }
    }
    $hasPrebuiltAssets = $hasRealPe -or
        (Test-Path -LiteralPath (Join-Path $appAssetDir "${app}.exe")) -or
        (Test-Path -LiteralPath (Join-Path $appAssetDir 'i18n'))
    if ($hasPrebuiltAssets) {
        $profilesDir = Join-Path $tc.RepoRoot "apps\$app\profiles"
        if (Test-Path -LiteralPath $profilesDir) {
            New-Item -ItemType Directory -Path $appAssetDir -Force | Out-Null
            Copy-Item -LiteralPath $profilesDir -Destination $appAssetDir -Recurse -Force
        }
    }

    $env:ANDROID_HOME = $tc.AndroidSdkRoot
    $env:ANDROID_SDK_ROOT = $tc.AndroidSdkRoot
    if ($tc.GradleUserHome) { $env:GRADLE_USER_HOME = $tc.GradleUserHome }
    if ($tc.JavaHome) { $env:JAVA_HOME = $tc.JavaHome }

    $androidDir = Join-Path $tc.RepoRoot 'android'
    $gArgs = New-Object System.Collections.Generic.List[string]
    $gArgs.Add('-p'); $gArgs.Add($androidDir)
    $gArgs.Add("-PtargetApp=$app")
    $gArgs.Add("-PversionName=$($meta.versionName)")
    $gArgs.Add("-PversionCode=$($meta.versionCode)")
    if (-not [string]::IsNullOrWhiteSpace($tc.GitSha) -and $tc.GitSha -ne 'unknown') {
        $gArgs.Add("-PbuildId=$($tc.GitSha)")
    }
    $gArgs.Add("-PprebuiltJniLibsDir=$($jniLibsRoot -replace '\\','/')")
    if ($hasPrebuiltAssets) {
        $gArgs.Add("-PprebuiltAssetsDir=$($assetsRoot -replace '\\','/')")
    }
    $gArgs.Add(':app:assembleDebug')
    $gArgs.Add('--no-daemon')
    if ($Offline) { $gArgs.Add('--offline') }
    Invoke-Checked -FilePath $tc.GradleBat -Arguments ($gArgs.ToArray()) -Label "Gradle assembleDebug ($app)"

    $apkPath = Join-Path $androidDir 'app\build\outputs\apk\debug\app-debug.apk'
    if (Test-Path -LiteralPath $apkPath) {
        Write-Host "[OK  ] Signed Debug APK ready: $apkPath ($((Get-Item $apkPath).Length) bytes)" -ForegroundColor Green
    }
}

switch ($Action) {
    'doctor'           { Invoke-Doctor }
    'resolve-app-meta' { Invoke-ResolveAppMeta }
    'android-kotlin'   { Invoke-AndroidKotlinCheck }
    'build-debug-apk'  { Invoke-BuildDebugApk }
    'p0-probe-build'   { Invoke-P0ProbeBuild }
    'verify-simd'      { Invoke-VerifySimd }
    'verify-eh'        { Invoke-VerifyEh }
    'disasm-hotspot'   { Invoke-DisasmHotspot }
    'symbolize'        { Invoke-Symbolize }
}
