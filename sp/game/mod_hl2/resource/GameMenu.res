"GameMenu"
{
    "1"
    {
        "label" "#GameUI_GameMenu_ResumeGame"
        "command" "ResumeGame"
        "OnlyInGame" "1"
        "InGameOrder" "10"
    }
    "5"
    {
        "label" "#GameUI_GameMenu_NewGame"
        "command" "OpenNewGameDialog"
        "InGameOrder" "40"
    }
    "6"
    {
        "label" "#GameUI_GameMenu_LoadGame"
        "command" "OpenLoadGameDialog"
        "InGameOrder" "30"
    }
    "7"
    {
        "label" "#GameUI_GameMenu_SaveGame"
        "command" "OpenSaveGameDialog"
        "OnlyInGame" "1"
        "InGameOrder" "20"
    }
    "7_5"
    {
        "label" "#GameUI_GameMenu_ActivateVR"
        "command" "engine vr_activate"
        "OnlyWhenVREnabled" "1"
        "OnlyWhenVRInactive" "1"
        "InGameOrder" "40"
    }
    "7_6"
    {
        "label" "#GameUI_GameMenu_DeactivateVR"
        "command" "engine vr_deactivate"
        "OnlyWhenVREnabled" "1"
        "OnlyWhenVRActive" "1"
        "InGameOrder" "40"
    }
    "8"
    {
        "label" "#GameUI_LoadCommentary"
        "command" "OpenLoadSingleplayerCommentaryDialog"
        "InGameOrder" "50"
    }
    "9"
    {
        "label" "#GameUI_GameMenu_Achievements"
        "command" "OpenAchievementsDialog"
        "InGameOrder" "60"
    }
    "10"
    {
        "label" "#GameUI_Controller"
        "command" "OpenControllerDialog"
        "ConsoleOnly" "1"
        "InGameOrder" "70"
    }
    "11"
    {
        "label" "#GameUI_GameMenu_Options"
        "command" "OpenOptionsDialog"
        "InGameOrder" "80"
    }
    "11_5"
    {
        "label" "RenderNext Graphics..."
        "command" "engine rendernext_video_options"
        "InGameOrder" "85"
    }
    "12"
    {
        "label" "#GameUI_GameMenu_Quit"
        "command" "Quit"
        "InGameOrder" "90"
    }
}
