; TethrLink Server Windows 安装器：
; 安装到 %PROGRAMFILES64%\TethrLink，写入 HKLM 卸载信息、全用户桌面/开始菜单快捷方式、
; App Paths 注册与开机 SYSTEM 服务；双击运行显示安装进度，自升级/静默调用时支持 /S。
!ifndef OUTFILE
  !define OUTFILE "dist\tethrlink-windows-x64.exe"
!endif
!ifndef BUNDLEDIR
  !define BUNDLEDIR "dist\tethrlink-win64"
!endif
!ifndef ICONFILE
  !define ICONFILE "qt-server\packaging\tethrlink-server.ico"
!endif
!ifndef VERSION
  !define VERSION "1.0.4"
!endif

!include "LogicLib.nsh"

Unicode true
OutFile "${OUTFILE}"
Icon "${ICONFILE}"
UninstallIcon "${ICONFILE}"
InstallDir "$PROGRAMFILES64\TethrLink"
InstallDirRegKey HKLM "Software\TethrLink" "InstallDir"
RequestExecutionLevel admin
Page instfiles
ShowInstDetails nevershow
ShowUninstDetails nevershow

; 安装器自身版本资源：让 Windows 识别为正式安装包（含版本号）。
VIProductVersion "${VERSION}.0"
VIAddVersionKey /LANG=1033 "ProductName" "TethrLink Server"
VIAddVersionKey /LANG=1033 "FileDescription" "TethrLink Server Installer"
VIAddVersionKey /LANG=1033 "FileVersion" "${VERSION}"
VIAddVersionKey /LANG=1033 "ProductVersion" "${VERSION}"
VIAddVersionKey /LANG=1033 "CompanyName" "TethrLink"
VIAddVersionKey /LANG=1033 "LegalCopyright" "TethrLink"

Function .onInit
  SetRegView 64
FunctionEnd

Section "Install"
  SetRegView 64
  ; 升级/覆盖安装前：先让服务进入 STOPPED（net stop 是同步等待），再结束旧进程，
  ; 否则 SYSTEM 子进程会锁住 tethrlink-core.exe 导致覆盖升级不完整。
  nsExec::ExecToStack '"$SYSDIR\net.exe" stop TethrLinkServer'
  Pop $0
  Pop $1
  nsExec::ExecToStack '"$SYSDIR\taskkill.exe" /F /IM tethrlink-core.exe /T'
  Pop $0
  Pop $1
  nsExec::ExecToStack '"$SYSDIR\taskkill.exe" /F /IM tethrlink-server.exe /T'
  Pop $0
  Pop $1
  Sleep 500

  SetOutPath "$INSTDIR"
  File /r "${BUNDLEDIR}\*.*"

  ; 保护并在升级前同步 PSK 到全机共享目录 %ProgramData%\TethrLink（不覆盖已有共享 PSK），
  ; 并授权 Authenticated Users (*S-1-5-11) 读写，确保用户态界面与 SYSTEM 服务始终共用同一密钥。
  SetShellVarContext all
  CreateDirectory "$APPDATA\TethrLink"
  nsExec::ExecToStack '"$SYSDIR\icacls.exe" "$APPDATA\TethrLink" /grant *S-1-5-11:(OI)(CI)M /T /Q'
  Pop $0
  Pop $1
  ${IfNot} ${FileExists} "$APPDATA\TethrLink\psk"
    SetShellVarContext current
    ${If} ${FileExists} "$APPDATA\tethrlink\psk"
      StrCpy $R0 "$APPDATA\tethrlink\psk"
      SetShellVarContext all
      CopyFiles /SILENT "$R0" "$APPDATA\TethrLink\psk"
    ${Else}
      SetShellVarContext all
    ${EndIf}
  ${EndIf}

  ; 全用户范围创建桌面与开始菜单快捷方式：即使安装时通过 UAC 输入了另一个管理员账号，
  ; 这些快捷方式也落在所有用户公共桌面/开始菜单，普通用户登录后立即可见。
  SetShellVarContext all
  CreateShortCut "$DESKTOP\TethrLink.lnk" "$INSTDIR\tethrlink-server.exe" "" "$INSTDIR\tethrlink-server.exe" 0
  CreateDirectory "$SMPROGRAMS\TethrLink"
  CreateShortCut "$SMPROGRAMS\TethrLink\TethrLink.lnk" "$INSTDIR\tethrlink-server.exe" "" "$INSTDIR\tethrlink-server.exe" 0
  CreateShortCut "$SMPROGRAMS\TethrLink\Uninstall TethrLink.lnk" "$INSTDIR\Uninstall.exe" "" "$INSTDIR\Uninstall.exe" 0

  ; 生成卸载程序与“应用和功能”注册表项（HKLM，所有用户可见）。
  WriteUninstaller "$INSTDIR\Uninstall.exe"
  WriteRegStr HKLM "Software\TethrLink" "InstallDir" "$INSTDIR"
  WriteRegStr HKLM "Software\TethrLink" "Version" "${VERSION}"
  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\TethrLink" "DisplayName" "TethrLink Server"
  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\TethrLink" "DisplayVersion" "${VERSION}"
  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\TethrLink" "Publisher" "TethrLink"
  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\TethrLink" "InstallLocation" "$INSTDIR"
  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\TethrLink" "DisplayIcon" "$INSTDIR\tethrlink-server.exe"
  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\TethrLink" "UninstallString" '"$INSTDIR\Uninstall.exe"'
  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\TethrLink" "QuietUninstallString" '"$INSTDIR\Uninstall.exe" /S'
  WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\TethrLink" "NoModify" 1
  WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\TethrLink" "NoRepair" 1

  ; 注册 App Paths，让 Win+R / 开始菜单搜索能识别 tethrlink-server.exe。
  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\App Paths\tethrlink-server.exe" "" "$INSTDIR\tethrlink-server.exe"
  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\App Paths\tethrlink-server.exe" "Path" "$INSTDIR"

  ; 清理旧版本写在 HKCU 的重复卸载项，避免“应用和功能”里出现两条。
  DeleteRegKey HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\TethrLink"
  DeleteRegKey HKCU "Software\TethrLink"

  ; 安装开机自启动（系统服务 TethrLinkServer：开机即运行，锁屏/登录界面可输入密码）。
  ExecWait '"$INSTDIR\tethrlink-core.exe" --install-autostart' $0
  ${If} $0 != 0
    ; 服务安装失败时兜底写机器级 Run 键（对所有用户生效）。
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Run" "TethrLink" '"$INSTDIR\tethrlink-server.exe" --autostart'
  ${EndIf}

  ; 以普通用户权限启动界面（不要从提权安装器直接继承管理员令牌）。
  ExecShell "" "$WINDIR\explorer.exe" '"$INSTDIR\tethrlink-server.exe"'
