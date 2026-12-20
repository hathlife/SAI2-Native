# Unified local P0 workflow entrypoint for SAI2-Native (Windows x64 host -> Android ARM64 target).
# Compatible with PowerShell 7 (pwsh) and Windows PowerShell 5.1.
#
# Examples:
#   powershell -File scripts/p0-workflow.ps1 -Action doctor
#   powershell -File scripts/p0-workflow.ps1 -Action android-kotlin -Offline
#   powershell -File scripts/p0-workflow.ps1 -Action p0-probe-build
#   powershell -File scripts/p0-workflow.ps1 -Action verify-simd
#   powershell -File scripts/p0-workflow.ps1 -Action disasm-hotspot -Binary build/bench_sai2_arm64 -Symbol f_00001000
#   powershell -File scripts/p0-workflow.ps1 -Action symbolize -LogFile crash.txt -SymDir build/symbols/arm64-v8a -PeDir build

[CmdletBinding()]
param(
    [ValidateSet('doctor', 'android-kotlin', 'p0-probe-build', 'verify-simd', 'disasm-hotspot', 'symbolize')]
    [string]$Action = 'doctor',
    [switch]$Offline,
    [switch]$FastPmulhrsw,
    [string]$Binary = '',
    [string]$Symbol = '',
    [string]$LogFile = '',
    [string]$SymDir = '',
    [string]$PeDir = ''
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

function Invoke-Doctor {
    $checks = @(
        [PSCustomObject]@{ Component = 'Host OS / Arch'; Required = 'P0'; Status = $(if ($tc.Architecture -eq 'AMD64') { 'READY' } else { 'WARN' }); Detail = "$($tc.OsVersion) [$($tc.Architecture)] / PS $($tc.PowerShellVer)" },
        [PSCustomObject]@{ Component = 'Git Worktree'; Required = 'P0'; Status = $(if ($tc.GitExe) { 'READY' } else { 'MISSING' }); Detail = "$($tc.GitBranch) @ $($tc.GitSha)" },
        [PSCustomObject]@{ Component = 'Python 3'; Required = 'P0'; Status = $(if ($tc.PythonExe) { 'READY' } else { 'MISSING' }); Detail = $(if ($tc.PythonExe) { (Get-ToolVersionLine $tc.PythonExe @('--version')) } else { 'Install Python 3.11+' }) },
        [PSCustomObject]@{ Component = 'Python capstone'; Required = 'P0'; Status = $(if ($tc.PythonModules['capstone']) { 'READY' } else { 'MISSING' }); Detail = $(if ($tc.PythonModules['capstone']) { 'import ok' } else { 'pip install capstone' }) },
        [PSCustomObject]@{ Component = 'Python pefile'; Required = 'P0'; Status = $(if ($tc.PythonModules['pefile']) { 'READY' } else { 'MISSING' }); Detail = $(if ($tc.PythonModules['pefile']) { 'import ok' } else { 'pip install pefile (needed for symbolize_crash & PE lifter)' }) },
        [PSCustomObject]@{ Component = 'Python unicorn'; Required = 'Optional (oracle)'; Status = $(if ($tc.PythonModules['unicorn']) { 'READY' } else { 'OPTIONAL' }); Detail = $(if ($tc.PythonModules['unicorn']) { 'import ok' } else { 'pip install unicorn (CPU instruction oracle)' }) },
        [PSCustomObject]@{ Component = 'LLVM-MinGW x64'; Required = 'P0 (WP0.4 / Wine PE)'; Status = $(if ($tc.X64Clang) { 'READY' } else { 'MISSING' }); Detail = $(if ($tc.X64Clang) { (Get-ToolVersionLine $tc.X64Clang @('--version')) } else { 'Set LLVM_MINGW_ROOT or scripts/toolchain.local.psd1' }) },
        [PSCustomObject]@{ Component = 'Android SDK'; Required = 'P0'; Status = $(if ($tc.AndroidSdkRoot) { 'READY' } else { 'MISSING' }); Detail = $(if ($tc.AndroidSdkRoot) { "platforms: $($tc.SdkPlatforms -join ', ')" } else { 'Set ANDROID_HOME' }) },
        [PSCustomObject]@{ Component = 'Android NDK ARM64'; Required = 'P0'; Status = $(if ($tc.ArmClang) { 'READY' } else { 'MISSING' }); Detail = $(if ($tc.ArmClang) { (Get-ToolVersionLine $tc.ArmClang @('--version')) } else { 'Set ANDROID_NDK_HOME' }) },
        [PSCustomObject]@{ Component = 'NDK LLVM Tools'; Required = 'P0'; Status = $(if ($tc.LlvmObjdump -and $tc.LlvmStrip -and $tc.LlvmSymbolizer) { 'READY' } else { 'MISSING' }); Detail = "objdump=$([bool]$tc.LlvmObjdump) strip=$([bool]$tc.LlvmStrip) symbolizer=$([bool]$tc.LlvmSymbolizer)" },
        [PSCustomObject]@{ Component = 'Gradle + JDK'; Required = 'P0 (Kotlin shell)'; Status = $(if ($tc.GradleBat -and $tc.JavaExe) { 'READY' } else { 'MISSING' }); Detail = $(if ($tc.GradleBat -and $tc.JavaExe) { (Get-ToolVersionLine $tc.JavaExe @('-version')) } else { 'Set GRADLE_HOME and JAVA_HOME (JDK 17-21)' }) },
        [PSCustomObject]@{ Component = 'CMake'; Required = 'P0'; Status = $(if ($tc.CmakeExe) { 'READY' } else { 'MISSING' }); Detail = $(if ($tc.CmakeExe) { (Get-ToolVersionLine $tc.CmakeExe @('--version')) } else { 'Install CMake 3.22+' }) },
        [PSCustomObject]@{ Component = 'Ninja'; Required = 'P0 (WP0.1 / WP4.4)'; Status = $(if ($tc.NinjaExe) { 'READY' } else { 'MISSING' }); Detail = $(if ($tc.NinjaExe) { (Get-ToolVersionLine $tc.NinjaExe @('--version')) } else { 'Install ninja.exe into PATH or tools\ninja\' }) },
        [PSCustomObject]@{ Component = 'ccache'; Required = 'Optional (P0/P4)'; Status = $(if ($tc.CcacheExe) { 'READY' } else { 'OPTIONAL' }); Detail = $(if ($tc.CcacheExe) { (Get-ToolVersionLine $tc.CcacheExe @('--version')) } else { 'Install ccache.exe for fast incremental rebuilds' }) },
        [PSCustomObject]@{ Component = 'adb'; Required = 'P0 (device gate)'; Status = $(if ($tc.AdbExe) { 'READY' } else { 'MISSING' }); Detail = $(if ($tc.AdbExe) { (Get-ToolVersionLine $tc.AdbExe @('version')) } else { 'Missing platform-tools\adb.exe' }) }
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

    $gradleArgs = @('-p', $androidDir, ':app:compileClassicDebugKotlin', ':app:compileSteamDebugKotlin', '--no-daemon')
    if ($Offline) { $gradleArgs += '--offline' }
    Invoke-Checked -FilePath $tc.GradleBat -Arguments $gradleArgs -Label 'Gradle Kotlin compile (classic + steam)'

    if ($tc.JavapExe) {
        $mainClass = Join-Path $androidDir 'app\build\tmp\kotlin-classes\classicDebug\org\ra3native\MainActivity.class'
        if (Test-Path -LiteralPath $mainClass) {
            Write-Host "[RUN ] Verifying MainActivity JNI signatures via javap" -ForegroundColor Cyan
            $sig = (& $tc.JavapExe -p $mainClass) -join "`n"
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

    $benchSrc = Join-Path $tc.RepoRoot 'tests\x64\bench_sai2_blend.c'
    $benchExe = Join-Path $outDir 'bench_sai2_blend.exe'
    $benchFlags = @(
        '-O2', '-msse4.2', '-mno-avx', '-fno-builtin', '-fno-unroll-loops',
        '-nostdlib', '-Wl,-e,bench_entry', '-Wl,--image-base,0x140000000',
        $benchSrc, '-lkernel32', '-o', $benchExe
    )
    Invoke-Checked -FilePath $tc.X64Clang -Arguments $benchFlags -Label 'Compile x64 bench_sai2_blend.exe (LLVM-MinGW)'

    Write-Host "[RUN ] Execute native Windows x64 golden benchmark" -ForegroundColor Cyan
    $goldenOut = & $benchExe
    if ($LASTEXITCODE -ne 0) { throw "Golden run failed ($LASTEXITCODE)" }
    $goldenOut | ForEach-Object { Write-Host "  $_" }

    $lifter = Join-Path $tc.RepoRoot 'tools\lifter_x64.py'
    Invoke-Checked -FilePath $tc.PythonExe -Arguments @($lifter, '--inspect-only', '--input', $benchExe) -Label 'Inspect bench_sai2_blend.exe via lifter_x64.py'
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
    Invoke-Checked -FilePath $tc.PythonExe -Arguments @(
        $script, '--log', $LogFile, '--sym-dir', $SymDir, '--pe-dir', $PeDir, '--llvm-symbolizer', $tc.LlvmSymbolizer
    ) -Label 'Symbolize ARM64 crash log to x64 RVA / Wine source'
}

switch ($Action) {
    'doctor'         { Invoke-Doctor }
    'android-kotlin' { Invoke-AndroidKotlinCheck }
    'p0-probe-build' { Invoke-P0ProbeBuild }
    'verify-simd'    { Invoke-VerifySimd }
    'disasm-hotspot' { Invoke-DisasmHotspot }
    'symbolize'      { Invoke-Symbolize }
}
