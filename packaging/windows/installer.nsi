; SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
;
; Kdenlive（MCP 対応版）のインストーラー。make-installer.ps1 が次の値を渡して呼ぶ:
;   OUTFILE, STAGE（payload.7z と 7za.exe のあるフォルダ）, SCRIPTS（payload フォルダ）, ICON, LICENSE,
;   DISPLAY_VERSION, FILE_VERSION（a.b.c.d）, INSTALL_KB
; 更新は、新しいインストーラーを同じ場所へ実行するだけで済む（前回の場所を引き継ぎ、ファイルを丸ごと入れ替える）。

Unicode true
ManifestDPIAware true
ManifestSupportedOS all
RequestExecutionLevel user
; 中身は 7z で圧縮済み
SetCompress off

!include "MUI2.nsh"
!include "FileFunc.nsh"
!include "LogicLib.nsh"
!include "x64.nsh"

!define APP_NAME "Kdenlive (MCP)"
!define APP_DIR "Kdenlive-MCP"
!define APP_KEY "Software\Kdenlive-MCP"
!define UNINSTALL_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\Kdenlive-MCP"
!define PROGID "KdenliveMCP.Project"
!define POWERSHELL '"$WINDIR\sysnative\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass'
; ショートカットは 64 ビットのエクスプローラーから開かれるので sysnative は使えない
!define POWERSHELL_SHORTCUT "$WINDIR\System32\WindowsPowerShell\v1.0\powershell.exe"

Name "${APP_NAME}"
OutFile "${OUTFILE}"
InstallDir "$LOCALAPPDATA\Programs\${APP_DIR}"
InstallDirRegKey HKCU "${APP_KEY}" "InstallDir"
ShowInstDetails show
ShowUninstDetails show

VIProductVersion "${FILE_VERSION}"
VIAddVersionKey /LANG=0 "ProductName" "${APP_NAME}"
VIAddVersionKey /LANG=0 "FileDescription" "${APP_NAME} Setup"
VIAddVersionKey /LANG=0 "FileVersion" "${FILE_VERSION}"
VIAddVersionKey /LANG=0 "ProductVersion" "${DISPLAY_VERSION}"
VIAddVersionKey /LANG=0 "LegalCopyright" "Kdenlive contributors and others. Unofficial modified build, GPL-3.0."

Var Updating

!define MUI_ICON "${ICON}"
!define MUI_UNICON "${ICON}"
!define MUI_ABORTWARNING

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_LICENSE "${LICENSE}"
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!define MUI_FINISHPAGE_RUN
!define MUI_FINISHPAGE_RUN_TEXT "$(FINISH_CONNECT)"
!define MUI_FINISHPAGE_RUN_FUNCTION OpenConnectSetup
!define MUI_FINISHPAGE_SHOWREADME "$INSTDIR\mcp\README.txt"
!define MUI_FINISHPAGE_SHOWREADME_TEXT "$(FINISH_README)"
!define MUI_FINISHPAGE_SHOWREADME_NOTCHECKED
!define MUI_PAGE_CUSTOMFUNCTION_SHOW FinishShow
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "Japanese"
!insertmacro MUI_LANGUAGE "English"

