# Builds dist\LiveWall-Setup-<version>.exe: the engine (build.ps1), LiveWall Settings published self-contained
# (.NET included), then the Inno Setup installer (installer\LiveWall.iss). Needs TDM-GCC, the .NET 10 SDK and Inno Setup 6.
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot

$version = ([xml](Get-Content settings\LiveWallSettings.csproj)).Project.PropertyGroup.Version | Where-Object { $_ } | Select-Object -First 1
if (-not $version) { $version = '1.0.0' }

& .\build.ps1
if ($LASTEXITCODE) { exit $LASTEXITCODE }

$stage = Join-Path $PSScriptRoot 'dist\stage'
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
New-Item -ItemType Directory -Force "$stage\app" | Out-Null
Copy-Item livewall.exe $stage
dotnet publish settings\LiveWallSettings.csproj -c Release -r win-x64 --self-contained true -o "$stage\app" -p:DebugType=none
if ($LASTEXITCODE) { exit $LASTEXITCODE }

$iscc = @("$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe", "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe", "$env:ProgramFiles\Inno Setup 6\ISCC.exe") |
    Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $iscc) { throw 'Inno Setup 6 not found (winget install JRSoftware.InnoSetup)' }
& $iscc "/DAppVersion=$version" installer\LiveWall.iss
if ($LASTEXITCODE) { exit $LASTEXITCODE }
Get-Item "dist\LiveWall-Setup-$version.exe" | Select-Object Name, @{n = 'MB'; e = { [math]::Round($_.Length / 1MB, 1) } }
