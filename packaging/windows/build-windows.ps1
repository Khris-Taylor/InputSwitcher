<#
.SYNOPSIS
    Builds, stages, packages, optionally signs, and checksums InputSwitcher on Windows x64.
.DESCRIPTION
    Configures and builds with the windows-x64-obs33 CMake preset (MSVC /W4 /utf-8),
    inspects DLL dependencies via dumpbin /dependents, installs into staging,
    creates both the Portable .zip and the Inno Setup .exe installer (if ISCC.exe is found),
    optionally signs artifacts with signtool.exe when SIGN_CERT_PFX is set,
    and writes SHA256SUMS-windows.txt.
#>
[CmdletBinding()]
param(
    [string]$SdkPrefix = $env:OBS_SDK_PREFIX,
    [string]$Configuration = 'Release',
    [switch]$SkipInstaller
)

$ErrorActionPreference = 'Stop'

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$BuildDir = Join-Path $RepoRoot 'build-win64'
$StageDir = Join-Path $BuildDir 'stage-v33'
$DistDir = Join-Path $BuildDir 'dist'

if (-not $SdkPrefix) {
    if (Test-Path 'C:\obs-sdk\obs') {
        $SdkPrefix = 'C:\obs-sdk\obs;C:\obs-sdk\deps'
    } else {
        throw 'OBS_SDK_PREFIX is not set and C:\obs-sdk\obs was not found. Run bootstrap-windows-dev.ps1 first or pass -SdkPrefix.'
    }
}

function Find-Iscc {
    $candidates = @(
        "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe",
        "${env:ProgramFiles}\Inno Setup 6\ISCC.exe"
    )
    foreach ($c in $candidates) {
        if (Test-Path $c) { return $c }
    }
    $cmd = Get-Command ISCC.exe -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    return $null
}

function Find-VsTool {
    param([Parameter(Mandatory)] [string]$ToolName)
    $cmd = Get-Command $ToolName -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }

    $vswhereCandidates = @(
        "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe",
        "${env:ProgramFiles}\Microsoft Visual Studio\Installer\vswhere.exe"
    )
    foreach ($vsw in $vswhereCandidates) {
        if (Test-Path $vsw) {
            $vsPath = (& $vsw -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath).Trim()
            if ($vsPath) {
                $found = Get-ChildItem -Path (Join-Path $vsPath 'VC\Tools\MSVC') -Filter $ToolName -Recurse -ErrorAction SilentlyContinue |
                    Where-Object { $_.FullName -match 'Hostx64\\x64' } |
                    Select-Object -First 1
                if ($found) { return $found.FullName }
            }
        }
    }
    return $null
}

function Invoke-OptionalCodeSign {
    param([Parameter(Mandatory)] [string]$TargetFile)
    if (-not $env:SIGN_CERT_PFX -or -not (Test-Path $env:SIGN_CERT_PFX)) {
        return
    }
    $signtoolCmd = Get-Command signtool.exe -ErrorAction SilentlyContinue
    $signtool = if ($signtoolCmd) { $signtoolCmd.Source } else { $null }
    if (-not $signtool) {
        $kitsRoot = "${env:ProgramFiles(x86)}\Windows Kits\10\bin"
        if (Test-Path $kitsRoot) {
            $foundSign = Get-ChildItem -Path $kitsRoot -Filter 'signtool.exe' -Recurse -ErrorAction SilentlyContinue |
                Where-Object { $_.FullName -match '\\x64\\' } |
                Sort-Object FullName -Descending |
                Select-Object -First 1
            if ($foundSign) {
                $signtool = $foundSign.FullName
            }
        }
    }
    if (-not $signtool) {
        Write-Warning "SIGN_CERT_PFX is set, but signtool.exe was not found; skipping signing of $TargetFile."
        return
    }

    $signArgs = @(
        'sign', '/fd', 'SHA256',
        '/f', $env:SIGN_CERT_PFX,
        '/tr', 'http://timestamp.digicert.com',
        '/td', 'SHA256'
    )
    if ($env:SIGN_CERT_PASSWORD) {
        $signArgs += @('/p', $env:SIGN_CERT_PASSWORD)
    }
    $signArgs += $TargetFile

    Write-Host "==> Signing $(Split-Path -Leaf $TargetFile)" -ForegroundColor Cyan
    & $signtool @signArgs
    if ($LASTEXITCODE -ne 0) {
        throw "signtool.exe failed on $TargetFile (exit $LASTEXITCODE)"
    }
}