LangString FINISH_CONNECT ${LANG_JAPANESE} "Claude とつなぐ設定を開く（初めて入れた時）"
LangString FINISH_CONNECT ${LANG_ENGLISH} "Open the Claude connection setup (first install)"
LangString FINISH_README ${LANG_JAPANESE} "説明書を開く"
LangString FINISH_README ${LANG_ENGLISH} "Open the readme (Japanese)"
LangString LINK_CONNECT ${LANG_JAPANESE} "AI とつなぐ設定"
LangString LINK_CONNECT ${LANG_ENGLISH} "Connect to Claude"
LangString LINK_README ${LANG_JAPANESE} "説明書"
LangString LINK_README ${LANG_ENGLISH} "Readme"
LangString NEED_X64 ${LANG_JAPANESE} "64 ビットの Windows が必要です。"
LangString NEED_X64 ${LANG_ENGLISH} "64-bit Windows is required."
LangString CANNOT_WRITE ${LANG_JAPANESE} "このフォルダには書き込めません。別の場所を選んでください。$\r$\n$INSTDIR"
LangString CANNOT_WRITE ${LANG_ENGLISH} "This folder is not writable. Please choose another one.$\r$\n$INSTDIR"
LangString RUNNING ${LANG_JAPANESE} "Kdenlive が動いています。プロジェクトを保存して Kdenlive を終了してから「再試行」を押してください。"
LangString RUNNING ${LANG_ENGLISH} "Kdenlive is running. Save your project, close Kdenlive, and press Retry."
LangString EXTRACT_FAILED ${LANG_JAPANESE} "ファイルを展開できませんでした。ディスクの空きを確かめて、もう一度実行してください。前のバージョンはそのまま残っています。"
LangString EXTRACT_FAILED ${LANG_ENGLISH} "Could not extract the files. Check the free disk space and try again. The previous version was not changed."
LangString REPLACE_FAILED ${LANG_JAPANESE} "ファイルを入れ替えられませんでした。Kdenlive と Claude を終了してから、もう一度実行してください。"
LangString REPLACE_FAILED ${LANG_ENGLISH} "Could not replace the files. Close Kdenlive and Claude, then try again."
LangString CONFIG_FAILED ${LANG_JAPANESE} "AI とつなぐための設定ファイルを書けませんでした。Kdenlive は使えます。スタートメニューの「AI とつなぐ設定」を開くと、もう一度書きます。"
LangString CONFIG_FAILED ${LANG_ENGLISH} "Could not write the connection settings. Kdenlive itself works. Open $\"Connect to Claude$\" in the Start menu to retry."

; 動いている Kdenlive を確かめ、中継サーバーを止める。閉じてもらえなければ中止する
!macro StopRunning
  File "/oname=$PLUGINSDIR\stop-running.ps1" "${SCRIPTS}\stop-running.ps1"
  ${Do}
    nsExec::ExecToLog '${POWERSHELL} -File "$PLUGINSDIR\stop-running.ps1" -Dir "$INSTDIR"'
    Pop $0
    ${If} $0 != 10
      ${ExitDo}
    ${EndIf}
    MessageBox MB_RETRYCANCEL|MB_ICONEXCLAMATION "$(RUNNING)" /SD IDCANCEL IDRETRY +3
    SetErrorLevel 3
    Abort "$(RUNNING)"
  ${Loop}
!macroend

Function .onInit
  ${IfNot} ${RunningX64}
    MessageBox MB_ICONSTOP "$(NEED_X64)" /SD IDOK
    Abort
  ${EndIf}
  SetShellVarContext current
FunctionEnd

Function un.onInit
  SetShellVarContext current
FunctionEnd

Function FinishShow
  ; 更新の時は、接続の設定をやり直さなくてよい
  ${If} $Updating == 1
    SendMessage $mui.FinishPage.Run ${BM_SETCHECK} ${BST_UNCHECKED} 0
  ${EndIf}
FunctionEnd

Function OpenConnectSetup
  ExecShell "open" "$SMPROGRAMS\${APP_NAME}\$(LINK_CONNECT).lnk"
FunctionEnd

