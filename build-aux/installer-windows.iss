; ReelFlow for OBS - Windows installer (Inno Setup 6)
;
; Built by .github/scripts/Package-Windows.ps1, or by hand:
;   ISCC.exe /DAppVersion=1.0.0 /DSourceDir=<release\RelWithDebInfo\obs-reelflow>
;            /DOutputDir=<release> /DOutputBase=obs-reelflow-1.0.0-windows-x64-Installer
;            build-aux\installer-windows.iss

#ifndef SourceDir
  #error SourceDir must point at the installed plugin folder (release\<config>\obs-reelflow)
#endif
#ifndef AppVersion
  #define AppVersion "0.0.0"
#endif
#ifndef AppPublisher
  #define AppPublisher "JereD1"
#endif
#ifndef AppURL
  #define AppURL "https://github.com/JereD1/Reel-Flow"
#endif
#ifndef OutputDir
  #define OutputDir "."
#endif
#ifndef OutputBase
  #define OutputBase "obs-reelflow-" + AppVersion + "-windows-x64-Installer"
#endif

[Setup]
AppId={{1C929448-1787-4C67-BDC1-6B47540E22D7}
AppName=ReelFlow for OBS
AppVersion={#AppVersion}
AppVerName=ReelFlow for OBS {#AppVersion}
AppPublisher={#AppPublisher}
AppPublisherURL={#AppURL}
AppSupportURL={#AppURL}/issues
; OBS 28+ loads plugins from here, for every user.
DefaultDirName={commonappdata}\obs-studio\plugins\obs-reelflow
DisableDirPage=yes
DisableProgramGroupPage=yes
DisableReadyPage=yes
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
OutputDir={#OutputDir}
OutputBaseFilename={#OutputBase}
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
UninstallDisplayName=ReelFlow for OBS
CloseApplications=yes
RestartApplications=no

[Files]
Source: "{#SourceDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Messages]
FinishedLabel=ReelFlow is installed.%n%nStart OBS Studio, then:%n  - add a source: + > ReelFlow (Playlist)%n  - open the panel: Docks > ReelFlow

[Code]
function IsOBSRunning: Boolean;
var
  Locator, Service, Rows: Variant;
begin
  Result := False;
  try
    Locator := CreateOleObject('WbemScripting.SWbemLocator');
    Service := Locator.ConnectServer('.', 'root\CIMV2');
    Rows := Service.ExecQuery('SELECT ProcessId FROM Win32_Process WHERE Name = ''obs64.exe''');
    Result := Rows.Count > 0;
  except
    Result := False;
  end;
end;

{ OBS locks the plugin while it runs, so ask the user to close it first. }
function WaitForOBSClosed: Boolean;
begin
  Result := True;
  while IsOBSRunning do
  begin
    { In silent installs the box is answered with Cancel, so setup stops
      instead of waiting forever. }
    if SuppressibleMsgBox('OBS Studio is running.' + #13#10#13#10 +
              'Please close OBS (if it sits in the system tray, right-click its icon and choose Exit), then click OK.',
              mbInformation, MB_OKCANCEL, IDCANCEL) = IDCANCEL then
    begin
      Result := False;
      Exit;
    end;
  end;
end;

function InitializeSetup: Boolean;
begin
  Result := WaitForOBSClosed;
end;

function InitializeUninstall: Boolean;
begin
  Result := WaitForOBSClosed;
end;