SectionEnd

Section "Uninstall"
  SetRegView 64
  IfFileExists "$INSTDIR\tethrlink-core.exe" 0 +2
    ExecWait '"$INSTDIR\tethrlink-core.exe" --uninstall-autostart' $0
  nsExec::ExecToStack '"$SYSDIR\net.exe" stop TethrLinkServer'
  Pop $0
  Pop $1
  nsExec::ExecToStack '"$SYSDIR\sc.exe" delete TethrLinkServer'
  Pop $0
  Pop $1
  nsExec::ExecToStack '"$SYSDIR\taskkill.exe" /F /IM tethrlink-core.exe /T'
  Pop $0
  Pop $1
  nsExec::ExecToStack '"$SYSDIR\taskkill.exe" /F /IM tethrlink-server.exe /T'
  Pop $0
  Pop $1
  Sleep 300

  SetShellVarContext all
  Delete "$DESKTOP\TethrLink.lnk"
  Delete "$SMPROGRAMS\TethrLink\TethrLink.lnk"
  Delete "$SMPROGRAMS\TethrLink\Uninstall TethrLink.lnk"
  RMDir "$SMPROGRAMS\TethrLink"
  DeleteRegValue HKLM "Software\Microsoft\Windows\CurrentVersion\Run" "TethrLink"
  DeleteRegValue HKCU "Software\Microsoft\Windows\CurrentVersion\Run" "TethrLink"
  DeleteRegKey HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\TethrLink"
  DeleteRegKey HKLM "Software\TethrLink"
  DeleteRegKey HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\TethrLink"
  DeleteRegKey HKCU "Software\TethrLink"
  DeleteRegKey HKLM "Software\Microsoft\Windows\CurrentVersion\App Paths\tethrlink-server.exe"
  Delete "$INSTDIR\Uninstall.exe"
  RMDir /r /REBOOTOK "$INSTDIR"
SectionEnd
