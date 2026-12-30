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

Unicode true
OutFile "${OUTFILE}"
Icon "${ICONFILE}"
InstallDir "$LOCALAPPDATA\TethrLink"
RequestExecutionLevel user
SilentInstall silent

Section "Install"
  SetOutPath "$INSTDIR"
  File /r "${BUNDLEDIR}\*.*"
  Exec '"$INSTDIR\tethrlink-server.exe"'
SectionEnd
