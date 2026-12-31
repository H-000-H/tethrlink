; TethrLink Server Windows 单文件安装器：
; 双击后静默安装到 %LOCALAPPDATA%\TethrLink，注册卸载信息/卸载器并安装 SYSTEM 服务，
; 最后以普通用户权限启动界面。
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
  !define VERSION "1.0.2"
!endif

!include "LogicLib.nsh"

Unicode true
OutFile "${OUTFILE}"
Icon "${ICONFILE}"
UninstallIcon "${ICONFILE}"
InstallDir "$LOCALAPPDATA\TethrLink"
InstallDirRegKey HKCU "Software\TethrLink" "InstallDir"
; 安装系统服务（锁屏/登录界面运行）与写卸载信息需要管理员权限；
; 避免因以普通用户身份安装导致 Windows PCA 误判“程序可能未正确安装”。
RequestExecutionLevel admin
SilentInstall silent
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

Section "Install"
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

  ; 创建桌面与开始菜单快捷方式（目标指向服务端启动 exe）。
  CreateShortCut "$DESKTOP\TethrLink.lnk" "$INSTDIR\tethrlink-server.exe" "" "$INSTDIR\tethrlink-server.exe" 0
  CreateDirectory "$SMPROGRAMS\TethrLink"
  CreateShortCut "$SMPROGRAMS\TethrLink\TethrLink.lnk" "$INSTDIR\tethrlink-server.exe" "" "$INSTDIR\tethrlink-server.exe" 0

  ; 生成卸载程序与“应用和功能”注册表项（缺失时 Windows PCA 会提示“可能未正确安装”）。
  WriteUninstaller "$INSTDIR\Uninstall.exe"
  WriteRegStr HKCU "Software\TethrLink" "InstallDir" "$INSTDIR"
  WriteRegStr HKCU "Software\TethrLink" "Version" "${VERSION}"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\TethrLink" "DisplayName" "TethrLink Server"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\TethrLink" "DisplayVersion" "${VERSION}"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\TethrLink" "Publisher" "TethrLink"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\TethrLink" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\TethrLink" "DisplayIcon" "$INSTDIR\tethrlink-server.exe"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\TethrLink" "UninstallString" '"$INSTDIR\Uninstall.exe"'
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\TethrLink" "QuietUninstallString" '"$INSTDIR\Uninstall.exe" /S'
  WriteRegDWORD HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\TethrLink" "NoModify" 1
  WriteRegDWORD HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\TethrLink" "NoRepair" 1

  ; 安装开机自启动（系统服务 TethrLinkServer：开机即运行，锁屏/登录界面可输入密码）。
  ; 之前版本误调用了 Qt 界面 exe（不识别 --install-autostart），这里改为调用 core。
  ExecWait '"$INSTDIR\tethrlink-core.exe" --install-autostart' $0
  ${If} $0 != 0
    ; 服务安装失败时兜底写用户登录自启动 Run 键。
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Run" "TethrLink" '"$INSTDIR\tethrlink-server.exe" --autostart'
  ${EndIf}

  ; 以普通用户权限启动界面（不要从提权安装器直接继承管理员令牌）。
  ExecShell "" "$WINDIR\explorer.exe" '"$INSTDIR\tethrlink-server.exe"'
SectionEnd

Section "Uninstall"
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

  Delete "$DESKTOP\TethrLink.lnk"
  Delete "$SMPROGRAMS\TethrLink\TethrLink.lnk"
  RMDir "$SMPROGRAMS\TethrLink"
  DeleteRegValue HKCU "Software\Microsoft\Windows\CurrentVersion\Run" "TethrLink"
  DeleteRegKey HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\TethrLink"
  DeleteRegKey HKCU "Software\TethrLink"
  Delete "$INSTDIR\Uninstall.exe"
  RMDir /r /REBOOTOK "$INSTDIR"
SectionEnd
