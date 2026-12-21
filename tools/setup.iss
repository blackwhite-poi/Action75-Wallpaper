#ifndef PayloadDir
  #error Use tools/package.ps1 to stage the release payload.
#endif
#ifdef QaId
  #define AppName "Action75 Wallpaper QA " + QaId
  #define InstallId "Action75WallpaperQA-" + QaId
  #define Registration "Action75WallpaperQA-" + QaId + "_is1"
  #define InstallFolder "ACTION75-QA-" + QaId
  #define InstallerName "Action75-Wallpaper-QA-Setup"
#else
  #define AppName "Action75 Wallpaper"
  #define InstallId "{{81CCDD80-9A70-4694-94EB-AC6D96651B70}"
  #define Registration "{81CCDD80-9A70-4694-94EB-AC6D96651B70}_is1"
  #define InstallFolder "ACTION75"
  #define InstallerName "Action75-Wallpaper-Setup"
#endif
[Setup]
AppId={#InstallId}
AppName={#AppName}
AppVersion={#AppVersion}
DefaultDirName={localappdata}\Programs\{#InstallFolder}
DefaultGroupName={#AppName}
UsePreviousGroup=no
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.19041
DisableDirPage=no
DisableProgramGroupPage=yes
OutputDir=..\release
OutputBaseFilename={#InstallerName}-{#AppVersion}-x64
SetupIconFile={#PayloadDir}\assets\app.ico
VersionInfoDescription={#AppName}
VersionInfoProductName={#AppName}
VersionInfoVersion={#AppVersion}
UninstallDisplayName={#AppName}
UninstallDisplayIcon={app}\dist\Action75Manager\Action75Manager.exe
Compression=lzma2/fast
SolidCompression=yes
WizardStyle=modern
#ifdef QaId
CloseApplications=no
#else
CloseApplications=yes
#endif
RestartApplications=no

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"
Name: "chinesesimp"; MessagesFile: "compiler:Languages\ChineseSimplified.isl"

[Files]
Source: "{#PayloadDir}\*"; DestDir: "{app}"; Excludes: "\wallpapers-native\*"; Flags: ignoreversion recursesubdirs createallsubdirs
#include PackEntries

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; Flags: unchecked

#ifndef QaId
[InstallDelete]
Type: files; Name: "{userprograms}\ACTION75\ACTION75.lnk"; Check: HasPreviousInstall
Type: dirifempty; Name: "{userprograms}\ACTION75"; Check: HasPreviousInstall
Type: files; Name: "{autodesktop}\ACTION75.lnk"; Check: HasPreviousInstall
#endif

[Icons]
Name: "{group}\{#AppName}"; Filename: "{app}\dist\Action75Manager\Action75Manager.exe"; WorkingDir: "{app}"
Name: "{autodesktop}\{#AppName}"; Filename: "{app}\dist\Action75Manager\Action75Manager.exe"; WorkingDir: "{app}"; Tasks: desktopicon

#ifndef QaId
[Run]
Filename: "{app}\dist\Action75Manager\Action75Manager.exe"; Description: "{cm:LaunchProgram,{#AppName}}"; Flags: nowait postinstall skipifsilent

#endif

[Code]
#ifndef QaId
function HasPreviousInstall: Boolean;
begin
  Result := RegKeyExists(HKCU, 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{81CCDD80-9A70-4694-94EB-AC6D96651B70}_is1');
end;

#endif

var
  UpdateParent: Integer;
  UpdateToken, UpdateDir, UpdateManager, PreservedPacks: String;
  ResumePanel, Installed: Boolean;
  PreviousVersion, AllowedPacks: String;
  ShelteredPacks: TArrayOfString;

function MatchesFile(Path, Expected: String): Boolean;
begin
  Result := False;
  if not FileExists(Path) then exit;
  try
    Result := CompareText(GetSHA256OfFile(Path), Expected) = 0;
  except
    Log('Cannot verify installed wallpaper file: ' + Path);
  end;
end;

function PublicWater(Dir: String): Boolean;
begin
  { Public 1.1.0, both published settings revisions (0.4.1 and later),
    CRLF and LF checkouts. User profiles live outside this directory. }
  Result :=
    (MatchesFile(Dir + 'manifest.json', '8ffa6d9c24b65643f9a7b93c671e3f16b3edeb08575a620eb312404d524021f4') or
     MatchesFile(Dir + 'manifest.json', '3a2709728c2f221849b2f461dc94a471c87ada8a915da81ec27afc32f577fa0d')) and
    MatchesFile(Dir + 'preview.png', 'c4a5efedced5a073724e82be514d2f4ad3c1370bdcac3a0f29baccfb2f5c76cb') and
    (MatchesFile(Dir + 'settings.json', '386f80cf6723c17de949f950ebcb57720667df3a72f150db70329720b5231bad') or
     MatchesFile(Dir + 'settings.json', '670176bede7fe6b38becbd5a21e7e6a987140d3ff7ee68ef5f3afa6c28f8af79') or
     MatchesFile(Dir + 'settings.json', '3361e7c565b2801755639a5944e73ed21f64049db8fdacc3502a352114275f50') or
     MatchesFile(Dir + 'settings.json', 'b80cd25463a287fd04fe8d12efa3028789953b929892b26f933a54307e8fe6f9')) and
    MatchesFile(Dir + 'wallpaper.dll', 'b8723f537e76c780c29b121ec64956210ef1fcaf8bdfd3327a0e55155414ca8d');
end;

function CanInstallPack(Id, LicenseHash: String): Boolean;
var
  PackDir, Token: String;
begin
  { Inno can evaluate Check separately for each file. Decide once before
    copying the first file so the new manifest cannot change the decision. }
  Token := '|' + Id + '|';
  Result := Pos(Token, AllowedPacks) > 0;
  if Result or (Pos(Token, PreservedPacks) > 0) then exit;
  PackDir := ExpandConstant('{app}\wallpapers-native\') + Id + '\';
  Result := not DirExists(PackDir + '.action75-versions');
  if Result and (LicenseHash <> '') and FileExists(PackDir + 'manifest.json') then
    Result := ((Id = 'stillwater') and PublicWater(PackDir)) or
              MatchesFile(PackDir + 'LICENSE.txt', LicenseHash);
  if Result then
    AllowedPacks := AllowedPacks + Token
  else begin
    if PreservedPacks = '' then PreservedPacks := '|';
    PreservedPacks := PreservedPacks + Id + '|';
    Log('Preserving imported wallpaper instead of installing same-ID bundle: ' + Id);
  end;
end;

{ Old Inno logs still own e.g. stillwater\manifest.json even if this
  installer skipped the imported replacement. Temporarily rename the entire
  folder on the same volume, keeping revisions and sidecar files together. }
function RestoreImportedPacks: Boolean;
var
  I: Integer;
  Dir: String;
begin
  Result := True;
  for I := GetArrayLength(ShelteredPacks) - 1 downto 0 do begin
    Dir := ShelteredPacks[I];
    if Dir <> '' then begin
      if RenameFile(Dir + '.action75-keep', Dir) then begin
        ShelteredPacks[I] := '';
        Log('Restored imported wallpaper: ' + Dir);
      end else begin
        Log('Imported wallpaper safely retained at: ' + Dir + '.action75-keep');
        Result := False;
      end;
    end;
  end;
end;

procedure ProtectImportedPack(Id, LicenseHash: String);
var
  Dir: String;
  I: Integer;
begin
  if CanInstallPack(Id, LicenseHash) then exit;
  Dir := ExpandConstant('{app}\wallpapers-native\') + Id;
  I := GetArrayLength(ShelteredPacks);
  SetArrayLength(ShelteredPacks, I + 1);
  if not RenameFile(Dir, Dir + '.action75-keep') then
    RaiseException('Cannot protect imported wallpaper: ' + Dir);
  ShelteredPacks[I] := Dir;
  Log('Protected imported wallpaper from previous uninstall logs: ' + Dir);
end;

procedure DeinitializeUninstall;
begin
  if not RestoreImportedPacks then begin
    if ActiveLanguage = 'chinesesimp' then
      SuppressibleMsgBox('导入的壁纸已保留在 wallpapers-native 下以 .action75-keep 结尾的文件夹内，请检查同名目录后恢复原名。', mbError, MB_OK, IDOK)
    else
      SuppressibleMsgBox('Imported wallpapers were saved in wallpapers-native with a .action75-keep suffix. Resolve any name conflicts before restoring the original names.', mbError, MB_OK, IDOK);
  end;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  Args, Message: String;
  Code: Integer;
begin
  if CurUninstallStep = usPostUninstall then begin
    RestoreImportedPacks;
    exit;
  end;
  if CurUninstallStep <> usUninstall then exit;
  Args := '--uninstall-session';
#ifdef QaId
  Args := Args + ' {#QaId}';
#endif
  if not Exec(ExpandConstant('{app}\dist\Action75Manager\Action75Manager.exe'),
              Args, ExpandConstant('{app}'), SW_HIDE, ewWaitUntilTerminated, Code) or (Code <> 0) then begin
    Message := 'ACTION75 could not close its session. Close the controller and player, then retry uninstalling.';
    if ActiveLanguage = 'chinesesimp' then
      Message := '请完全退出 Action75 Wallpaper 后重试卸载。';
    Log(Message);
    SuppressibleMsgBox(Message, mbError, MB_OK, IDOK);
    Abort;
  end;
  try
#include PackEntries + ".protect.iss"
  except
    Message := GetExceptionMessage;
    RestoreImportedPacks;
    Log(Message);
    SuppressibleMsgBox(Message, mbError, MB_OK, IDOK);
    Abort;
  end;
end;

function OpenProcess(Access: Cardinal; Inherit: Boolean; Pid: Cardinal): Integer;
  external 'OpenProcess@kernel32.dll stdcall';
function QueryFullProcessImageName(Process: Integer; Flags: Cardinal; Buffer: String; var Size: Cardinal): Boolean;
  external 'QueryFullProcessImageNameW@kernel32.dll stdcall';
function OpenEvent(Access: Cardinal; Inherit: Boolean; Name: String): Integer;
  external 'OpenEventW@kernel32.dll stdcall';
function SetEvent(Event: Integer): Boolean;
  external 'SetEvent@kernel32.dll stdcall';
function WaitForSingleObject(Handle: Integer; Milliseconds: Cardinal): Cardinal;
  external 'WaitForSingleObject@kernel32.dll stdcall';
function CloseHandle(Handle: Integer): Boolean;
  external 'CloseHandle@kernel32.dll stdcall';

function SameDir(A, B: String): Boolean;
begin
  Result := CompareText(RemoveBackslashUnlessRoot(ExpandFileName(A)),
                        RemoveBackslashUnlessRoot(ExpandFileName(B))) = 0;
end;

function InitializeSetup: Boolean;
var
  Pid, I: Integer;
  Count, OldMS, OldLS, NewMS, NewLS: Cardinal;
  ImagePath: String;
begin
  Result := True;
  if ExpandConstant('{param:A75UPDATE|}') = '' then exit;
  Result := False;
  UpdateToken := ExpandConstant('{param:A75READY|}');
  if Length(UpdateToken) <> 32 then exit;
  for I := 1 to Length(UpdateToken) do
    if Pos(UpdateToken[I], '0123456789abcdef') = 0 then exit;
  if not RegQueryStringValue(HKCU64,
     'Software\Microsoft\Windows\CurrentVersion\Uninstall\{#Registration}',
     'InstallLocation', UpdateDir) then exit;
  if not SameDir(UpdateDir, ExpandConstant('{param:DIR|}')) then exit;
  UpdateManager := AddBackslash(UpdateDir) + 'dist\Action75Manager\Action75Manager.exe';
  if not GetVersionNumbers(UpdateManager, OldMS, OldLS) then exit;
  if not GetVersionNumbers(ExpandConstant('{srcexe}'), NewMS, NewLS) then exit;
  if (NewMS < OldMS) or ((NewMS = OldMS) and (NewLS <= OldLS)) then exit;
  Pid := StrToIntDef(ExpandConstant('{param:A75PARENT|0}'), 0);
  if Pid <= 0 then exit;
  UpdateParent := OpenProcess($101000, False, Pid);
  if UpdateParent = 0 then exit;
  Count := 32768;
  SetLength(ImagePath, Count);
  if not QueryFullProcessImageName(UpdateParent, 0, ImagePath, Count) then exit;
  SetLength(ImagePath, Count);
  Result := SameDir(UpdateManager, ImagePath);
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  Event, Code: Integer;
  OldDir: String;
begin
  Result := '';
  { Record the previous registered installation, including manual upgrades.
    A fresh install must not inherit a notice from leftover user data. }
  PreviousVersion := '';
  if RegQueryStringValue(HKCU64,
     'Software\Microsoft\Windows\CurrentVersion\Uninstall\{#Registration}',
     'InstallLocation', OldDir) and SameDir(OldDir, WizardDirValue) and
     FileExists(AddBackslash(OldDir) + 'dist\Action75Manager\Action75Manager.exe') then
    RegQueryStringValue(HKCU64,
      'Software\Microsoft\Windows\CurrentVersion\Uninstall\{#Registration}',
      'DisplayVersion', PreviousVersion);
  if UpdateToken = '' then exit;
  if not SameDir(UpdateDir, WizardDirValue) then begin
    Result := 'The selected directory differs from the registered installation.';
    exit;
  end;
  Event := OpenEvent(2, False, 'Local\Action75Update-' + UpdateToken);
  if Event = 0 then begin
    Result := 'The controller update session has expired.';
    exit;
  end;
  try
    if not SetEvent(Event) then begin
      Result := 'Cannot acknowledge the controller update.';
      exit;
    end;
  finally
    CloseHandle(Event);
  end;
  if WaitForSingleObject(UpdateParent, 45000) <> 0 then begin
    Result := 'The controller did not exit. Installation was cancelled.';
    exit;
  end;
  ResumePanel := True;
  if not Exec(UpdateManager, '--update-stop ' + UpdateToken, UpdateDir, SW_HIDE,
              ewWaitUntilTerminated, Code) or (Code <> 0) then
    Result := 'The installed player could not be stopped safely.';
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  Packs, Message: String;
begin
  if CurStep <> ssPostInstall then exit;
  Installed := True;
  ForceDirectories(ExpandConstant('{app}\data'));
  if not SaveStringToFile(ExpandConstant('{app}\data\release-installed.txt'),
     PreviousVersion + '|{#AppVersion}', False) then
    Log('Could not save the version transition for the release notice.');
  if PreservedPacks <> '' then begin
    Packs := Copy(PreservedPacks, 2, Length(PreservedPacks) - 2);
    StringChangeEx(Packs, '|', ', ', True);
    ForceDirectories(ExpandConstant('{app}\data'));
    if not SaveStringToFile(ExpandConstant('{app}\data\preserved-wallpapers.txt'), Packs, False) then
      Log('Could not save the preserved wallpaper notice.');
    if not WizardSilent then begin
      Message := 'Kept your imported wallpapers with these IDs: ' + Packs;
      if ActiveLanguage = 'chinesesimp' then
        Message := '已保留你导入的同款壁纸：' + Packs;
      SuppressibleMsgBox(Message, mbInformation, MB_OK, IDOK);
    end;
  end;
end;

procedure DeinitializeSetup;
var
  Code: Integer;
  Args: String;
begin
  if UpdateParent <> 0 then CloseHandle(UpdateParent);
  if ResumePanel then begin
    Args := '--update-restore ' + UpdateToken;
    if not Installed then Args := Args + ' --update-failed';
    if not Exec(UpdateManager, Args, UpdateDir, SW_HIDE,
                ewWaitUntilTerminated, Code) or (Code <> 0) then begin
      Log('The update could not restore the original session.');
      SuppressibleMsgBox('Could not restore the previous wallpaper session. Open the controller to retry.',
                         mbError, MB_OK, IDOK);
    end;
  end;
end;
