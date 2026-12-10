; AirScreen Inno Setup Installer Script (Windows 10 1607 build 14393 through Windows 11)
[Setup]
AppId={{89C45210-71A2-4B99-9C31-5512A8B01809}
AppName=AirScreen 无线扩展副屏
AppVersion=1.6.3
AppPublisher=AirScreen Project
DefaultDirName={autopf}\AirScreen
DefaultGroupName=AirScreen
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.14393
PrivilegesRequired=admin
PrivilegesRequiredOverridesAllowed=dialog
OutputDir=..\dist
OutputBaseFilename=AirScreen_Setup_v1.6.3_x64
SetupIconFile=..\ui\AirScreen.App\Assets\AirScreen.ico
UninstallDisplayIcon={app}\AirScreen.exe
Compression=lzma2/ultra64
SolidCompression=yes
WizardStyle=modern
; --- 1.0.2 安装健壮性补丁 ---
; 不再沿用安装记录里可能已失效/不可写的旧路径（"无法创建目录"的最常见诱因）
UsePreviousAppDir=no
; 失败时一定留下日志：%TEMP%\Setup Log <日期>.txt
SetupLogging=yes
; 安装前尽量关掉占用文件的旧进程，避免"无法写入/创建"类误报
CloseApplications=yes
RestartApplications=no
AllowNoIcons=yes

[Languages]
Name: "chinesesimplified"; MessagesFile: "compiler:Languages\ChineseSimplified.isl"

[Dirs]
; 显式声明目录，创建失败即可在日志里精确定位是哪一级
Name: "{app}"
Name: "{app}\android"
Name: "{app}\driver"
Name: "{app}\scripts"
Name: "{app}\tools"

[Files]
Source: "..\dist\AirScreen\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "..\scripts\install_driver.ps1"; DestDir: "{app}\scripts"; Flags: ignoreversion

[Tasks]
Name: "autostart"; Description: "开机自动启动 AirScreen（可在软件内自由选择自动启动拓展副屏或键鼠共享）"; GroupDescription: "附加选项:"; Flags: checkedonce

[Registry]
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "AirScreen"; ValueData: """{app}\AirScreen.exe"" --autostart"; Tasks: autostart; Flags: uninsdeletevalue

[Icons]
Name: "{group}\AirScreen 无线扩展副屏"; Filename: "{app}\AirScreen.exe"
Name: "{autodesktop}\AirScreen 无线扩展副屏"; Filename: "{app}\AirScreen.exe"

[Run]
Filename: "powershell.exe"; Parameters: "-ExecutionPolicy Bypass -WindowStyle Hidden -File ""{app}\scripts\install_driver.ps1"" -Action install"; StatusMsg: "正在配置通用虚拟显示分辨率与防火墙规则..."; Flags: runhidden
Filename: "{app}\AirScreen.exe"; Description: "立即启动 AirScreen 无线扩展副屏"; Flags: nowait postinstall skipifsilent

[Code]
function CanCreateDir(const Dir: string): Boolean;
var
  Probe: string;
begin
  Result := False;
  { 目录已存在且确实是目录，视为可写 }
  if DirExists(Dir) then
  begin
    Result := True;
    Exit;
  end;
  { 目录位置被同名文件占用 }
  if FileExists(Dir) then
    Exit;
  try
    { 尝试真正创建目录，成功即代表有权限 }
    ForceDirectories(Dir);
    if DirExists(Dir) then
    begin
      Probe := AddBackslash(Dir) + '.airscreen_write_test';
      if SaveStringToFile(Probe, 'test', False) then
      begin
        DeleteFile(Probe);
        Result := True;
      end;
    end;
  except
    Result := False;
  end;
end;

function NextButtonClick(CurPageID: Integer): Boolean;
begin
  Result := True;
  if CurPageID = wpSelectDir then
  begin
    if FileExists(WizardForm.DirEdit.Text) then
    begin
      MsgBox('目标路径被一个同名文件占用：' + #13#10 + WizardForm.DirEdit.Text + #13#10#13#10 +
             '请先删除该文件，或改选其它目录。', mbError, MB_OK);
      Result := False;
      Exit;
    end;
    if not CanCreateDir(WizardForm.DirEdit.Text) then
    begin
      if MsgBox('无法在此目录创建文件夹（可能没有写入权限或被安全软件拦截）：' + #13#10 +
                WizardForm.DirEdit.Text + #13#10#13#10 +
                '是否改为安装到当前用户的本地目录：' + #13#10 +
                '（点"是"继续装到 C:\Users\<用户名>\AppData\Local\Programs\AirScreen）',
                mbConfirmation, MB_YESNO) = IDYES then
      begin
        WizardForm.DirEdit.Text := ExpandConstant('{localappdata}\Programs\AirScreen');
        Result := True;
      end
      else
        Result := False;
    end;
  end;
end;
