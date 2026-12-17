; 3A 全能看图王（ApexPix）安装包脚本
; 使用 Inno Setup 7 编译：ISCC.exe installer\xpic.iss

#define MyAppName "3A 全能看图王"
#define MyAppVersion "1.0.1"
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

[Tasks]
Name: "assoc"; Description: "将「3A 全能看图王」关联为图片/设计稿文档的默认打开程序（安装完成后会再次确认）"; GroupDescription: "文件关联："; Flags: checkedonce
Name: "thumbs"; Description: "启用资源管理器缩略图（PSD / PDF / CDR / AI 等格式）"; GroupDescription: "资源管理器缩略图："; Flags: checkedonce
Name: "desktopicon"; Description: "创建桌面快捷方式"; GroupDescription: "附加图标："; Flags: unchecked

[Files]
Source: "..\bin\{#MyAppExeName}"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\bin\thumbprov.dll"; DestDir: "{app}"; Flags: ignoreversion restartreplace

[Icons]
Name: "{group}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"
Name: "{group}\卸载 {#MyAppName}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; Tasks: desktopicon

[Run]
Filename: "{app}\{#MyAppExeName}"; Parameters: "--register-thumbs"; Flags: runhidden; Tasks: thumbs; StatusMsg: "正在注册资源管理器缩略图..."
Filename: "{app}\{#MyAppExeName}"; Description: "运行 {#MyAppName}"; Flags: nowait postinstall skipifsilent
Filename: "{app}\{#MyAppExeName}"; Flags: nowait; Check: IsSilentMode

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

procedure InitAssocExts();
begin
  SetArrayLength(AssocExts, 36);
  AssocExts[0]  := '.jpg';  AssocExts[1]  := '.jpeg'; AssocExts[2]  := '.png';
  AssocExts[3]  := '.bmp';  AssocExts[4]  := '.gif';  AssocExts[5]  := '.webp';
  AssocExts[6]  := '.tif';  AssocExts[7]  := '.tiff'; AssocExts[8]  := '.ico';
  AssocExts[9]  := '.cur';  AssocExts[10] := '.heic'; AssocExts[11] := '.heif';
  AssocExts[12] := '.avif'; AssocExts[13] := '.jxr';  AssocExts[14] := '.qoi';
  AssocExts[15] := '.psd';  AssocExts[16] := '.psb';  AssocExts[17] := '.pdf';
  AssocExts[18] := '.ai';   AssocExts[19] := '.eps';  AssocExts[20] := '.ps';
  AssocExts[21] := '.svg';  AssocExts[22] := '.cdr';  AssocExts[23] := '.dxf';
  AssocExts[24] := '.emf';  AssocExts[25] := '.wmf';  AssocExts[26] := '.exr';
  AssocExts[27] := '.dds';  AssocExts[28] := '.cr2';  AssocExts[29] := '.cr3';
  AssocExts[30] := '.nef';  AssocExts[31] := '.arw';  AssocExts[32] := '.dng';
  AssocExts[33] := '.raf';  AssocExts[34] := '.orf';  AssocExts[35] := '.rw2';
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
      Msg := '安装已完成。' + Chr(13) + Chr(10) + Chr(13) + Chr(10) +
        '是否现在将「3A 全能看图王」设为图片与设计稿文档（JPG / PNG / PSD / PDF / AI / CDR 等 36 种格式）的默认打开程序？' +
        Chr(13) + Chr(10) + Chr(13) + Chr(10) +
        '选择“否”不影响软件使用；之后可在软件托盘中随时开启文件关联。';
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