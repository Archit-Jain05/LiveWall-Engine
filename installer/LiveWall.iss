; LiveWall installer (Inno Setup 6). Built by ..\build-installer.ps1, which stages the files in ..\dist\stage:
;   livewall.exe       the wallpaper engine, the tray app and the lock screen service (one static exe)
;   app\               LiveWall Settings, self-contained (.NET included: nothing else to install)
; The live lock screen is a SYSTEM service; it is installed (and removed) by livewall.exe itself (--install /
; --uninstall), which also hands the lock screen back to Windows on removal.

#define AppName "LiveWall"
#ifndef AppVersion
  #define AppVersion "1.0.0"
#endif
#define Stage "..\dist\stage"

[Setup]
AppId={{6F2B7C1E-4E1D-4C55-9C3B-5A7E2D1F8B40}
AppName={#AppName}
AppVersion={#AppVersion}
AppVerName={#AppName} {#AppVersion}
AppPublisher=Archit-Jain05
AppPublisherURL=https://github.com/Archit-Jain05/LiveWall-Engine
AppSupportURL=https://github.com/Archit-Jain05/LiveWall-Engine/issues
; The lock screen service always runs from here (livewall.exe --install registers this path), so the folder is fixed.
DefaultDirName={autopf}\LiveWall
DisableDirPage=yes
DisableProgramGroupPage=yes
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
; Windows 10 2004 or later (DirectComposition, the lock screen APIs it uses)
MinVersion=10.0.19041
OutputDir=..\dist
OutputBaseFilename=LiveWall-Setup-{#AppVersion}
SetupIconFile=..\livewall.ico
UninstallDisplayIcon={app}\livewall.exe
UninstallDisplayName={#AppName}
Compression=lzma2/ultra64
SolidCompression=yes
WizardStyle=modern
; LiveWall's own processes are stopped in [Code] (only this copy's, never another one)
; HKCU (the Run value) is written for the user running setup, which is what "start when I sign in" wants
UsedUserAreasWarning=no
CloseApplications=no
RestartApplications=no

[Tasks]
Name: "lockscreen"; Description: "Live lock screen: your video, clock and widgets on the lock screen (adds a small background service)"
Name: "startup"; Description: "Start LiveWall when I sign in"

[Files]
Source: "{#Stage}\livewall.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#Stage}\app\*"; DestDir: "{app}\app"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{autoprograms}\LiveWall"; Filename: "{app}\app\LiveWallSettings.exe"; Comment: "Live video wallpaper and lock screen"

[Registry]
; the same value LiveWall Settings' "Start with Windows" switch writes, so the switch shows it
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "LiveWall"; \
    ValueData: """{app}\livewall.exe"""; Flags: uninsdeletevalue; Tasks: startup

[Run]
Filename: "{app}\livewall.exe"; Parameters: "--install"; StatusMsg: "Setting up the live lock screen..."; \
    Flags: runhidden waituntilterminated; Tasks: lockscreen
Filename: "{app}\livewall.exe"; Description: "Start LiveWall"; Flags: postinstall nowait runasoriginaluser skipifsilent
Filename: "{app}\app\LiveWallSettings.exe"; Description: "Open LiveWall to choose your wallpaper"; Flags: postinstall nowait runasoriginaluser skipifsilent

[Code]
const
  SvcKey = 'SYSTEM\CurrentControlSet\Services\LiveWallLock';
var
  RemovedService: Boolean;

function UnderApp(const Path: String): Boolean;
begin
  Result := (Path <> '') and (Pos(Lowercase(AddBackslash(ExpandConstant('{app}'))), Lowercase(Path)) > 0);
end;

{ The lock screen service, when it runs from this install (not from another copy of LiveWall). }
function ServiceIsOurs(): Boolean;
var
  ImagePath: String;
begin
  Result := RegQueryStringValue(HKLM, SvcKey, 'ImagePath', ImagePath) and UnderApp(ImagePath);
end;

{ Stops this install's LiveWall: its service, then its processes (tray app, settings, lock screen). }
procedure StopOurs();
var
  Locator, Wmi, Procs, Proc: Variant;
  I, Code: Integer;
begin
  if ServiceIsOurs() then
  begin
    Exec(ExpandConstant('{sys}\sc.exe'), 'stop LiveWallLock', '', SW_HIDE, ewWaitUntilTerminated, Code);
    Sleep(1500);
  end;
  try
    Locator := CreateOleObject('WbemScripting.SWbemLocator');
    Wmi := Locator.ConnectServer('.', 'root\CIMV2');
    Procs := Wmi.ExecQuery('SELECT ProcessId, ExecutablePath FROM Win32_Process WHERE Name = ''livewall.exe'' OR Name = ''LiveWallSettings.exe''');
    for I := 0 to Procs.Count - 1 do
    begin
      Proc := Procs.ItemIndex(I);
      if not VarIsNull(Proc.ExecutablePath) then
        if UnderApp(Proc.ExecutablePath) then
          Exec(ExpandConstant('{sys}\taskkill.exe'), '/F /PID ' + IntToStr(Proc.ProcessId), '', SW_HIDE, ewWaitUntilTerminated, Code);
    end;
  except
    Log('Could not list running LiveWall processes: ' + GetExceptionMessage);
  end;
  Sleep(500);
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  StopOurs();   { an update: the files must not be in use }
  Result := '';
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  Code: Integer;
begin
  if CurUninstallStep = usUninstall then
  begin
    { remove the service and hand the lock screen back to Windows, if the service is this install's }
    if ServiceIsOurs() then
    begin
      Exec(ExpandConstant('{app}\livewall.exe'), '--uninstall', '', SW_HIDE, ewWaitUntilTerminated, Code);
      RemovedService := True;
    end;
    StopOurs();
  end;
  { the lock screen's cached video and stills: only when this install's service used them }
  if (CurUninstallStep = usPostUninstall) and RemovedService then
    DelTree(ExpandConstant('{commonappdata}\LiveWall'), True, True, True);
end;
