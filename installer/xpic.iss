; 3A 全能看图王（ApexPix）安装包脚本
; 使用 Inno Setup 7 编译：ISCC.exe installer\xpic.iss

#define MyAppName "3A 全能看图王"
#define MyAppVersion "1.0.9"
#define MyAppPublisher "ApexPix"
#define MyAppURL "https://autoaiai.com/apexpix/"
#define MyAppSupportURL "https://github.com/AutoAiAi/ApexPix/issues"
#define MyAppUpdatesURL "https://github.com/AutoAiAi/ApexPix/releases"
#define MyAppExeName "ApexPix.exe"

[Setup]
AppId={{8B5E6D4C-2F71-4A9E-B3D5-7C1A9E6F2048}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppVerName={#MyAppName} {#MyAppVersion}
AppPublisher={#MyAppPublisher}
AppPublisherURL={#MyAppURL}
AppSupportURL={#MyAppSupportURL}
AppUpdatesURL={#MyAppUpdatesURL}
DefaultDirName={autopf}\ApexPix
DefaultGroupName={#MyAppName}
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
OutputDir=..\dist\ApexPix-{#MyAppVersion}-win-x64
OutputBaseFilename=ApexPix-{#MyAppVersion}-win-x64
SetupIconFile=..\src\app.ico
UninstallDisplayIcon={app}\{#MyAppExeName}
UninstallDisplayName={#MyAppName}
Compression=lzma2/ultra64
SolidCompression=yes
WizardStyle=modern
CloseApplications=yes
RestartApplications=no
AllowNoIcons=yes

[Languages]
Name: "chinesesimplified"; MessagesFile: "compiler:Languages\ChineseSimplified.isl"
Name: "english"; MessagesFile: "compiler:Default.isl"

[CustomMessages]
chinesesimplified.TaskAssocGroup=文件关联：
english.TaskAssocGroup=File association:
chinesesimplified.TaskAssocDesc=将「3A 全能看图王」关联为图片等格式的默认打开程序，不含 PDF 与 CAD 文件（安装完成后会再次确认）
english.TaskAssocDesc=Associate "3A 全能看图王" as the default app for images and similar formats, excluding PDF and CAD files (you can confirm after setup)
chinesesimplified.TaskThumbsGroup=资源管理器缩略图：
english.TaskThumbsGroup=Explorer thumbnails:
chinesesimplified.TaskThumbsDesc=启用资源管理器缩略图（PSD / PDF / CDR / AI 等格式）
english.TaskThumbsDesc=Enable Explorer thumbnails (PSD / PDF / CDR / AI, etc.)
chinesesimplified.TaskDesktopGroup=附加图标：
english.TaskDesktopGroup=Additional icons:
chinesesimplified.TaskDesktopDesc=创建桌面快捷方式
english.TaskDesktopDesc=Create a desktop shortcut
chinesesimplified.RegThumbStatus=正在注册资源管理器缩略图...
english.RegThumbStatus=Registering Explorer thumbnails...
chinesesimplified.LaunchApp=运行 3A 全能看图王
english.LaunchApp=Launch 3A 全能看图王
chinesesimplified.UninstallShortcut=卸载 3A 全能看图王
english.UninstallShortcut=Uninstall 3A 全能看图王
chinesesimplified.AssocPrompt=安装已完成。%n%n是否现在将「3A 全能看图王」设为图片等格式（JPG / PNG / PSD / AI / CDR 等 34 种格式，不含 PDF 与 CAD 文件）的默认打开程序？%n%n选择“否”不影响软件使用；PDF 与 DXF/DWG 等格式之后可在软件设置中单独勾选开启。
english.AssocPrompt=Setup is complete.%n%nDo you want to set "3A 全能看图王" as the default app for 34 image and similar formats (JPG / PNG / PSD / AI / CDR, etc., excluding PDF and CAD files)?%n%nChoosing No does not affect the app. PDF and DXF/DWG can be enabled separately later in Settings.

[Tasks]
Name: "assoc"; Description: "{cm:TaskAssocDesc}"; GroupDescription: "{cm:TaskAssocGroup}"; Flags: checkedonce
Name: "thumbs"; Description: "{cm:TaskThumbsDesc}"; GroupDescription: "{cm:TaskThumbsGroup}"; Flags: checkedonce
Name: "desktopicon"; Description: "{cm:TaskDesktopDesc}"; GroupDescription: "{cm:TaskDesktopGroup}"; Flags: unchecked

[Files]
Source: "..\bin\{#MyAppExeName}"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\bin\thumbprov.dll"; DestDir: "{app}"; Flags: ignoreversion restartreplace
Source: "..\LICENSE"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\NOTICE.md"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{group}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"
Name: "{group}\{cm:UninstallShortcut}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; Tasks: desktopicon

[Run]
Filename: "{app}\{#MyAppExeName}"; Parameters: "--register-thumbs"; Flags: runhidden; Tasks: thumbs; StatusMsg: "{cm:RegThumbStatus}"
Filename: "{app}\{#MyAppExeName}"; Description: "{cm:LaunchApp}"; Flags: nowait postinstall skipifsilent
Filename: "{app}\{#MyAppExeName}"; Flags: nowait; Check: IsSilentMode

[Registry]
Root: HKCU; Subkey: "Software\ApexPix"; ValueType: dword; ValueName: "Language"; ValueData: "0"; Check: ShouldWriteChineseLang
Root: HKCU; Subkey: "Software\ApexPix"; ValueType: dword; ValueName: "Language"; ValueData: "1"; Check: ShouldWriteEnglishLang

[UninstallRun]
Filename: "{app}\{#MyAppExeName}"; Parameters: "--unregister-thumbs"; Flags: runhidden; RunOnceId: "UnregisterThumbs"

[Code]
const
  SHCNE_ASSOCCHANGED = $08000000;
  SHCNF_IDLIST = 0;

procedure SHChangeNotify(wEventId: Integer; uFlags: UINT; dwItem1, dwItem2: Integer);
  external 'SHChangeNotify@shell32.dll stdcall';

var
  AssocExts: array of String;

function IsSilentMode(): Boolean;
begin
  Result := WizardSilent;
end;

function IsChineseLang(): Boolean;
begin
  Result := ActiveLanguage = 'chinesesimplified';
end;

function IsEnglishLang(): Boolean;
begin
  Result := ActiveLanguage = 'english';
end;

function ShouldWriteLanguage(): Boolean;
var
  v: DWORD;
begin
  // 已有用户配置或安装过语言选择时保留原设置，升级不重置
  Result := (not FileExists(ExpandConstant('{userappdata}\ApexPix\settings.ini'))) and
            (not RegQueryDWordValue(HKCU, 'Software\ApexPix', 'Language', v));
end;

function ShouldWriteChineseLang(): Boolean;
begin
  Result := ShouldWriteLanguage() and IsChineseLang();
end;

function ShouldWriteEnglishLang(): Boolean;
begin
  Result := ShouldWriteLanguage() and IsEnglishLang();
end;

procedure InitAssocExts();
begin
  // 安装时默认只关联图片等格式，不含 PDF 和 CAD（DXF/DWG）；
  // 需要关联这些格式可在软件「设置 → 格式关联」里手动勾选。
  SetArrayLength(AssocExts, 34);
  AssocExts[0]  := '.jpg';  AssocExts[1]  := '.jpeg'; AssocExts[2]  := '.png';
  AssocExts[3]  := '.bmp';  AssocExts[4]  := '.gif';  AssocExts[5]  := '.webp';
  AssocExts[6]  := '.tif';  AssocExts[7]  := '.tiff'; AssocExts[8]  := '.ico';
  AssocExts[9]  := '.cur';  AssocExts[10] := '.heic'; AssocExts[11] := '.heif';
  AssocExts[12] := '.avif'; AssocExts[13] := '.jxr';  AssocExts[14] := '.qoi';
  AssocExts[15] := '.psd';  AssocExts[16] := '.psb';
  AssocExts[17] := '.ai';   AssocExts[18] := '.eps';  AssocExts[19] := '.ps';
  AssocExts[20] := '.svg';  AssocExts[21] := '.cdr';
  AssocExts[22] := '.emf';  AssocExts[23] := '.wmf';  AssocExts[24] := '.exr';
  AssocExts[25] := '.dds';  AssocExts[26] := '.cr2';  AssocExts[27] := '.cr3';
  AssocExts[28] := '.nef';  AssocExts[29] := '.arw';  AssocExts[30] := '.dng';
  AssocExts[31] := '.raf';  AssocExts[32] := '.orf';  AssocExts[33] := '.rw2';
end;

procedure RegisterAssociations();
var
  i: Integer;
  ext, progId, exePath, cmd: String;
begin
  InitAssocExts();
  exePath := ExpandConstant('{app}\{#MyAppExeName}');
  for i := 0 to GetArrayLength(AssocExts) - 1 do
  begin
    ext := AssocExts[i];
    progId := 'ApexPix' + ext;
    RegWriteStringValue(HKCU, 'Software\Classes\' + ext, '', progId);
    RegWriteStringValue(HKCU, 'Software\Classes\' + progId, '', '3A 全能看图王');
    cmd := '"' + exePath + '" "%1"';
    RegWriteStringValue(HKCU, 'Software\Classes\' + progId + '\shell\open\command', '', cmd);
    RegWriteStringValue(HKCU, 'Software\Classes\' + progId + '\DefaultIcon', '', exePath + ',0');
    // 兼容改名前的旧文件关联缓存：Windows 的 UserChoice 可能仍指向 DoubaoPicViewer.<ext>。
    // 这里把旧 ProgID 同步指向新程序，避免旧 ProgID 丢失后每次打开都弹“选择一个应用”。
    RegWriteStringValue(HKCU, 'Software\Classes\DoubaoPicViewer' + ext, '', '3A 全能看图王');
    RegWriteStringValue(HKCU, 'Software\Classes\DoubaoPicViewer' + ext + '\shell\open\command', '', cmd);
    RegWriteStringValue(HKCU, 'Software\Classes\DoubaoPicViewer' + ext + '\DefaultIcon', '', exePath + ',0');
  end;
  SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, 0, 0);
end;

procedure UnregisterAssociations();
var
  i: Integer;
  ext, progId, cur: String;
begin
  InitAssocExts();
  for i := 0 to GetArrayLength(AssocExts) - 1 do
  begin
    ext := AssocExts[i];
    progId := 'ApexPix' + ext;
    if RegQueryStringValue(HKCU, 'Software\Classes\' + ext, '', cur) and
       ((CompareText(cur, progId) = 0) or (CompareText(cur, 'DoubaoPicViewer' + ext) = 0)) then
      RegDeleteKeyIncludingSubkeys(HKCU, 'Software\Classes\' + ext);
    RegDeleteKeyIncludingSubkeys(HKCU, 'Software\Classes\' + progId);
    RegDeleteKeyIncludingSubkeys(HKCU, 'Software\Classes\DoubaoPicViewer' + ext);
  end;
  SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, 0, 0);
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  Msg: String;
begin
  if CurStep = ssPostInstall then
  begin
    if WizardIsTaskSelected('assoc') then
    begin
      Msg := CustomMessage('AssocPrompt');
      if WizardSilent or (MsgBox(Msg, mbConfirmation, MB_YESNO) = IDYES) then
        RegisterAssociations();
    end;
  end;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usUninstall then
    UnregisterAssociations();
end;