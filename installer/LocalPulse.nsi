Unicode true
Name "pmc v${AppVersion}"
SetOverwrite on
OutFile "${ArtifactDir}\pmc-Setup-${AppVersion}-x64.exe"
InstallDir "$LOCALAPPDATA\Programs\pmc"
InstallDirRegKey HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\LocalPulse" "InstallLocation"
RequestExecutionLevel user
SetCompressor /SOLID lzma
!include "MUI2.nsh"
!include "x64.nsh"
!include "FileFunc.nsh"
!define UninstallKey "Software\Microsoft\Windows\CurrentVersion\Uninstall\LocalPulse"
!define IsolatedKey "${UninstallKey}-$IsolatedId"
!define LegacyIsolatedKey "Software\LocalPulse\IsolatedInstallations\$IsolatedId"
!define MUI_ICON "${AppIcon}"
!define MUI_UNICON "${AppIcon}"
!define MUI_ABORTWARNING
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!define MUI_FINISHPAGE_RUN "$INSTDIR\pmc.exe"
!define MUI_FINISHPAGE_RUN_NOTCHECKED
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "SimpChinese"
!insertmacro MUI_LANGUAGE "English"
VIProductVersion "${AppVersion}.0"
VIAddVersionKey /LANG=0 "ProductName" "pmc"
VIAddVersionKey /LANG=0 "FileDescription" "pmc Windows x64 Setup"
VIAddVersionKey /LANG=0 "FileVersion" "${AppVersion}"
VIAddVersionKey /LANG=0 "ProductVersion" "${AppVersion}"
VIAddVersionKey /LANG=0 "LegalCopyright" "pmc contributors"
VIAddVersionKey /LANG=0 "OriginalFilename" "pmc-Setup-${AppVersion}-x64.exe"

Var ManagerLock
Var IsolatedDir
Var IsolatedId
!macro RegisterVersion KEY
  WriteRegStr HKCU "${KEY}" "DisplayName" "pmc"
  WriteRegStr HKCU "${KEY}" "DisplayVersion" "${AppVersion}"
  WriteRegStr HKCU "${KEY}" "DisplayIcon" "$INSTDIR\pmc.exe"
  WriteRegStr HKCU "${KEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "${KEY}" "UninstallString" '$\"$INSTDIR\Uninstall.exe$\"'
  WriteRegDWORD HKCU "${KEY}" "NoModify" 1
  WriteRegDWORD HKCU "${KEY}" "NoRepair" 1
!macroend
!macro LockManager
  System::Call 'kernel32::CreateMutexW(p 0, i 0, w "Global\LocalPulse.Manager") p .s ?e'
  Pop $0
  Pop $ManagerLock
  StrCmp $ManagerLock 0 guard_failed
  StrCmp $0 183 guard_failed guard_ready
guard_failed:
  MessageBox MB_ICONSTOP "Exit the existing manager from its tray before continuing." /SD IDOK
  SetErrorLevel 2
  Abort
guard_ready:
!macroend

Function .onInit
  SetShellVarContext current
  ${IfNot} ${RunningX64}
    MessageBox MB_ICONSTOP "pmc requires 64-bit Windows." /SD IDOK
    SetErrorLevel 1
    Quit
  ${EndIf}
  ${GetParameters} $0
  ClearErrors
  ${GetOptions} $0 "/ISOLATED=" $1
  IfErrors normal_install
  IfSilent isolated_path invalid_isolated
isolated_path:
  System::Call 'kernel32::GetFullPathNameW(w r1, i ${NSIS_MAX_STRLEN}, w .r3, p 0) i .r4'
  StrCmp $4 0 invalid_isolated
  StrCpy $IsolatedDir $3
  GetFullPathName $2 "$TEMP"
  ${GetParent} "$IsolatedDir" $3
  StrCmp $3 $2 0 invalid_isolated
  ${GetFileName} "$IsolatedDir" $IsolatedId
  StrCpy $3 $IsolatedId 12
  StrCmp $3 "pmc-install-" 0 invalid_isolated
  System::Call 'kernel32::GetFileAttributesW(w "$IsolatedDir") i .r4'
  IntCmp $4 -1 ready_isolated
  IntOp $4 $4 & 0x400
  IntCmp $4 0 0 invalid_isolated invalid_isolated
  ClearErrors
  FileOpen $0 "$IsolatedDir\.pmc-isolated" r
  IfErrors invalid_isolated
  FileRead $0 $3
  FileClose $0
  StrCmp $3 "pmc" 0 invalid_isolated
  IfFileExists "$IsolatedDir\pmc.exe" 0 invalid_isolated
