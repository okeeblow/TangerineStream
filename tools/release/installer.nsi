Target x86-unicode
!include MUI2.nsh
!include nsDialogs.nsh
!include LogicLib.nsh

Name "Tangerine Stream ${VERSION}"
OutFile "${OUTPUT}"
RequestExecutionLevel admin
ManifestDPIAware true
SetCompressor /SOLID lzma
AllowSkipFiles off
ShowInstDetails show
VIProductVersion "${VERSION_TUPLE}"
VIAddVersionKey /LANG=1033 "ProductName" "Tangerine Stream"
VIAddVersionKey /LANG=1033 "CompanyName" "COOLTRAINER"
VIAddVersionKey /LANG=1033 "FileDescription" "Tangerine Stream installer"
VIAddVersionKey /LANG=1033 "FileVersion" "${VERSION}"
VIAddVersionKey /LANG=1033 "LegalCopyright" "COOLTRAINER"
!define MUI_ICON "..\..\src\resources\tangerine.ico"
!define MUI_PAGE_HEADER_TEXT "Tangerine Stream ${VERSION}"
!define MUI_PAGE_HEADER_SUBTEXT "Installation and listening guide"
!define MUI_LICENSEPAGE_TEXT_TOP "Tangerine Stream README"
!define MUI_LICENSEPAGE_TEXT_BOTTOM "Click Next to choose which players to update."
!define MUI_LICENSEPAGE_BUTTON "&Next >"
!insertmacro MUI_PAGE_LICENSE "${STAGE}\readme-page.txt"
Page custom PlayersPage PlayersLeave
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"

Var pickerModule
Var playerList

Function .onInit
    ; Setup needs an explicit choice of installation folders.
    IfSilent 0 +3
        SetErrorLevel 2
        Abort
    InitPluginsDir
    SetOutPath "$PLUGINSDIR"
    File /oname=player_picker.dll "${PICKER}"
    System::Call 'kernel32::LoadLibraryW(w "$PLUGINSDIR\player_picker.dll") p .r0'
    StrCpy $pickerModule $0
    ${If} $pickerModule == 0
        MessageBox MB_ICONSTOP "Setup could not load the player picker."
        Abort
    ${EndIf}
FunctionEnd

Function .onGUIEnd
    System::Call 'kernel32::FreeLibrary(p $pickerModule)'
FunctionEnd

Function AddFolder
    Pop $0
    nsDialogs::SelectFolderDialog "Choose the folder containing the player executable" ""
    Pop $0
    StrCmp $0 error done
    System::Call 'player_picker::AddPlayer(w r0) i .r1'
    ${If} $1 == 0
        MessageBox MB_ICONINFORMATION "Setup could not find a supported player in that folder."
    ${EndIf}
    done:
FunctionEnd

Function PlayersPage
    !insertmacro MUI_HEADER_TEXT "Choose players" "Check the players you want to update."
    nsDialogs::Create 1018
    Pop $0
    ${If} $0 == error
        Abort
    ${EndIf}
    ; LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS. Checkboxes select
    ; independent installation targets, while a single row has keyboard focus.
    nsDialogs::CreateControl "SysListView32" "${WS_CHILD}|${WS_VISIBLE}|${WS_TABSTOP}|0x000D" ${WS_EX_CLIENTEDGE} 0 0 100% -20u ""
    Pop $playerList
    System::Call 'player_picker::BindPlayers(p $playerList)'
    ${NSD_CreateButton} 0 -15u 62u 15u "Add &folder..."
    Pop $0
    ${NSD_OnClick} $0 AddFolder
    GetFunctionAddress $0 PlayersBack
    nsDialogs::OnBack $0
    nsDialogs::Show
FunctionEnd

Function PlayersBack
    System::Call 'player_picker::SavePlayerSelection() i'
FunctionEnd

Function PlayersLeave
    System::Call 'player_picker::SavePlayerSelection() i .r0'
    ${If} $0 == 0
        MessageBox MB_ICONINFORMATION "Select at least one player. Use Add folder to find a portable installation."
        Abort
    ${EndIf}
    System::Call 'player_picker::PlayersReady(p $HWNDPARENT) i .r0'
    ${If} $0 == 0
        Abort
    ${EndIf}
FunctionEnd

Function InstallPreset
    ; AVS saves edits in place. Leave a listener's copy alone on upgrades.
    SetOverwrite off
    File "${AVS_PRESET}"
    SetOverwrite on
FunctionEnd

Section
    StrCpy $0 0
    nextPlayer:
    System::Call 'player_picker::NextFolder(*i r0 r0, *i .r1) w .r2'
    StrCmp $2 "" done
    ${If} $1 == -1
        MessageBox MB_ICONSTOP "The player in $2 has changed. Run setup again to choose your players."
        Abort
    ${ElseIf} $1 == 0
        SetOutPath "$2\Plugins"
        File "${STAGE}\plugins\*.dll"
        SetOutPath "$2\Plugins\AVS"
        Call InstallPreset
    ${Else}
        ${If} $1 == 1
            SetOutPath "$2\Wacs"
        ${Else}
            SetOutPath "$2\Wacs\tangerine.stream"
        ${EndIf}
        File "${COMPONENT}"
        ${If} ${FileExists} "$2\Wacs\avs.wac"
            SetOutPath "$2\Wacs\data\AVS"
            Call InstallPreset
        ${EndIf}
    ${EndIf}
    SetOutPath "$2"
    File "/oname=Tangerine Stream README.txt" "${STAGE}\README.txt"
    Goto nextPlayer
    done:
SectionEnd
