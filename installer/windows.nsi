; Windows installer (NSIS). Built by docker/build-windows.sh:
;   makensis -DVERSION=0.1.0 -DFILES=<folder with the plugin> -DOUTPUT=<installer.exe> windows.nsi
; Silent: installer.exe /S and "C:\ProgramData\obs-studio\plugins\ntj-obs-capture\uninstall.exe" /S

Target amd64-unicode
SetCompressor /SOLID lzma
RequestExecutionLevel admin
ManifestDPIAware true

!define NAME "NTJ Capture for OBS Studio"
!define MODULE "ntj-obs-capture"
!define UNINSTALL_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\${MODULE}"
!define OBS_UNINSTALL_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\OBS Studio"
; OBS refuses a plugin that was built for a newer OBS than itself.
!define OBS_MINIMUM 33

!include "MUI2.nsh"
!include "FileFunc.nsh"
!include "LogicLib.nsh"
!include "WordFunc.nsh"

Name "${NAME}"
OutFile "${OUTPUT}"
BrandingText "${NAME} ${VERSION}"
VIProductVersion "${VERSION}.0"
VIAddVersionKey "ProductName" "${NAME}"
VIAddVersionKey "ProductVersion" "${VERSION}"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "FileDescription" "${NAME} installer"
VIAddVersionKey "LegalCopyright" "GPL-2.0-or-later"

!define MUI_ABORTWARNING
!define MUI_WELCOMEPAGE_TITLE "${NAME} ${VERSION}"
!define MUI_WELCOMEPAGE_TEXT "This adds the source $\"NTJ Capture Phone$\" to OBS Studio. It shows the camera of a phone with the app NTJ Capture and follows the protocol chosen on the phone.$\r$\n$\r$\nFor NDI, OBS also needs the plugin DistroAV and the NDI runtime. WebRTC and SRT need nothing else.$\r$\n$\r$\nClose OBS Studio before you go on."
!define MUI_FINISHPAGE_TITLE "Installed"
!define MUI_FINISHPAGE_TEXT "Start OBS Studio, add the source $\"NTJ Capture Phone$\" and type the address shown on the phone.$\r$\n$\r$\nWhen Windows asks, allow OBS Studio on private networks. SRT needs it."
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"

; OBS keeps the file open while it runs, and Windows then refuses to delete it.
!macro DeletePlugin FILE
  !define ID ${__LINE__}
  retry_${ID}:
  ClearErrors
  Delete "${FILE}"
  IfErrors 0 done_${ID}
  MessageBox MB_RETRYCANCEL|MB_ICONEXCLAMATION "OBS Studio is still using the plugin. Close OBS Studio, then press Retry." /SD IDCANCEL IDRETRY retry_${ID}
  Abort "OBS Studio is still using the plugin."
  done_${ID}:
  !undef ID
!macroend

Function .onInit
  ; OBS looks for plugins in C:\ProgramData only, so there is no folder to choose.
  SetShellVarContext all
  StrCpy $INSTDIR "$APPDATA\obs-studio\plugins\${MODULE}"

  ; The installer of OBS writes to the 32-bit part of the registry.
  SetRegView 32
  ReadRegStr $0 HKLM "${OBS_UNINSTALL_KEY}" "DisplayVersion"
  SetRegView 64
  ${If} $0 == ""
    MessageBox MB_OKCANCEL|MB_ICONINFORMATION "OBS Studio was not found on this PC. The plugin needs OBS Studio ${OBS_MINIMUM}.0 or later.$\r$\n$\r$\nInstall the plugin anyway?" /SD IDOK IDOK go
    Abort
  ${EndIf}
  ${WordFind} "$0" "." "+1" $1
  ${If} $1 < ${OBS_MINIMUM}
    MessageBox MB_OK|MB_ICONSTOP "This PC has OBS Studio $0. The plugin needs ${OBS_MINIMUM}.0 or later. Update OBS Studio, then start this installer again." /SD IDOK
    SetErrorLevel 3
    Quit
  ${EndIf}
  go:
FunctionEnd

Section
  !insertmacro DeletePlugin "$INSTDIR\${MODULE}.dll"
  ; The folder layout of OBS 32 and older, used by the first zip of this plugin.
  !insertmacro DeletePlugin "$INSTDIR\bin\64bit\${MODULE}.dll"
  RMDir "$INSTDIR\bin\64bit"
  RMDir "$INSTDIR\bin"

  SetOutPath "$INSTDIR"
  File "${FILES}/${MODULE}.dll"
  SetOutPath "$INSTDIR\data\locale"
  File "${FILES}/data/locale/en-US.ini"
  SetOutPath "$INSTDIR"
  WriteUninstaller "$INSTDIR\uninstall.exe"

  WriteRegStr HKLM "${UNINSTALL_KEY}" "DisplayName" "${NAME}"
  WriteRegStr HKLM "${UNINSTALL_KEY}" "DisplayVersion" "${VERSION}"
  WriteRegStr HKLM "${UNINSTALL_KEY}" "Publisher" "ntjapps"
  WriteRegStr HKLM "${UNINSTALL_KEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKLM "${UNINSTALL_KEY}" "UninstallString" '"$INSTDIR\uninstall.exe"'
  WriteRegStr HKLM "${UNINSTALL_KEY}" "QuietUninstallString" '"$INSTDIR\uninstall.exe" /S'
  ${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
  WriteRegDWORD HKLM "${UNINSTALL_KEY}" "EstimatedSize" $0
  WriteRegDWORD HKLM "${UNINSTALL_KEY}" "NoModify" 1
  WriteRegDWORD HKLM "${UNINSTALL_KEY}" "NoRepair" 1
SectionEnd

Function un.onInit
  SetShellVarContext all
  SetRegView 64
  ; Not the folder of the running file: an uninstaller that was copied elsewhere must not delete there.
  StrCpy $INSTDIR "$APPDATA\obs-studio\plugins\${MODULE}"
FunctionEnd

Section "Uninstall"
  !insertmacro DeletePlugin "$INSTDIR\${MODULE}.dll"
  Delete "$INSTDIR\data\locale\en-US.ini"
  Delete "$INSTDIR\uninstall.exe"
  ; Only empty folders: RMDir without /r leaves anything that is not ours.
  RMDir "$INSTDIR\data\locale"
  RMDir "$INSTDIR\data"
  RMDir "$INSTDIR"
  DeleteRegKey HKLM "${UNINSTALL_KEY}"
SectionEnd