ready_isolated:
  StrCpy $INSTDIR $IsolatedDir
  Goto normal_install
invalid_isolated:
  SetErrorLevel 3
  Quit
normal_install:
FunctionEnd

Section "pmc"
  StrCmp $IsolatedDir "" 0 isolated_payload
  !insertmacro LockManager
  IfFileExists "$INSTDIR\LocalPulse.exe" 0 install_payload
  ClearErrors
  Delete "$INSTDIR\LocalPulse.exe"
  IfErrors 0 install_payload
  MessageBox MB_ICONSTOP "Exit the existing manager from its tray before upgrading to pmc." /SD IDOK
  SetErrorLevel 2
  Abort
isolated_payload:
  StrCpy $INSTDIR $IsolatedDir
install_payload:
  ClearErrors
  SetOutPath "$INSTDIR"
  ; Extract the application first and stop on any locked file or failed copy.
  File "${StageDir}\pmc.exe"
  IfErrors payload_failed
  File /r /x pmc.exe "${StageDir}\*"
  IfErrors payload_failed
  WriteUninstaller "$INSTDIR\Uninstall.exe"
  IfErrors payload_failed
  StrCmp $IsolatedDir "" register_install
  ClearErrors
  FileOpen $0 "$INSTDIR\.pmc-isolated" w
  IfErrors 0 +3
    SetErrorLevel 3
    Abort
  FileWrite $0 "pmc"
  FileClose $0
  !insertmacro RegisterVersion "${IsolatedKey}"
  DeleteRegKey HKCU "${LegacyIsolatedKey}"
  Goto done_install
register_install:
  Delete "$SMPROGRAMS\LocalPulse.lnk"
  Delete "$SMPROGRAMS\LocalPulse Config Guide.lnk"
  CreateShortCut "$SMPROGRAMS\pmc.lnk" "$INSTDIR\pmc.exe" "" "$INSTDIR\pmc.exe" 0
  CreateShortCut "$SMPROGRAMS\pmc Config Guide.lnk" "$SYSDIR\notepad.exe" '$\"$INSTDIR\QuickStart.txt$\"'
  !insertmacro RegisterVersion "${UninstallKey}"
  System::Call 'kernel32::CloseHandle(p $ManagerLock)'
  Goto done_install
payload_failed:
  SetErrorLevel 4
  Abort
done_install:
SectionEnd

Section "Uninstall"
  IfFileExists "$INSTDIR\.pmc-isolated" isolated_uninstall
  !insertmacro LockManager
  Goto uninstall_payload
isolated_uninstall:
  StrCpy $IsolatedDir $INSTDIR
  ${GetFileName} "$IsolatedDir" $IsolatedId
  DeleteRegKey HKCU "${IsolatedKey}"
  Delete "$INSTDIR\.pmc-isolated"
uninstall_payload:
  SetShellVarContext current
  SetOutPath "$TEMP"
  !include "${UninstallManifest}"
  Delete "$INSTDIR\Uninstall.exe"
  StrCmp $IsolatedDir "" 0 done_uninstall
  ReadRegStr $0 HKCU "${UninstallKey}" "InstallLocation"
  StrCmp $0 $INSTDIR 0 +4
    Delete "$SMPROGRAMS\pmc.lnk"
    Delete "$SMPROGRAMS\pmc Config Guide.lnk"
    DeleteRegKey HKCU "${UninstallKey}"
  System::Call 'kernel32::CloseHandle(p $ManagerLock)'
done_uninstall:
  RMDir "$INSTDIR"
SectionEnd