Section "Install"
  SetOverwrite on
  ; ほかのファイルと混ざらないよう、必ず専用のフォルダに入れる
  ${GetFileName} "$INSTDIR" $0
  ${If} $0 != "${APP_DIR}"
    StrCpy $INSTDIR "$INSTDIR\${APP_DIR}"
  ${EndIf}
  DetailPrint "$INSTDIR"

  StrCpy $Updating 0
  ${If} ${FileExists} "$INSTDIR\installed-files.txt"
    StrCpy $Updating 1
  ${EndIf}

  ClearErrors
  CreateDirectory "$INSTDIR"
  FileOpen $1 "$INSTDIR\_write-test.tmp" w
  ${If} ${Errors}
    MessageBox MB_ICONSTOP "$(CANNOT_WRITE)" /SD IDOK
    SetErrorLevel 2
    Abort "$(CANNOT_WRITE)"
  ${EndIf}
  FileClose $1
  Delete "$INSTDIR\_write-test.tmp"

  InitPluginsDir
  !insertmacro StopRunning

  ; 先に別のフォルダへ全部展開する。途中で失敗しても、前のバージョンは動くまま残る
  SetOutPath "$PLUGINSDIR"
  File "${STAGE}\7za.exe"
  ; 7z.exe を 7za.exe の名前で入れた場合は、隣の 7z.dll も要る
  !if /FileExists "${STAGE}\7z.dll"
    File "${STAGE}\7z.dll"
  !endif
  File "${STAGE}\payload.7z"
  File "${SCRIPTS}\replace-files.ps1"
  RMDir /r "$INSTDIR\_new"
  nsExec::ExecToLog '"$PLUGINSDIR\7za.exe" x -y -bso0 "-o$INSTDIR\_new" "$PLUGINSDIR\payload.7z"'
  Pop $0
  ${If} $0 != 0
    RMDir /r "$INSTDIR\_new"
    MessageBox MB_ICONSTOP "$(EXTRACT_FAILED)" /SD IDOK
    SetErrorLevel 4
    Abort "$(EXTRACT_FAILED)"
  ${EndIf}
  Delete "$PLUGINSDIR\payload.7z"

  ; 展開の間に Claude が中継サーバーを起動し直していることがあるので、もう一度止める
  !insertmacro StopRunning
  nsExec::ExecToLog '${POWERSHELL} -File "$PLUGINSDIR\replace-files.ps1" -Dir "$INSTDIR"'
  Pop $0
  ${If} $0 != 0
    MessageBox MB_ICONSTOP "$(REPLACE_FAILED)" /SD IDOK
    SetErrorLevel 5
    Abort "$(REPLACE_FAILED)"
  ${EndIf}

  nsExec::ExecToLog '${POWERSHELL} -File "$INSTDIR\mcp\setup-claude.ps1" -WriteConfig'
  Pop $0
  ${If} $0 != 0
    MessageBox MB_ICONEXCLAMATION "$(CONFIG_FAILED)" /SD IDOK
  ${EndIf}

  WriteUninstaller "$INSTDIR\Uninstall.exe"
  WriteRegStr HKCU "${APP_KEY}" "InstallDir" "$INSTDIR"
  WriteRegStr HKCU "${UNINSTALL_KEY}" "DisplayName" "${APP_NAME}"
  WriteRegStr HKCU "${UNINSTALL_KEY}" "DisplayVersion" "${DISPLAY_VERSION}"
  WriteRegStr HKCU "${UNINSTALL_KEY}" "Publisher" "radishsprouts (unofficial modified build)"
  WriteRegStr HKCU "${UNINSTALL_KEY}" "URLInfoAbout" "https://github.com/radishsprouts/kdenlive-mcp"
  WriteRegStr HKCU "${UNINSTALL_KEY}" "HelpLink" "https://github.com/radishsprouts/kdenlive-mcp/issues"
  WriteRegStr HKCU "${UNINSTALL_KEY}" "DisplayIcon" "$INSTDIR\bin\kdenlive.exe"
  WriteRegStr HKCU "${UNINSTALL_KEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "${UNINSTALL_KEY}" "UninstallString" '"$INSTDIR\Uninstall.exe"'
  WriteRegStr HKCU "${UNINSTALL_KEY}" "QuietUninstallString" '"$INSTDIR\Uninstall.exe" /S'
  WriteRegDWORD HKCU "${UNINSTALL_KEY}" "EstimatedSize" ${INSTALL_KB}
  WriteRegDWORD HKCU "${UNINSTALL_KEY}" "NoModify" 1
  WriteRegDWORD HKCU "${UNINSTALL_KEY}" "NoRepair" 1

  ; .kdenlive を開くプログラムの候補に加える。すでに決まっていれば、そのままにする
  ReadRegStr $0 HKCR ".kdenlive" ""
  WriteRegStr HKCU "Software\Classes\${PROGID}" "" "Kdenlive Project"
  WriteRegStr HKCU "Software\Classes\${PROGID}\DefaultIcon" "" "$INSTDIR\bin\kdenlive.exe,0"
  WriteRegStr HKCU "Software\Classes\${PROGID}\shell\open\command" "" '"$INSTDIR\bin\kdenlive.exe" "%1"'
  WriteRegStr HKCU "Software\Classes\.kdenlive\OpenWithProgids" "${PROGID}" ""
  ${If} $0 == ""
    WriteRegStr HKCU "Software\Classes\.kdenlive" "" "${PROGID}"
  ${EndIf}
  ${RefreshShellIcons}

  ; 言語を変えて更新しても、前の名前のショートカットを残さない
  RMDir /r "$SMPROGRAMS\${APP_NAME}"
  CreateDirectory "$SMPROGRAMS\${APP_NAME}"
  ; ショートカットの作業フォルダは SetOutPath の場所になる
  SetOutPath "$INSTDIR\bin"
  CreateShortCut "$SMPROGRAMS\${APP_NAME}\${APP_NAME}.lnk" "$INSTDIR\bin\kdenlive.exe"
  SetOutPath "$INSTDIR\mcp"
  CreateShortCut "$SMPROGRAMS\${APP_NAME}\$(LINK_CONNECT).lnk" "${POWERSHELL_SHORTCUT}" '-NoProfile -ExecutionPolicy Bypass -File "$INSTDIR\mcp\setup-claude.ps1"' "$INSTDIR\bin\kdenlive.exe" 0
  CreateShortCut "$SMPROGRAMS\${APP_NAME}\$(LINK_README).lnk" "$INSTDIR\mcp\README.txt"
  SetOutPath "$TEMP"
