; TethrLink Server Windows 单文件自解压安装器：
; 双击后静默解压到 %LOCALAPPDATA%\TethrLink 并启动服务端，不再发布 zip。
!ifndef OUTFILE
  !define OUTFILE "dist\tethrlink-windows-x64.exe"
!endif
!ifndef BUNDLEDIR
  !define BUNDLEDIR "dist\tethrlink-win64"
!endif
!ifndef ICONFILE
  !define ICONFILE "qt-server\packaging\tethrlink-server.ico"
!endif

!include "LogicLib.nsh"

Unicode true
OutFile "${OUTFILE}"
Icon "${ICONFILE}"
InstallDir "$LOCALAPPDATA\TethrLink"
RequestExecutionLevel user
SilentInstall silent

Section "Install"
  SetOutPath "$INSTDIR"
  File /r "${BUNDLEDIR}\*.*"
  ; 创建桌面与开始菜单快捷方式（目标指向服务端启动 exe）。
  CreateShortCut "$DESKTOP\TethrLink.lnk" "$INSTDIR\tethrlink-server.exe" "" "$INSTDIR\tethrlink-server.exe" 0
  CreateDirectory "$SMPROGRAMS\TethrLink"
  CreateShortCut "$SMPROGRAMS\TethrLink\TethrLink.lnk" "$INSTDIR\tethrlink-server.exe" "" "$INSTDIR\tethrlink-server.exe" 0
  ; 安装开机自启动（优先注册系统服务：开机运行，锁屏/登录界面可输入密码）。
  ; 退出码 0 表示服务已启动；其余情况（如取消 UAC/降级 Run 键）立即启动一次。
  ExecWait '"$INSTDIR\tethrlink-server.exe" --install-autostart' $0
  ${If} $0 != 0
    Exec '"$INSTDIR\tethrlink-server.exe"'
  ${EndIf}
SectionEnd
