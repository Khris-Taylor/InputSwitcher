<#
.SYNOPSIS
    Bootstraps a clean Windows 10/11 build & test environment for InputSwitcher (OBS Studio 32/33+).
.DESCRIPTION
    Installs Visual Studio 2022 Build Tools (C++ workload), CMake, Ninja, Inno Setup 6, Git,
    OBS Studio (latest 33+), prebuilt obs-deps + Qt6, builds/installs libobs + obs-frontend-api SDK
    to C:\obs-sdk, and optionally fetches OBS Studio 32 Portable to C:\OBS32-Portable for matrix testing.
#>
[CmdletBinding()]
param(
    [string]$SdkRoot = 'C:\obs-sdk',
    [string]$ObsVersion = '',
    [string]$Obs32PortableRoot = 'C:\OBS32-Portable',
    [switch]$SkipWinget,
    [switch]$SkipObs32Portable
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

function Assert-Administrator {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw 'Please run bootstrap-windows-dev.ps1 from an elevated Administrator PowerShell.'
    }
}

function Ensure-WingetPackage {
    param(
        [Parameter(Mandatory)] [string]$Id,
        [string]$OverrideArgs = ''
    )
    Write-Host "==> Checking winget package: $Id" -ForegroundColor Cyan
    $listed = winget list --id $Id --exact --accept-source-agreements 2>$null
    if ($LASTEXITCODE -eq 0 -and ($listed -match [regex]::Escape($Id))) {
        Write-Host "    Already installed: $Id" -ForegroundColor Green
        return
    }
    $args = @('install', '--id', $Id, '--exact', '--silent', '--accept-package-agreements', '--accept-source-agreements')
    if ($OverrideArgs) {
        $args += @('--override', $OverrideArgs)
    }
    & winget @args
    if ($LASTEXITCODE -ne 0) {
        Write-Warning "winget install $Id exited with code $LASTEXITCODE"
    }
}

function Refresh-SessionPath {
    $machinePath = [Environment]::GetEnvironmentVariable('Path', 'Machine')
    $userPath = [Environment]::GetEnvironmentVariable('Path', 'User')
    $env:Path = "$machinePath;$userPath"
}

function Find-VsWhere {
    $candidates = @(
        "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe",
        "${env:ProgramFiles}\Microsoft Visual Studio\Installer\vswhere.exe"
    )
    foreach ($c in $candidates) {
        if (Test-Path $c) { return $c }
    }
    return $null
}

function Find-VsInstallDir {
    $vswhere = Find-VsWhere
    if (-not $vswhere) { return $null }
    $path = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if ($LASTEXITCODE -eq 0 -and $path) {
        return $path.Trim()
    }
    return $null
}

function Download-File {
    param(
        [Parameter(Mandatory)] [string]$Uri,
        [Parameter(Mandatory)] [string]$OutFile
    )
    Write-Host "    Downloading: $Uri" -ForegroundColor DarkGray
    Invoke-WebRequest -Uri $Uri -OutFile $OutFile -UseBasicParsing
}

function Get-GitHubReleaseJson {
    param([Parameter(Mandatory)] [string]$Url)
    $headers = @{ 'User-Agent' = 'InputSwitcher-Bootstrap' }
    return Invoke-RestMethod -Uri $Url -Headers $headers -UseBasicParsing
}

function Ensure-Winget {
    if (Get-Command winget -ErrorAction SilentlyContinue) {
        return
    }
    Write-Host '==> winget not found; attempting to install Microsoft DesktopAppInstaller...' -ForegroundColor Yellow
    $tmp = Join-Path $env:TEMP 'inputswitcher-winget'
    New-Item -ItemType Directory -Force -Path $tmp | Out-Null
    $bundle = Join-Path $tmp 'Microsoft.DesktopAppInstaller_8wekyb3d8bbwe.msixbundle'
    try {
        Invoke-WebRequest -Uri 'https://github.com/microsoft/winget-cli/releases/latest/download/Microsoft.DesktopAppInstaller_8wekyb3d8bbwe.msixbundle' -OutFile $bundle -UseBasicParsing
        Add-AppxPackage -Path $bundle
        Refresh-SessionPath
    } catch {
        Write-Warning "Failed to auto-install winget: $_"
        throw 'Please install or update "App Installer" (winget) from Microsoft Store and re-run this script.'
    }
    if (-not (Get-Command winget -ErrorAction SilentlyContinue)) {
        throw 'winget is still unavailable in PATH after installing App Installer. Open a new terminal or update App Installer via Microsoft Store.'
    }
}

Assert-Administrator

Write-Host '=== InputSwitcher Windows Dev Environment Bootstrap ===' -ForegroundColor Yellow

