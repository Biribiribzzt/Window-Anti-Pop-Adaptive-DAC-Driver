; Window Anti-Pop Adaptive DAC Driver - Inno Setup Installer Script
; Builds dist\AntiPopDac-v<MyAppVersion>-win64-Setup.exe from build\ artifacts.

#ifndef MyAppVersion
  #define MyAppVersion "1.1.2"
#endif
#define MyAppName "Window Anti-Pop Adaptive DAC"
#define MyAppPublisher "Biribiribzzt"
#define MyAppURL "https://github.com/Biribiribzzt/Window-Anti-Pop-Adaptive-DAC-Driver"
#define MyConfiguratorExe "antipop_dac_configurator.exe"
#define MyTrayExe "antipop_dac_tray.exe"
#define MyCliExe "antipop_dac_cli.exe"

[Setup]
AppId={{8D6B5F2E-3A91-4E5B-9A41-2C6F8C2A7D90}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppPublisher={#MyAppPublisher}
AppPublisherURL={#MyAppURL}
AppSupportURL={#MyAppURL}
AppUpdatesURL={#MyAppURL}
DefaultDirName={autopf}\{#MyAppName}
DefaultGroupName={#MyAppName}
DisableProgramGroupPage=yes
LicenseFile=..\LICENSE
OutputDir=..\dist
OutputBaseFilename=AntiPopDac-v{#MyAppVersion}-win64-Setup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
UninstallDisplayIcon={app}\{#MyConfiguratorExe}

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "Create a &Desktop shortcut for the DAC Configurator"; GroupDescription: "Additional shortcuts:"; Flags: unchecked
Name: "autostart"; Description: "Start the Anti-Pop Tray bridge automatically with Windows"; GroupDescription: "Startup options:"

[Files]
Source: "..\build\{#MyConfiguratorExe}"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\build\{#MyTrayExe}"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\build\{#MyCliExe}"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\build\wdi-simple.exe"; DestDir: "{app}"; Flags: ignoreversion skipifsourcedoesntexist
Source: "..\README.md"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\LICENSE"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\scripts\rollback_usbaudio2.ps1"; DestDir: "{app}\scripts"; Flags: ignoreversion

[Icons]
Name: "{group}\Anti-Pop DAC Configurator"; Filename: "{app}\{#MyConfiguratorExe}"
Name: "{group}\Anti-Pop DAC Tray"; Filename: "{app}\{#MyTrayExe}"
Name: "{group}\Uninstall {#MyAppName}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\Anti-Pop DAC Configurator"; Filename: "{app}\{#MyConfiguratorExe}"; Tasks: desktopicon

[Registry]
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "AntiPopDacTray"; ValueData: """{app}\{#MyTrayExe}"""; Flags: uninsdeletevalue; Tasks: autostart
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "EchoAUac2Tray"; Flags: deletevalue; Tasks: autostart

[Run]
Filename: "{app}\{#MyConfiguratorExe}"; Description: "Launch Anti-Pop DAC Configurator (bind DAC & check VB-Cable)"; Flags: nowait postinstall skipifsilent runasoriginaluser

[Code]
procedure KillRunningBinaries();
var
  ResultCode: Integer;
begin
  Exec('taskkill.exe', '/F /IM antipop_dac_tray.exe', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Exec('taskkill.exe', '/F /IM echoa_uac2_tray.exe', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Exec('taskkill.exe', '/F /IM antipop_dac_configurator.exe', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
end;

function InitializeSetup(): Boolean;
begin
  KillRunningBinaries();
  Result := True;
end;

function InitializeUninstall(): Boolean;
begin
  KillRunningBinaries();
  Result := True;
end;