SectionEnd

Section "Uninstall"
  InitPluginsDir
  !insertmacro StopRunning
  nsExec::ExecToLog '${POWERSHELL} -File "$INSTDIR\mcp\setup-claude.ps1" -Remove'
  Pop $0
  SetOutPath "$PLUGINSDIR"
  File "${SCRIPTS}\replace-files.ps1"
  nsExec::ExecToLog '${POWERSHELL} -File "$PLUGINSDIR\replace-files.ps1" -Dir "$INSTDIR" -Remove'
  Pop $0
  ${If} $0 != 0
    MessageBox MB_ICONSTOP "$(REPLACE_FAILED)" /SD IDOK
    SetErrorLevel 5
    Abort "$(REPLACE_FAILED)"
  ${EndIf}
  SetOutPath "$TEMP"
  Delete "$INSTDIR\Uninstall.exe"
  ; 利用者が置いたファイルがあれば、フォルダは残る
  RMDir "$INSTDIR"

  RMDir /r "$SMPROGRAMS\${APP_NAME}"
  ReadRegStr $0 HKCU "Software\Classes\.kdenlive" ""
  ${If} $0 == "${PROGID}"
    DeleteRegValue HKCU "Software\Classes\.kdenlive" ""
  ${EndIf}
  DeleteRegValue HKCU "Software\Classes\.kdenlive\OpenWithProgids" "${PROGID}"
  DeleteRegKey HKCU "Software\Classes\${PROGID}"
  DeleteRegKey HKCU "${UNINSTALL_KEY}"
  DeleteRegKey HKCU "${APP_KEY}"
  ${RefreshShellIcons}
SectionEnd
