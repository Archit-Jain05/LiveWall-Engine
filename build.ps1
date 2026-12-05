# Builds livewall.exe with TDM-GCC (static, no runtime DLLs needed by the SYSTEM service).
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
# windres calls the preprocessor by its full path, which breaks on the space in 'Program Files': name it bare
windres --preprocessor=gcc --preprocessor-arg=-E --preprocessor-arg=-xc --preprocessor-arg=-DRC_INVOKED livewall.rc -O coff -o livewall_res.o
if ($LASTEXITCODE) { exit $LASTEXITCODE }
g++ -O2 -std=c++17 -municode -mwindows -static -s livewall.cpp livewall_res.o -o livewall.exe `
    -lmfplat -lmfreadwrite -lmfuuid -lole32 -loleaut32 -luuid -ldwmapi -lwtsapi32 -luserenv -lcomdlg32 `
    -lgdiplus -lgdi32 -lshell32 -ladvapi32 -luser32 -ld3d11 -ldxgi -lwinhttp -ldcomp
if ($LASTEXITCODE) { exit $LASTEXITCODE }
Get-Item livewall.exe | Select-Object Name, Length
