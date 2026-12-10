; Inno Setup script for Alchemy (Windows x64 per-user desktop installer).
; Build with:
;   ISCC.exe /DAppVersion=0.1.0 /DSourceDir="dist\alchemy-win64" /DOutputDir="dist" packaging\windows\alchemy.iss

#ifndef AppVersion
  #define AppVersion "0.1.0"
#endif
#ifndef SourceDir
  #define SourceDir "..\..\dist\alchemy-win64"
#endif
#ifndef OutputDir
  #define OutputDir "..\..\dist"
#endif
#ifndef OutputBaseName
  #define OutputBaseName "Alchemy-" + AppVersion + "-windows-x64-setup"
#endif

[Setup]
AppId={{8F5E3B71-3F5D-4B46-A71E-76E1F4C93B01}
AppName=Alchemy
AppVersion={#AppVersion}
AppVerName=Alchemy {#AppVersion}
AppPublisher=Alchemy
AppPublisherURL=https://github.com/bojosos/transmute
AppSupportURL=https://github.com/bojosos/transmute/issues
DefaultDirName={localappdata}\Programs\Alchemy
DefaultGroupName=Alchemy
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=dialog
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
DisableProgramGroupPage=yes
SetupIconFile=..\icons\alchemy.ico
UninstallDisplayIcon={app}\Alchemy.exe
OutputDir={#OutputDir}
OutputBaseFilename={#OutputBaseName}
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
ChangesEnvironment=yes

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "Create a &Desktop shortcut"; GroupDescription: "Shortcuts:"
Name: "addtopath"; Description: "Add &alchemy-fx CLI to user PATH"; GroupDescription: "Command Line:"; Flags: checkedonce
Name: "associatedmg"; Description: "Open macOS &DMG disk images (.dmg) with Alchemy"; GroupDescription: "File Associations:"; Flags: checkedonce

[Registry]
Root: HKCU; Subkey: "Software\Classes\.dmg"; ValueType: string; ValueName: ""; ValueData: "Alchemy.DiskImage"; Flags: uninsdeletevalue; Tasks: associatedmg
Root: HKCU; Subkey: "Software\Classes\Alchemy.DiskImage"; ValueType: string; ValueName: ""; ValueData: "macOS Disk Image (Alchemy)"; Flags: uninsdeletekey; Tasks: associatedmg
Root: HKCU; Subkey: "Software\Classes\Alchemy.DiskImage\DefaultIcon"; ValueType: string; ValueName: ""; ValueData: "{app}\Alchemy.exe,0"; Tasks: associatedmg
Root: HKCU; Subkey: "Software\Classes\Alchemy.DiskImage\shell\open\command"; ValueType: string; ValueName: ""; ValueData: """{app}\Alchemy.exe"" ""%1"""; Tasks: associatedmg

[Files]
Source: "{#SourceDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{autoprograms}\Alchemy"; Filename: "{app}\Alchemy.exe"; WorkingDir: "{app}"; Comment: "Run ARM64 macOS applications on Windows"
Name: "{autodesktop}\Alchemy"; Filename: "{app}\Alchemy.exe"; WorkingDir: "{app}"; Tasks: desktopicon; Comment: "Run ARM64 macOS applications on Windows"

[Run]
Filename: "{app}\Alchemy.exe"; Description: "Launch Alchemy"; Flags: nowait postinstall skipifsilent

[Code]
const
  EnvKey = 'Environment';

function PathContains(const Paths, Entry: string): Boolean;
var
  UpperPaths, UpperEntry: string;
begin
  UpperPaths := ';' + UpperCase(Paths) + ';';
  UpperEntry := ';' + UpperCase(Entry) + ';';
  Result := Pos(UpperEntry, UpperPaths) > 0;
end;

procedure AddDirToUserPath(const Dir: string);
var
  Paths: string;
begin
  if not RegQueryStringValue(HKEY_CURRENT_USER, EnvKey, 'Path', Paths) then
    Paths := '';
  if not PathContains(Paths, Dir) then
  begin
    if (Length(Paths) > 0) and (Paths[Length(Paths)] <> ';') then
      Paths := Paths + ';';
    Paths := Paths + Dir;
    RegWriteExpandStringValue(HKEY_CURRENT_USER, EnvKey, 'Path', Paths);
  end;
end;

procedure RemoveDirFromUserPath(const Dir: string);
var
  Paths, UpperPaths, UpperDir: string;
  P: Integer;
begin
  if not RegQueryStringValue(HKEY_CURRENT_USER, EnvKey, 'Path', Paths) then
    Exit;
  UpperPaths := UpperCase(Paths);
  UpperDir := UpperCase(Dir);
  P := Pos(';' + UpperDir + ';', ';' + UpperPaths + ';');
  while P > 0 do
  begin
    if (P > 1) and (Paths[P - 1] = ';') then
      Delete(Paths, P - 1, Length(Dir) + 1)
    else if (P + Length(Dir) <= Length(Paths)) and (Paths[P + Length(Dir)] = ';') then
      Delete(Paths, P, Length(Dir) + 1)
    else
      Delete(Paths, P, Length(Dir));
    UpperPaths := UpperCase(Paths);
    P := Pos(';' + UpperDir + ';', ';' + UpperPaths + ';');
  end;
  RegWriteExpandStringValue(HKEY_CURRENT_USER, EnvKey, 'Path', Paths);
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if (CurStep = ssPostInstall) and WizardIsTaskSelected('addtopath') then
    AddDirToUserPath(ExpandConstant('{app}'));
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usPostUninstall then
    RemoveDirFromUserPath(ExpandConstant('{app}'));
end;
