; Open Lecture installer for the portable Windows bundle.
;
; Build from the repository root after packaging/build-windows.sh:
;   makensis -DVERSION=3.0.2 \
;     -DSRCDIR="C:\path\to\dist\OpenLecture" \
;     -DOUTFILE="C:\path\to\dist\OpenLecture-Setup-3.0.2.exe" \
;     packaging/windows/openlecture.nsi

Unicode true
SetCompressor /SOLID lzma
RequestExecutionLevel admin
CRCCheck on

!ifndef VERSION
  !define VERSION "3.0.2"
!endif
!ifndef SRCDIR
  !define SRCDIR "dist\OpenLecture"
!endif
!ifndef OUTFILE
  !define OUTFILE "dist\OpenLecture-Setup-${VERSION}.exe"
!endif

Name "Open Lecture"
OutFile "${OUTFILE}"
InstallDir "$PROGRAMFILES64\Open Lecture"
InstallDirRegKey HKLM "Software\OpenLecture" "InstallDir"
BrandingText "Open Lecture ${VERSION}"

!include "MUI2.nsh"

!define MUI_ABORTWARNING
!define MUI_FINISHPAGE_RUN "$INSTDIR\bin\openlecture.exe"
!define MUI_FINISHPAGE_RUN_TEXT "Launch Open Lecture"
!define MUI_FINISHPAGE_LINK "Open the project page"
!define MUI_FINISHPAGE_LINK_LOCATION "https://github.com/mradifhassan/focustube-c"

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "English"

Section "Open Lecture" SecMain
  SectionIn RO
  SetShellVarContext all
  SetRegView 64

  SetOutPath "$INSTDIR"
  File /r "${SRCDIR}\*"

  CreateShortcut "$SMPROGRAMS\Open Lecture.lnk" \
    "$INSTDIR\bin\openlecture.exe" "" \
    "$INSTDIR\bin\openlecture.exe" 0 SW_SHOWNORMAL "" "Open Lecture"
  CreateShortcut "$DESKTOP\Open Lecture.lnk" \
    "$INSTDIR\bin\openlecture.exe" "" \
    "$INSTDIR\bin\openlecture.exe" 0 SW_SHOWNORMAL "" "Open Lecture"

  WriteUninstaller "$INSTDIR\Uninstall.exe"

  WriteRegStr HKLM "Software\OpenLecture" "InstallDir" "$INSTDIR"
  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\OpenLecture" \
    "DisplayName" "Open Lecture"
  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\OpenLecture" \
    "DisplayVersion" "${VERSION}"
  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\OpenLecture" \
    "Publisher" "Open Lecture contributors"
  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\OpenLecture" \
    "DisplayIcon" "$INSTDIR\bin\openlecture.exe"
  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\OpenLecture" \
    "UninstallString" '"$INSTDIR\Uninstall.exe"'
  WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\OpenLecture" \
    "NoModify" 1
  WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\OpenLecture" \
    "NoRepair" 1
SectionEnd

Section "Uninstall"
  SetShellVarContext all
  SetRegView 64

  Delete "$SMPROGRAMS\Open Lecture.lnk"
  Delete "$DESKTOP\Open Lecture.lnk"
  DeleteRegKey HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\OpenLecture"
  DeleteRegKey HKLM "Software\OpenLecture"

  RMDir /r "$INSTDIR"
SectionEnd
