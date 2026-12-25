; Inno Setup script for "HSMAdvisor Plugin for Fusion 360".
; Build with:  ISCC.exe HSMAdvisorPlugin.iss     (or run ..\build.ps1 -Package)
; Packages the files assembled by build.ps1 into ..\dist\HSMAdvisor Plugin.

#define MyName "HSMAdvisor Plugin for Fusion 360"
#define AddinName "HSMAdvisor Plugin"
; Version is single-sourced from the add-in manifest and passed by build.ps1 as
; /DMyVersion=<ver>. This fallback only applies when ISCC is run standalone.
#ifndef MyVersion
  #define MyVersion "0.0.0"
#endif
#define MyPublisher "UnperfektLab"
#define MyUrl "https://github.com/UnperfektLab/HSMAdvisor-Plugin-for-Fusion-360"
#define DistDir "..\dist\HSMAdvisor Plugin"

[Setup]
AppId={{A1B2C3D4-E5F6-47A8-B9C0-D1E2F3A4B5C6}
AppName={#MyName}
AppVersion={#MyVersion}
AppPublisher={#MyPublisher}
AppSupportURL={#MyUrl}
; Fusion add-ins live per-user under %APPDATA%; no admin needed.
PrivilegesRequired=lowest
DefaultDirName={userappdata}\Autodesk\Autodesk Fusion 360\API\AddIns\{#AddinName}
DisableDirPage=yes
DisableProgramGroupPage=yes
UninstallDisplayName={#MyName}
OutputDir=Output
OutputBaseFilename=HSMAdvisor-Plugin-for-Fusion360-Setup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
ArchitecturesInstallIn64BitMode=x64compatible
ArchitecturesAllowed=x64compatible

[Files]
Source: "{#DistDir}\{#AddinName}.dll";            DestDir: "{app}"; Flags: ignoreversion
Source: "{#DistDir}\HSMAdvisorIntegration.dll";   DestDir: "{app}"; Flags: ignoreversion
Source: "{#DistDir}\{#AddinName}.manifest";       DestDir: "{app}"; Flags: ignoreversion
Source: "{#DistDir}\AddInIcon.svg";               DestDir: "{app}"; Flags: ignoreversion
Source: "{#DistDir}\resources\HSMAdvisorPlugin\*";  DestDir: "{app}\resources\HSMAdvisorPlugin"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "{#DistDir}\README.md";                   DestDir: "{app}"; Flags: ignoreversion skipifsourcedoesntexist
Source: "{#DistDir}\LICENSE";                     DestDir: "{app}"; Flags: ignoreversion skipifsourcedoesntexist

; Obsolete files from earlier versions (apply_prefs.txt and settings.xml are migrated by the add-in).
[InstallDelete]
Type: files; Name: "{app}\HSMAdvisorPluginHost.exe"
Type: files; Name: "{app}\dpi_mode.txt"

; Remove the add-in folder, including the settings the add-in created, on uninstall.
[UninstallDelete]
Type: filesandordirs; Name: "{app}"

[Code]
const
  NL = #13#10;

// Software\HSMAdvisor\ExePath is written by the HSMAdvisor installer (HKCU per-user, HKLM all users,
// where the 32-bit installer's value lands in the 32-bit view).
function HSMAdvisorExeRegistered(): Boolean;
var
  Exe: String;
begin
  Result :=
    (RegQueryStringValue(HKCU, 'Software\HSMAdvisor', 'ExePath', Exe) and FileExists(Exe)) or
    (RegQueryStringValue(HKLM32, 'Software\HSMAdvisor', 'ExePath', Exe) and FileExists(Exe)) or
    (IsWin64 and RegQueryStringValue(HKLM64, 'Software\HSMAdvisor', 'ExePath', Exe) and FileExists(Exe));
end;

function HSMAdvisorInstalled(): Boolean;
begin
  Result :=
    HSMAdvisorExeRegistered() or
    FileExists(ExpandConstant('{localappdata}\Programs\HSMAdvisor\HSMAdvisorCore.dll')) or
    FileExists(ExpandConstant('{commonpf32}\HSMAdvisor\HSMAdvisorCore.dll')) or
    FileExists(ExpandConstant('{commonpf64}\HSMAdvisor\HSMAdvisorCore.dll'));
end;

function FusionPresent(): Boolean;
begin
  Result := DirExists(ExpandConstant('{userappdata}\Autodesk\Autodesk Fusion 360\API\AddIns'));
end;

function InitializeSetup(): Boolean;
begin
  Result := True;

  if not FusionPresent() then
    if MsgBox('Autodesk Fusion 360 was not detected for this user.' + NL +
              'The add-in will still be installed, but Fusion 360 must be installed to use it.' +
              NL + NL + 'Continue?', mbConfirmation, MB_YESNO) = IDNO then
    begin
      Result := False;
      Exit;
    end;

  if not HSMAdvisorInstalled() then
    if MsgBox('HSMAdvisor does not appear to be installed.' + NL +
              'This add-in requires HSMAdvisor (https://hsmadvisor.com/download) to be' +
              NL + 'installed and licensed on this PC.' + NL + NL +
              'Install the add-in anyway?', mbConfirmation, MB_YESNO) = IDNO then
      Result := False;
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if CurStep = ssPostInstall then
    MsgBox('Installed.' + NL + NL +
           'Restart Fusion 360. The "HSMAdvisor" button appears in the Manufacture' + NL +
           'workspace, in the Manage panel (Milling and Turning tabs).' + NL + NL +
           'If it does not load: Utilities > ADD-INS > Scripts and Add-Ins > HSMAdvisor Plugin > Run.',
           mbInformation, MB_OK);
end;
