# Builds livewall.exe with TDM-GCC (static, no runtime DLLs needed by the SYSTEM service).
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
g++ -O2 -std=c++17 -municode -mwindows -static -s livewall.cpp -o livewall.exe `
    -lmfplat -lmfreadwrite -lmfuuid -lole32 -loleaut32 -luuid -ldwmapi -lwtsapi32 -luserenv -lcomdlg32 `
    -lgdiplus -lgdi32 -lshell32 -ladvapi32 -luser32 -ld3d11 -ldxgi -lwinhttp
if ($LASTEXITCODE) { exit $LASTEXITCODE }
Get-Item livewall.exe | Select-Object Name, Length
