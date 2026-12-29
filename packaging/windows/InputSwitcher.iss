#ifndef MyAppVersion
  #define MyAppVersion "1.0.0"
#endif

#ifndef StageDir
  #define StageDir "..\..\build-win64\stage-v33"
#endif

#ifndef StageDirV32
  #define StageDirV32 StageDir
#endif

#ifndef OutputDir
  #define OutputDir "..\..\build-win64\dist"
#endif

[Setup]
AppId={{D9C82B64-37D5-4E6B-8C44-7F3E2A91B401}
AppName=InputSwitcher for OBS Studio
AppVersion={#MyAppVersion}
AppVerName=InputSwitcher {#MyAppVersion} (Windows x64)
AppPublisher=InputSwitcher
AppPublisherURL=https://inputswitcher.app
AppSupportURL=https://inputswitcher.app
AppUpdatesURL=https://github.com/Khris-Taylor/InputSwitcher/releases
SetupIconFile=inputswitcher.ico
DefaultDirName={commonappdata}\obs-studio\plugins\obs-inputswitcher
DisableDirPage=no
DisableProgramGroupPage=yes
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
PrivilegesRequired=admin
PrivilegesRequiredOverridesAllowed=dialog
OutputDir={#OutputDir}
OutputBaseFilename=InputSwitcher-{#MyAppVersion}-Windows-x64-Setup
Compression=lzma2/normal
SolidCompression=yes
WizardStyle=modern
UninstallDisplayName=InputSwitcher for OBS Studio
UninstallDisplayIcon={uninstallexe}
ChangesEnvironment=no

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"
Name: "brazilianportuguese"; MessagesFile: "compiler:Languages\BrazilianPortuguese.isl"

[Messages]
english.BeveledLabel=InputSwitcher {#MyAppVersion} - OBS Studio 32+
brazilianportuguese.BeveledLabel=InputSwitcher {#MyAppVersion} - OBS Studio 32+

[Files]
; OBS 33+ unified layout: obs-inputswitcher.dll at plugin root + data\
Source: "{#StageDir}\obs-inputswitcher.dll"; DestDir: "{code:GetPluginTargetDir}"; Check: not IsObs32Layout; Flags: ignoreversion
; OBS 32 legacy layout: bin\64bit\obs-inputswitcher.dll + data\
Source: "{#StageDirV32}\obs-inputswitcher.dll"; DestDir: "{code:GetPluginTargetDir}\bin\64bit"; Check: IsObs32Layout; Flags: ignoreversion
; Shared data files (manifest.json + locale\*.ini)
Source: "{#StageDir}\data\*"; DestDir: "{code:GetPluginTargetDir}\data"; Flags: ignoreversion recursesubdirs createallsubdirs

[Code]
var
  ModePage: TInputOptionWizardPage;
  PortableDirPage: TInputDirWizardPage;
  DetectedObsMajor: Word;
  DetectedObsVersionStr: String;
  UseObs32LegacyLayout: Boolean;

function TryReadObsVersion(const ObsExePath: String; var MajorOut: Word; var VerStrOut: String): Boolean;
var
  MS, LS: Cardinal;
  Minor, Build, Rev: Word;
begin
  Result := False;
  if not FileExists(ObsExePath) then
    Exit;
  if GetVersionNumbers(ObsExePath, MS, LS) then
  begin
    MajorOut := MS shr 16;
    Minor := MS and $FFFF;
    Build := LS shr 16;
    Rev := LS and $FFFF;
    VerStrOut := Format('%d.%d.%d.%d', [MajorOut, Minor, Build, Rev]);
    Result := True;
  end;
end;

function FindStandardObsExe(): String;
var
  RegDir, Candidate: String;
begin
  Result := '';
  if RegQueryStringValue(HKLM64, 'SOFTWARE\OBS Studio', '', RegDir) then
  begin
    Candidate := AddBackslash(RegDir) + 'bin\64bit\obs64.exe';
    if FileExists(Candidate) then
    begin
      Result := Candidate;
      Exit;
    end;
  end;
  Candidate := ExpandConstant('{commonpf64}\obs-studio\bin\64bit\obs64.exe');
  if FileExists(Candidate) then
  begin
    Result := Candidate;
    Exit;
  end;
end;

function IsObs32Layout(): Boolean;
begin
  Result := UseObs32LegacyLayout;
end;

function GetPluginTargetDir(Param: String): String;
begin
  if ModePage.SelectedValueIndex = 1 then
  begin
    if UseObs32LegacyLayout then
      Result := AddBackslash(PortableDirPage.Values[0]) + 'config\obs-studio\plugins\obs-inputswitcher'
    else
      Result := AddBackslash(PortableDirPage.Values[0]) + 'plugins\obs-inputswitcher';
  end
  else
  begin
    Result := WizardDirValue;
  end;
end;

procedure InitializeWizard();
begin
  UseObs32LegacyLayout := False;
  DetectedObsMajor := 0;
  DetectedObsVersionStr := '';

  ModePage := CreateInputOptionPage(
    wpWelcome,
    'OBS Studio Installation Type',
    'Choose whether to install into standard OBS Studio or a Portable OBS folder.',
    'Select the OBS Studio target environment:',
    True,
    False
  );
  ModePage.Add('Standard OBS Studio (ProgramData shared plugins folder — recommended)');
  ModePage.Add('Portable OBS Studio (custom OBS folder containing bin\64bit\obs64.exe)');
  ModePage.SelectedValueIndex := 0;

  PortableDirPage := CreateInputDirPage(
    ModePage.ID,
    'Portable OBS Studio Folder',
    'Select the root folder of your Portable OBS Studio installation.',
    'This folder must contain bin\64bit\obs64.exe (OBS 32.0 or newer).',
    False,
    ''
  );
  PortableDirPage.Add('');
  if DirExists('C:\OBS32-Portable') then
    PortableDirPage.Values[0] := 'C:\OBS32-Portable';
end;

function ShouldSkipPage(PageID: Integer): Boolean;
begin
  Result := False;
  if PageID = PortableDirPage.ID then
    Result := (ModePage.SelectedValueIndex <> 1)
  else if PageID = wpSelectDir then
    Result := (ModePage.SelectedValueIndex = 1);
end;

function NextButtonClick(CurPageID: Integer): Boolean;
var
  ObsExe: String;
begin
  Result := True;
  if CurPageID = ModePage.ID then
  begin
    if ModePage.SelectedValueIndex = 0 then
    begin
      ObsExe := FindStandardObsExe();
      if TryReadObsVersion(ObsExe, DetectedObsMajor, DetectedObsVersionStr) then
      begin
        if DetectedObsMajor < 32 then
        begin
          MsgBox(
            'InputSwitcher requires OBS Studio 32.0 or newer.' #13#10 +
            'Detected OBS Studio version: ' + DetectedObsVersionStr + ' (' + ObsExe + ').',
            mbError, MB_OK);
          Result := False;
          Exit;
        end;
        UseObs32LegacyLayout := (DetectedObsMajor = 32);
      end
      else
      begin
        UseObs32LegacyLayout := False;
      end;
    end;
  end
  else if CurPageID = PortableDirPage.ID then
  begin
    ObsExe := AddBackslash(PortableDirPage.Values[0]) + 'bin\64bit\obs64.exe';
    if not TryReadObsVersion(ObsExe, DetectedObsMajor, DetectedObsVersionStr) then
    begin
      MsgBox(
        'Could not find bin\64bit\obs64.exe inside:' #13#10 +
        PortableDirPage.Values[0],
        mbError, MB_OK);
      Result := False;
      Exit;
    end;
    if DetectedObsMajor < 32 then
    begin
      MsgBox(
        'InputSwitcher requires OBS Studio 32.0 or newer.' #13#10 +
        'Detected Portable OBS version: ' + DetectedObsVersionStr,
        mbError, MB_OK);
      Result := False;
      Exit;
    end;
    UseObs32LegacyLayout := (DetectedObsMajor = 32);
  end;
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  TargetDir, LegacyDll, LegacyBin64, LegacyBin: String;
begin
  if (CurStep = ssInstall) and (not UseObs32LegacyLayout) then
  begin
    TargetDir := GetPluginTargetDir('');
    LegacyDll := AddBackslash(TargetDir) + 'bin\64bit\obs-inputswitcher.dll';
    if FileExists(LegacyDll) then
    begin
      DeleteFile(LegacyDll);
      LegacyBin64 := AddBackslash(TargetDir) + 'bin\64bit';
      LegacyBin := AddBackslash(TargetDir) + 'bin';
      RemoveDir(LegacyBin64);
      RemoveDir(LegacyBin);
    end;
  end;
end;