# 1. Core toolchain via winget
if (-not $SkipWinget) {
    Ensure-Winget
    Ensure-WingetPackage -Id 'Git.Git'
    Ensure-WingetPackage -Id 'Kitware.CMake'
    Ensure-WingetPackage -Id 'Ninja-build.Ninja'
    Ensure-WingetPackage -Id 'JRSoftware.InnoSetup'
    Ensure-WingetPackage -Id 'OBSProject.OBSStudio'
    Ensure-WingetPackage -Id 'WinFsp.WinFsp'
    Ensure-WingetPackage -Id 'Microsoft.VisualStudio.2022.BuildTools' `
        -OverrideArgs '--quiet --wait --norestart --nocache --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended'

    # Enable VirtIO-FS mount (exposes host KVM repo share 'inputswitcher-src' in Windows Explorer)
    if (Get-Service -Name 'VirtioFsSvc' -ErrorAction SilentlyContinue) {
        & sc.exe config VirtioFsSvc start= auto | Out-Null
        Start-Service -Name 'VirtioFsSvc' -ErrorAction SilentlyContinue
    }

    Refresh-SessionPath
} else {
    Write-Host '==> Skipping winget toolchain install (-SkipWinget)' -ForegroundColor DarkGray
}

$cmakeCmd = Get-Command cmake -ErrorAction SilentlyContinue
$cmakeBin = if ($cmakeCmd) { $cmakeCmd.Source } else { $null }
if (-not $cmakeBin -and (Test-Path 'C:\Program Files\CMake\bin\cmake.exe')) {
    $env:Path = "C:\Program Files\CMake\bin;$env:Path"
}

$vsDir = Find-VsInstallDir
if (-not $vsDir) {
    throw 'Visual Studio C++ x64 Build Tools not detected after installation. Reboot or verify Visual Studio Installer.'
}
Write-Host "Detected Visual Studio Build Tools: $vsDir" -ForegroundColor Green

# 2. Prepare C:\obs-sdk (prebuilt obs-deps + Qt6 + libobs/obs-frontend-api SDK)
New-Item -ItemType Directory -Force -Path $SdkRoot | Out-Null
$tmpDir = Join-Path $env:TEMP 'inputswitcher-sdk-bootstrap'
New-Item -ItemType Directory -Force -Path $tmpDir | Out-Null

$depsRelease = Get-GitHubReleaseJson -Url 'https://api.github.com/repos/obsproject/obs-deps/releases/latest'
$depsTag = $depsRelease.tag_name
$depsDir = Join-Path $SdkRoot 'deps'
New-Item -ItemType Directory -Force -Path $depsDir | Out-Null

$depsMarkers = @(
    @{ Pattern = "windows-deps-$depsTag-x64.zip"; Dest = $depsDir },
    @{ Pattern = "windows-deps-qt6-$depsTag-x64.zip"; Dest = $depsDir }
)

foreach ($item in $depsMarkers) {
    $asset = $depsRelease.assets | Where-Object { $_.name -eq $item.Pattern } | Select-Object -First 1
    if (-not $asset) {
        throw "Could not find asset '$($item.Pattern)' in obs-deps release $depsTag"
    }
    $zipPath = Join-Path $tmpDir $asset.name
    if (-not (Test-Path $zipPath)) {
        Download-File -Uri $asset.browser_download_url -OutFile $zipPath
    }
    Write-Host "==> Extracting $($asset.name) -> $($item.Dest)" -ForegroundColor Cyan
    Expand-Archive -Path $zipPath -DestinationPath $item.Dest -Force
}

# 3. Resolve OBS source tag matching latest release (33.x+)
if (-not $ObsVersion) {
    $obsLatest = Get-GitHubReleaseJson -Url 'https://api.github.com/repos/obsproject/obs-studio/releases/latest'
    $ObsVersion = $obsLatest.tag_name
}
Write-Host "==> Preparing libobs + obs-frontend-api SDK from OBS Studio $ObsVersion" -ForegroundColor Cyan

$obsSrcZip = Join-Path $tmpDir "obs-studio-$ObsVersion.zip"
$obsSrcExtract = Join-Path $tmpDir 'obs-src'
$obsBuildDir = Join-Path $tmpDir 'obs-build'
$obsSdkInstall = Join-Path $SdkRoot 'obs'

$hasObsSdk = (Test-Path (Join-Path $obsSdkInstall 'cmake\libobsConfig.cmake')) -or
             (Test-Path (Join-Path $obsSdkInstall 'lib\cmake\libobs\libobsConfig.cmake'))
if (-not $hasObsSdk) {
    if (-not (Test-Path $obsSrcZip)) {
        Download-File -Uri "https://github.com/obsproject/obs-studio/archive/refs/tags/$ObsVersion.zip" -OutFile $obsSrcZip
    }
    if (Test-Path $obsSrcExtract) { Remove-Item -Recurse -Force $obsSrcExtract }
    Expand-Archive -Path $obsSrcZip -DestinationPath $obsSrcExtract -Force
    $extractedRoot = Get-ChildItem -Path $obsSrcExtract -Directory | Select-Object -First 1

    $genArgs = if ($SkipWinget -and (Get-Command ninja -ErrorAction SilentlyContinue)) {
        @('-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release')
    } else {
        @('-G', 'Visual Studio 17 2022', '-A', 'x64')
    }
    & cmake -S $extractedRoot.FullName -B $obsBuildDir `
        @genArgs `
        -DCMAKE_PREFIX_PATH="$depsDir" `
        -DCMAKE_INSTALL_PREFIX="$obsSdkInstall" `
        -DENABLE_PLUGINS=OFF `
        -DENABLE_UI=ON `
        -DENABLE_SCRIPTING=OFF `
        -DENABLE_WEBSOCKET=OFF `
        -DENABLE_HEVC=OFF `
        -DENABLE_AJA=OFF `
        -DENABLE_VLC=OFF `
        -DENABLE_VST=OFF `
        -DENABLE_DECKLINK=OFF `
        -DENABLE_LIBFDK=OFF `
        -DENABLE_QSV11=OFF `
        -DENABLE_NVENC=OFF `
        -DENABLE_BROWSER=OFF
    if ($LASTEXITCODE -ne 0) { throw 'Failed to configure obs-studio SDK build.' }

    & cmake --build $obsBuildDir --config Release --target libobs obs-frontend-api --parallel
    if ($LASTEXITCODE -ne 0) { throw 'Failed to build libobs / obs-frontend-api SDK.' }

    & cmake -DCMAKE_INSTALL_CONFIG_NAME=Release -DCMAKE_INSTALL_COMPONENT=Development -P (Join-Path $obsBuildDir 'deps\w32-pthreads\cmake_install.cmake')
    if ($LASTEXITCODE -ne 0) { throw 'Failed to install w32-pthreads Development SDK files.' }
    & cmake -DCMAKE_INSTALL_CONFIG_NAME=Release -DCMAKE_INSTALL_COMPONENT=Development -P (Join-Path $obsBuildDir 'libobs\cmake_install.cmake')
    if ($LASTEXITCODE -ne 0) { throw 'Failed to install libobs Development SDK files.' }
    & cmake -DCMAKE_INSTALL_CONFIG_NAME=Release -DCMAKE_INSTALL_COMPONENT=Development -P (Join-Path $obsBuildDir 'frontend\api\cmake_install.cmake')
    if ($LASTEXITCODE -ne 0) { throw 'Failed to install obs-frontend-api Development SDK files.' }

    $obsCfgFound = (Test-Path (Join-Path $obsSdkInstall 'cmake\libobsConfig.cmake')) -or
                   (Test-Path (Join-Path $obsSdkInstall 'lib\cmake\libobs\libobsConfig.cmake'))
    if (-not $obsCfgFound) {
        throw "OBS SDK install completed but libobsConfig.cmake was not found under $obsSdkInstall"
    }
} else {
    Write-Host "    OBS SDK already present in $obsSdkInstall" -ForegroundColor Green
}

# Persist OBS_SDK_PREFIX for builds
$sdkPrefixValue = "$obsSdkInstall;$depsDir"
[Environment]::SetEnvironmentVariable('OBS_SDK_PREFIX', $sdkPrefixValue, 'Machine')
$env:OBS_SDK_PREFIX = $sdkPrefixValue

# 4. Optional OBS 32 Portable for 32.x legacy layout testing
if (-not $SkipObs32Portable) {
    $obs32Exe = Join-Path $Obs32PortableRoot 'bin\64bit\obs64.exe'
    if (-not (Test-Path $obs32Exe)) {
        Write-Host "==> Fetching latest OBS Studio 32.x Windows Portable zip" -ForegroundColor Cyan
        $releases = Get-GitHubReleaseJson -Url 'https://api.github.com/repos/obsproject/obs-studio/releases?per_page=25'
        $obs32Rel = $releases | Where-Object { $_.tag_name -match '^32\.' -and -not $_.prerelease } | Select-Object -First 1
        if ($obs32Rel) {
            $zipAsset = $obs32Rel.assets | Where-Object { $_.name -match 'Windows-x64\.zip$' -and $_.name -notmatch 'PDBs' } | Select-Object -First 1
            if ($zipAsset) {
                $zPath = Join-Path $tmpDir $zipAsset.name
                Download-File -Uri $zipAsset.browser_download_url -OutFile $zPath
                New-Item -ItemType Directory -Force -Path $Obs32PortableRoot | Out-Null
                Expand-Archive -Path $zPath -DestinationPath $Obs32PortableRoot -Force
                New-Item -ItemType File -Force -Path (Join-Path $Obs32PortableRoot 'portable_mode') | Out-Null
                Write-Host "    OBS 32 Portable ready at $Obs32PortableRoot ($($obs32Rel.tag_name))" -ForegroundColor Green
            }
        } else {
            Write-Warning 'Could not find a 32.x release in recent GitHub releases.'
        }
    } else {
        Write-Host "    OBS 32 Portable already present at $Obs32PortableRoot" -ForegroundColor Green
    }
}

Write-Host ''
Write-Host '=== Bootstrap complete! ===' -ForegroundColor Green
Write-Host "OBS_SDK_PREFIX = $sdkPrefixValue"
Write-Host 'Next: run .\packaging\windows\build-windows.ps1 inside the repository.'