Push-Location $RepoRoot
try {
    Write-Host '==> Configuring CMake (preset: windows-x64-obs33)' -ForegroundColor Cyan
    & cmake --preset windows-x64-obs33 "-DCMAKE_PREFIX_PATH=$SdkPrefix" "-DCMAKE_BUILD_TYPE=$Configuration"
    if ($LASTEXITCODE -ne 0) { throw 'CMake configure failed.' }

    Write-Host "==> Building ($Configuration)" -ForegroundColor Cyan
    & cmake --build --preset windows-x64-obs33 --config $Configuration --parallel
    if ($LASTEXITCODE -ne 0) { throw 'CMake build failed.' }

    if (Test-Path $StageDir) { Remove-Item -Recurse -Force $StageDir }
    if (Test-Path $DistDir) { Remove-Item -Recurse -Force $DistDir }
    New-Item -ItemType Directory -Force -Path $StageDir, $DistDir | Out-Null

    Write-Host "==> Staging install -> $StageDir" -ForegroundColor Cyan
    & cmake --install $BuildDir --config $Configuration --prefix $StageDir
    if ($LASTEXITCODE -ne 0) { throw 'CMake install failed.' }

    $dllPath = Join-Path $StageDir 'obs-inputswitcher.dll'
    if (-not (Test-Path $dllPath)) {
        throw "Expected built DLL missing at $dllPath"
    }

    $dumpbin = Find-VsTool -ToolName 'dumpbin.exe'
    if ($dumpbin) {
        Write-Host '==> Checking DLL runtime dependencies (dumpbin /dependents)' -ForegroundColor Cyan
        & $dumpbin /dependents $dllPath
    }

    Invoke-OptionalCodeSign -TargetFile $dllPath

    # Read version from CMakeLists.txt
    $cmakeContent = Get-Content (Join-Path $RepoRoot 'CMakeLists.txt') -Raw
    $version = '1.0.0'
    if ($cmakeContent -match 'project\(obs-inputswitcher\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)') {
        $version = $Matches[1]
    }

    # Package Portable ZIP (plugin folder layout: obs-inputswitcher\{obs-inputswitcher.dll,data\...})
    $zipStage = Join-Path $BuildDir 'zip-pkg'
    if (Test-Path $zipStage) { Remove-Item -Recurse -Force $zipStage }
    $zipPluginDir = Join-Path $zipStage 'obs-inputswitcher'
    New-Item -ItemType Directory -Force -Path $zipPluginDir | Out-Null
    Copy-Item -Path (Join-Path $StageDir '*') -Destination $zipPluginDir -Recurse -Force

    $zipOut = Join-Path $DistDir "InputSwitcher-$version-Windows-x64-Portable.zip"
    Write-Host "==> Creating Portable ZIP -> $zipOut" -ForegroundColor Cyan
    Compress-Archive -Path $zipPluginDir -DestinationPath $zipOut -Force

    # Package Inno Setup EXE installer
    if (-not $SkipInstaller) {
        $iscc = Find-Iscc
        if ($iscc) {
            $issPath = Join-Path $PSScriptRoot 'InputSwitcher.iss'
            Write-Host "==> Compiling Inno Setup installer -> $DistDir" -ForegroundColor Cyan
            & $iscc "/DMyAppVersion=$version" "/DStageDir=$StageDir" "/DOutputDir=$DistDir" $issPath
            if ($LASTEXITCODE -ne 0) { throw "ISCC.exe failed with exit code $LASTEXITCODE" }

            $setupExe = Join-Path $DistDir "InputSwitcher-$version-Windows-x64-Setup.exe"
            if (Test-Path $setupExe) {
                Invoke-OptionalCodeSign -TargetFile $setupExe
            }
        } else {
            Write-Warning 'ISCC.exe (Inno Setup 6) not found; skipping Setup.exe creation.'
        }
    }

    # Generate SHA256SUMS-windows.txt
    $sumFile = Join-Path $DistDir 'SHA256SUMS-windows.txt'
    $artifacts = Get-ChildItem -Path $DistDir -File | Where-Object { $_.Name -ne 'SHA256SUMS-windows.txt' } | Sort-Object Name
    $lines = foreach ($f in $artifacts) {
        $hash = (Get-FileHash -Path $f.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
        "$hash  $($f.Name)"
    }
    $lines | Set-Content -Path $sumFile -Encoding ASCII

    Write-Host ''
    Write-Host '=== Windows build & packaging complete ===' -ForegroundColor Green
    Get-ChildItem -Path $DistDir | Format-Table Name, Length -AutoSize
}
finally {
    Pop-Location
}
