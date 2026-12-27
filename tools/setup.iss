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
#ifdef BetaBuild
  #define BuildSuffix "-beta"
  #define DisplayLabel AppName + " " + AppVersion + " Beta"
#else
  #define BuildSuffix ""
  #define DisplayLabel AppName
#endif
[Setup]
AppId={#InstallId}
AppName={#AppName}
AppVersion={#AppVersion}
#ifdef BetaBuild
AppVerName={#DisplayLabel}
#endif
DefaultDirName={localappdata}\Programs\{#InstallFolder}
DefaultGroupName={#AppName}
UsePreviousGroup=no
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.19041
DisableDirPage=no
DisableProgramGroupPage=yes
LicenseFile={#PayloadDir}\EULA.txt
OutputDir=..\release
OutputBaseFilename={#InstallerName}-{#AppVersion}{#BuildSuffix}-x64
SetupIconFile={#PayloadDir}\assets\app.ico
VersionInfoDescription={#DisplayLabel}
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

[CustomMessages]
english.UpdateAgreement=Action75 Wallpaper - License Agreement
chinesesimp.UpdateAgreement=Action75 Wallpaper - 软件许可协议
english.AcceptAgreement=I accept the agreement
chinesesimp.AcceptAgreement=我同意本协议
english.ContinueUpdate=Continue update
chinesesimp.ContinueUpdate=继续更新
english.CancelUpdate=Cancel update
chinesesimp.CancelUpdate=取消更新
english.AgreementRequired=You must accept the license agreement to install this version.
chinesesimp.AgreementRequired=请先同意软件许可协议，再安装此版本。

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
  ResumePanel, Installed, UpdateDeclined, PromptForUpdateAgreement: Boolean;
  ContinueUpdateButton: TNewButton;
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

{ FindNext in Pascal Script does not expose the Win32 error that ended the
  enumeration. Use the native calls to distinguish EOF from a read error. }
type
  TPackEntry = record
    Attributes: Cardinal;
    Times: array[0..5] of Cardinal;
    SizeHigh, SizeLow, Reserved0, Reserved1: Cardinal;
    Name: array[0..259] of Char;
    ShortName: array[0..13] of Char;
  end;

function FirstPackEntry(Path: String; var Item: TPackEntry): THandle;
  external 'FindFirstFileW@kernel32.dll stdcall';
function NextPackEntry(Search: THandle; var Item: TPackEntry): Boolean;
  external 'FindNextFileW@kernel32.dll stdcall';
function ClosePackSearch(Search: THandle): Boolean;
  external 'FindClose@kernel32.dll stdcall';

{ Count every entry, including empty directories. All expected files must
  also match their SHA-256 record. Never descend through a junction or link. }
function CountEntries(Dir: String; Depth: Integer; var Entries: Integer; var HasFiles: Boolean): Boolean;
var
  Item: TPackEntry;
  Search: THandle;
  I: Integer;
  Name: String;
begin
  Result := False;
  if Depth > 8 then exit;
  Search := FirstPackEntry(Dir + '*', Item);
  if Search = THandle(-1) then exit;
  try
    repeat
      Name := '';
      for I := 0 to 259 do begin
        if Item.Name[I] = #0 then break;
        Name := Name + Item.Name[I];
      end;
      if (Name <> '.') and (Name <> '..') then begin
        Entries := Entries + 1;
        if (Entries > 512) or ((Item.Attributes and $400) <> 0) then exit;
        if (Item.Attributes and $10) <> 0 then begin
          if CompareText(Name, '.action75-versions') = 0 then exit;
          if not CountEntries(Dir + Name + '\', Depth + 1, Entries, HasFiles) then exit;
        end else begin
          if (Item.SizeHigh <> 0) or (Item.SizeLow > 16 * 1024 * 1024) then exit;
          HasFiles := True;
        end;
      end;
    until not NextPackEntry(Search, Item);
    Result := DLLGetLastError = 18; { ERROR_NO_MORE_FILES }
  finally
    ClosePackSearch(Search);
  end;
end;

function GetPackAttributes(Path: String): Cardinal;
  external 'GetFileAttributesW@kernel32.dll stdcall';

function CanReplaceFlatPack(Id, Dir: String): Boolean;
var
  Entries: Integer;
  Attributes: Cardinal;
  HasFiles: Boolean;
begin
  Result := False;
  Attributes := GetPackAttributes(RemoveBackslashUnlessRoot(Dir));
  if Attributes = $FFFFFFFF then begin
    Result := (DLLGetLastError = 2) or (DLLGetLastError = 3);
    exit;
  end;
  if (Attributes and $410) <> $10 then exit;
  Entries := 0;
  HasFiles := False;
  if not CountEntries(Dir, 0, Entries, HasFiles) then exit;
  { Old uninstall logs may leave a nested, entirely empty directory tree. }
  if not HasFiles then begin
    Result := True;
    exit;
  end;
#include PackEntries + ".stock.iss"
end;

function CanInstallPack(Id: String): Boolean;
var
  PackDir, Token: String;
begin
  { Inno can evaluate Check separately for each file. Decide once before
    copying the first file so the new manifest cannot change the decision. }
  Token := '|' + Id + '|';
  Result := Pos(Token, AllowedPacks) > 0;
  if Result or (Pos(Token, PreservedPacks) > 0) then exit;
  PackDir := ExpandConstant('{app}\wallpapers-native\') + Id + '\';
  Result := CanReplaceFlatPack(Id, PackDir);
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

procedure ProtectImportedPack(Id: String);
var
  Dir: String;
  I: Integer;
begin
  if CanInstallPack(Id) then exit;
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

procedure AgreementClick(Sender: TObject);
begin
  ContinueUpdateButton.Enabled := TNewCheckBox(Sender).Checked;
end;

{ Older controllers always use /VERYSILENT and allow just 45 seconds for
  handoff. Ask after handoff so the reader has unlimited time, while the
  original player is still running. Use the embedded license, not a file
  from the previous installation or a second copy of the agreement. }
function ConfirmUpdateAgreement: Boolean;
var
  Dialog: TSetupForm;
  Body: TNewMemo;
  Accept: TNewCheckBox;
  Cancel: TNewButton;
  Margin, ButtonWidth, ButtonTop: Integer;
begin
  Result := False;
#if VER >= EncodeVer(6,6,0)
  Dialog := CreateCustomForm(560, 366, True, True);
#else
  Dialog := CreateCustomForm;
  Dialog.ClientWidth := ScaleX(560);
  Dialog.ClientHeight := ScaleY(366);
#endif
  try
    Dialog.Caption := CustomMessage('UpdateAgreement');
    Margin := ScaleX(16);
    ButtonWidth := ScaleX(112);
    ButtonTop := Dialog.ClientHeight - ScaleY(42);

    Body := TNewMemo.Create(Dialog);
    Body.Parent := Dialog;
    Body.SetBounds(Margin, ScaleY(16), Dialog.ClientWidth - 2 * Margin, ButtonTop - ScaleY(28));
    Body.ReadOnly := True;
    Body.ScrollBars := ssVertical;
    Body.WordWrap := True;
    Body.Text := WizardForm.LicenseMemo.Text;
    if Trim(Body.Text) = '' then exit;

    Accept := TNewCheckBox.Create(Dialog);
    Accept.Parent := Dialog;
    Accept.SetBounds(Margin, ButtonTop, Dialog.ClientWidth - 3 * Margin - 2 * ButtonWidth - ScaleX(8), ScaleY(26));
    Accept.Caption := CustomMessage('AcceptAgreement');
    Accept.Checked := False;

    ContinueUpdateButton := TNewButton.Create(Dialog);
    ContinueUpdateButton.Parent := Dialog;
    ContinueUpdateButton.SetBounds(Dialog.ClientWidth - Margin - 2 * ButtonWidth - ScaleX(8),
                                   ButtonTop, ButtonWidth, ScaleY(26));
    ContinueUpdateButton.Caption := CustomMessage('ContinueUpdate');
    ContinueUpdateButton.Enabled := False;
    ContinueUpdateButton.ModalResult := mrOk;
    Accept.OnClick := @AgreementClick;

    Cancel := TNewButton.Create(Dialog);
    Cancel.Parent := Dialog;
    Cancel.SetBounds(Dialog.ClientWidth - Margin - ButtonWidth, ButtonTop, ButtonWidth, ScaleY(26));
    Cancel.Caption := CustomMessage('CancelUpdate');
    Cancel.Cancel := True;
    Cancel.ModalResult := mrCancel;
    Result := (Dialog.ShowModal = mrOk) and Accept.Checked;
  finally
    Dialog.Free;
    ContinueUpdateButton := nil;
  end;
end;

function InitializeSetup: Boolean;
var
  Pid, I: Integer;
  Count, OldMS, OldLS, NewMS, NewLS: Cardinal;
  ImagePath: String;
begin
  Result := False;
  { Inno skips wpLicense in both silent modes. Never infer acceptance
    from /SUPPRESSMSGBOXES, a previous installation or an update token. }
  PromptForUpdateAgreement := WizardSilent and (ExpandConstant('{param:ACCEPTEULA|}') <> '1');
  if ExpandConstant('{param:A75UPDATE|}') = '' then begin
    Result := not PromptForUpdateAgreement;
    if not Result then Log('Action75 EULA acceptance required');
    exit;
  end;
  if ExpandConstant('{param:A75UPDATE|}') <> '1' then exit;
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
  if not WizardSilent and not WizardForm.LicenseAcceptedRadio.Checked then begin
    Result := CustomMessage('AgreementRequired');
    exit;
  end;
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
  if PromptForUpdateAgreement and not ConfirmUpdateAgreement then begin
    UpdateDeclined := True;
    Log('Action75 EULA declined');
    Result := CustomMessage('AgreementRequired');
    exit;
  end;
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
    if not Installed and not UpdateDeclined then Args := Args + ' --update-failed';
    if not Exec(UpdateManager, Args, UpdateDir, SW_HIDE,
                ewWaitUntilTerminated, Code) or (Code <> 0) then begin
      Log('The update could not restore the original session.');
      SuppressibleMsgBox('Could not restore the previous wallpaper session. Open the controller to retry.',
                         mbError, MB_OK, IDOK);
    end;
  end;
end;
