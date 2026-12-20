# Shared native Windows x64 toolchain discovery & environment metadata helpers.
# Compatible with both PowerShell 7 (pwsh) and Windows PowerShell 5.1.

Set-StrictMode -Version Latest

function Get-Sai2RepoRoot {
    return (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
}

function Find-FirstExistingPath {
    param([string[]]$Candidates)
    foreach ($c in $Candidates) {
        if (-not [string]::IsNullOrWhiteSpace($c) -and (Test-Path -LiteralPath $c)) {
            return (Resolve-Path -LiteralPath $c).Path
        }
    }
    return $null
}

function Get-CommandPathSafe {
    param([string]$Name)
    $cmd = Get-Command -Name $Name -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($null -ne $cmd) { return $cmd.Source }
    return $null
}

function Get-ToolVersionLine {
    param(
        [string]$Exe,
        [string[]]$Arguments = @('--version')
    )
    if ([string]::IsNullOrWhiteSpace($Exe) -or -not (Test-Path -LiteralPath $Exe)) {
        return $null
    }
    try {
        $prev = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        $out = & $Exe @Arguments 2>&1
        $ErrorActionPreference = $prev
        foreach ($line in $out) {
            $s = "$line".Trim()
            if (-not [string]::IsNullOrWhiteSpace($s)) { return $s }
        }
    } catch {
        return $null
    }
    return $null
}

function Resolve-Sai2Toolchain {
    param([string]$RepoRoot = (Get-Sai2RepoRoot))

    $parentDir = Split-Path -Parent $RepoRoot
    $localCfgPath = Join-Path $PSScriptRoot 'toolchain.local.psd1'
    $cfg = @{}
    if (Test-Path -LiteralPath $localCfgPath) {
        $cfg = Import-PowerShellDataFile -Path $localCfgPath
    }

    $pickCfg = {
        param([string]$Key)
        if ($cfg.ContainsKey($Key) -and -not [string]::IsNullOrWhiteSpace("$($cfg[$Key])")) {
            return "$($cfg[$Key])"
        }
        return $null
    }

    $androidSdk = Find-FirstExistingPath @(
        (& $pickCfg 'AndroidSdkRoot'),
        $env:ANDROID_HOME,
        $env:ANDROID_SDK_ROOT,
        (Join-Path $parentDir 'android-sdk')
    )

    $ndkCandidates = New-Object System.Collections.Generic.List[string]
    $cfgNdk = & $pickCfg 'AndroidNdkHome'
    if ($cfgNdk) { $ndkCandidates.Add($cfgNdk) }
    if ($env:ANDROID_NDK_HOME) { $ndkCandidates.Add($env:ANDROID_NDK_HOME) }
    if ($env:ANDROID_NDK_ROOT) { $ndkCandidates.Add($env:ANDROID_NDK_ROOT) }
    if ($androidSdk -and (Test-Path -LiteralPath (Join-Path $androidSdk 'ndk'))) {
        $ndkDirs = Get-ChildItem -LiteralPath (Join-Path $androidSdk 'ndk') -Directory -ErrorAction SilentlyContinue |
            Sort-Object -Property Name -Descending
        foreach ($d in $ndkDirs) { $ndkCandidates.Add($d.FullName) }
    }
    $androidNdk = Find-FirstExistingPath ($ndkCandidates.ToArray())

    $androidApi = 34
    if ($cfg.ContainsKey('AndroidApi') -and $cfg['AndroidApi']) {
        $androidApi = [int]$cfg['AndroidApi']
    }

    $ndkBin = $null
    if ($androidNdk) {
        $ndkBin = Find-FirstExistingPath @(
            (Join-Path $androidNdk 'toolchains\llvm\prebuilt\windows-x86_64\bin')
        )
    }

    $armClang = if ($ndkBin) {
        Find-FirstExistingPath @(
            (Join-Path $ndkBin "aarch64-linux-android$androidApi-clang++.cmd"),
            (Join-Path $ndkBin 'aarch64-linux-android34-clang++.cmd'),
            (Join-Path $ndkBin 'aarch64-linux-android29-clang++.cmd')
        )
    } else { $null }
    $llvmObjdump = if ($ndkBin) { Find-FirstExistingPath @((Join-Path $ndkBin 'llvm-objdump.exe')) } else { $null }
    $llvmStrip = if ($ndkBin) { Find-FirstExistingPath @((Join-Path $ndkBin 'llvm-strip.exe')) } else { $null }
    $llvmSymbolizer = if ($ndkBin) { Find-FirstExistingPath @((Join-Path $ndkBin 'llvm-symbolizer.exe')) } else { $null }

    $llvmMingwCandidates = New-Object System.Collections.Generic.List[string]
    $cfgMingw = & $pickCfg 'LlvmMingwRoot'
    if ($cfgMingw) { $llvmMingwCandidates.Add($cfgMingw) }
    if ($env:LLVM_MINGW_ROOT) { $llvmMingwCandidates.Add($env:LLVM_MINGW_ROOT) }
    $llvmMingwCandidates.Add((Join-Path $parentDir 'tools\llvm-mingw'))
    if ($env:LOCALAPPDATA) {
        $wgPkgs = Join-Path $env:LOCALAPPDATA 'Microsoft\WinGet\Packages'
        if (Test-Path -LiteralPath $wgPkgs) {
            $wgMingw = Get-ChildItem -LiteralPath $wgPkgs -Directory -Filter 'MartinStorsjo.LLVM-MinGW.UCRT*' -ErrorAction SilentlyContinue |
                Sort-Object -Property Name -Descending
            foreach ($pkg in $wgMingw) {
                $inner = Get-ChildItem -LiteralPath $pkg.FullName -Directory -Filter 'llvm-mingw-*' -ErrorAction SilentlyContinue |
                    Sort-Object -Property Name -Descending
                foreach ($d in $inner) { $llvmMingwCandidates.Add($d.FullName) }
                $llvmMingwCandidates.Add($pkg.FullName)
            }
        }
    }
    $llvmMingwRoot = Find-FirstExistingPath ($llvmMingwCandidates.ToArray())
    $x64Clang = Find-FirstExistingPath @(
        $(if ($llvmMingwRoot) { Join-Path $llvmMingwRoot 'bin\x86_64-w64-mingw32-clang.exe' } else { $null }),
        (Get-CommandPathSafe 'x86_64-w64-mingw32-clang.exe')
    )

    $gradleCandidates = New-Object System.Collections.Generic.List[string]
    $cfgGradle = & $pickCfg 'GradleHome'
    if ($cfgGradle) { $gradleCandidates.Add($cfgGradle) }
    if ($env:GRADLE_HOME) { $gradleCandidates.Add($env:GRADLE_HOME) }
    $siblingGradles = Get-ChildItem -LiteralPath $parentDir -Directory -Filter 'gradle-*' -ErrorAction SilentlyContinue |
        Sort-Object -Property Name -Descending
    foreach ($g in $siblingGradles) { $gradleCandidates.Add($g.FullName) }
    $gradleHome = Find-FirstExistingPath ($gradleCandidates.ToArray())
    $gradleBat = Find-FirstExistingPath @(
        $(if ($gradleHome) { Join-Path $gradleHome 'bin\gradle.bat' } else { $null }),
        (Get-CommandPathSafe 'gradle.bat'),
        (Get-CommandPathSafe 'gradle')
    )
    $gradleUserHome = Find-FirstExistingPath @(
        (& $pickCfg 'GradleUserHome'),
        $env:GRADLE_USER_HOME,
        (Join-Path $parentDir '.gradle')
    )

    $javaHome = Find-FirstExistingPath @(
        (& $pickCfg 'JavaHome'),
        $env:JAVA_HOME
    )
    $javaExe = Find-FirstExistingPath @(
        $(if ($javaHome) { Join-Path $javaHome 'bin\java.exe' } else { $null }),
        (Get-CommandPathSafe 'java.exe')
    )
    $javapExe = Find-FirstExistingPath @(
        $(if ($javaHome) { Join-Path $javaHome 'bin\javap.exe' } else { $null }),
        (Get-CommandPathSafe 'javap.exe')
    )

    $cmakeCandidates = New-Object System.Collections.Generic.List[string]
    $cfgCmake = & $pickCfg 'CmakeBin'
    if ($cfgCmake) { $cmakeCandidates.Add($cfgCmake) }
    $siblingCmakes = Get-ChildItem -LiteralPath (Join-Path $parentDir 'tools') -Directory -Filter 'cmake-*' -ErrorAction SilentlyContinue |
        Sort-Object -Property Name -Descending
    foreach ($cm in $siblingCmakes) { $cmakeCandidates.Add((Join-Path $cm.FullName 'bin\cmake.exe')) }
    $pathCmake = Get-CommandPathSafe 'cmake.exe'
    if ($pathCmake) { $cmakeCandidates.Add($pathCmake) }
    $cmakeExe = Find-FirstExistingPath ($cmakeCandidates.ToArray())

    $ninjaExe = Find-FirstExistingPath @(
        (& $pickCfg 'NinjaBin'),
        (Join-Path $parentDir 'tools\ninja\ninja.exe'),
        (Get-CommandPathSafe 'ninja.exe')
    )
    $ccacheExe = Find-FirstExistingPath @(
        (& $pickCfg 'CcacheBin'),
        (Get-CommandPathSafe 'ccache.exe')
    )
    $pythonExe = Find-FirstExistingPath @(
        (& $pickCfg 'PythonExe'),
        (Get-CommandPathSafe 'python.exe'),
        (Get-CommandPathSafe 'py.exe')
    )
    $adbExe = Find-FirstExistingPath @(
        (& $pickCfg 'AdbExe'),
        $(if ($androidSdk) { Join-Path $androidSdk 'platform-tools\adb.exe' } else { $null }),
        (Get-CommandPathSafe 'adb.exe')
    )
    $targetPeFile = Find-FirstExistingPath @(
        (& $pickCfg 'TargetPeFile'),
        $env:SAI2_TARGET_PE
    )
    $wineSrcDir = Find-FirstExistingPath @(
        (& $pickCfg 'WineSrcDir'),
        $env:WINE_SRC_DIR,
        (Join-Path $parentDir 'wine')
    )

    $pyModules = [ordered]@{}
    foreach ($mod in @('capstone', 'pefile', 'unicorn')) {
        $present = $false
        if ($pythonExe) {
            $prev = $ErrorActionPreference
            $ErrorActionPreference = 'Continue'
            & $pythonExe -c "import $mod" 2>$null
            $present = ($LASTEXITCODE -eq 0)
            $ErrorActionPreference = $prev
        }
        $pyModules[$mod] = $present
    }

    $sdkPlatforms = @()
    if ($androidSdk -and (Test-Path -LiteralPath (Join-Path $androidSdk 'platforms'))) {
        $sdkPlatforms = @(Get-ChildItem -LiteralPath (Join-Path $androidSdk 'platforms') -Directory -ErrorAction SilentlyContinue |
            Sort-Object -Property Name | Select-Object -ExpandProperty Name)
    }

    $gitSha = 'unknown'
    $gitBranch = 'unknown'
    $gitExe = Get-CommandPathSafe 'git.exe'
    if ($gitExe) {
        $prev = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        $shaOut = & $gitExe -C $RepoRoot -c core.fsmonitor=false rev-parse --short HEAD 2>$null
        if ($LASTEXITCODE -eq 0 -and $shaOut) { $gitSha = "$shaOut".Trim() }
        $brOut = & $gitExe -C $RepoRoot -c core.fsmonitor=false rev-parse --abbrev-ref HEAD 2>$null
        if ($LASTEXITCODE -eq 0 -and $brOut) { $gitBranch = "$brOut".Trim() }
        $ErrorActionPreference = $prev
    }

    $wineGitRef = $null
    $wineGitSha = $null
    if ($gitExe -and $wineSrcDir -and (Test-Path -LiteralPath (Join-Path $wineSrcDir '.git'))) {
        $prev = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        $wTag = & $gitExe -C $wineSrcDir -c core.fsmonitor=false describe --tags --exact-match 2>$null
        if ($LASTEXITCODE -eq 0 -and $wTag) { $wineGitRef = "$wTag".Trim() }
        $wSha = & $gitExe -C $wineSrcDir -c core.fsmonitor=false rev-parse --short HEAD 2>$null
        if ($LASTEXITCODE -eq 0 -and $wSha) { $wineGitSha = "$wSha".Trim() }
        $ErrorActionPreference = $prev
    }

    return [PSCustomObject]@{
        RepoRoot         = $RepoRoot
        LocalConfigPath  = $localCfgPath
        HasLocalConfig   = (Test-Path -LiteralPath $localCfgPath)
        HostProfile      = 'windows-native'
        OsVersion        = [System.Environment]::OSVersion.VersionString
        Architecture     = $env:PROCESSOR_ARCHITECTURE
        PowerShellVer    = $PSVersionTable.PSVersion.ToString()
        GitBranch        = $gitBranch
        GitSha           = $gitSha
        AndroidSdkRoot   = $androidSdk
        SdkPlatforms     = $sdkPlatforms
        AndroidNdkHome   = $androidNdk
        NdkBin           = $ndkBin
        ArmClang         = $armClang
        LlvmObjdump      = $llvmObjdump
        LlvmStrip        = $llvmStrip
        LlvmSymbolizer   = $llvmSymbolizer
        LlvmMingwRoot    = $llvmMingwRoot
        X64Clang         = $x64Clang
        GradleHome       = $gradleHome
        GradleBat        = $gradleBat
        GradleUserHome   = $gradleUserHome
        JavaHome         = $javaHome
        JavaExe          = $javaExe
        JavapExe         = $javapExe
        CmakeExe         = $cmakeExe
        NinjaExe         = $ninjaExe
        CcacheExe        = $ccacheExe
        PythonExe        = $pythonExe
        PythonModules    = $pyModules
        AdbExe           = $adbExe
        WineSrcDir       = $wineSrcDir
        WineGitRef       = $wineGitRef
        WineGitSha       = $wineGitSha
        TargetPeFile     = $targetPeFile
        GitExe           = $gitExe
    }
}
