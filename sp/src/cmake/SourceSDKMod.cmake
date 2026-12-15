# Deploys the mod in SourceMods. Its gameinfo.txt mounts retail Half-Life 2,
# Episode One and Episode Two content; Source SDK Base 2013 Singleplayer runs it.

set(SOURCE_SDK_MOD_NAME "mapbase2013" CACHE STRING "Mod folder name under SourceMods and sp/game.")
option(SOURCE_SDK_DEPLOY_MOD "Write gameinfo.txt to SOURCE_SDK_MOD_DIR and copy game DLLs to its bin folder." ON)

# Steam libraries: the install from the registry, then every library in libraryfolders.vdf.
function(source_sdk_find_steam_libraries out_steam out_libraries)
    set(steam "")
    if(CMAKE_HOST_WIN32)
        cmake_host_system_information(RESULT steam QUERY WINDOWS_REGISTRY "HKCU/Software/Valve/Steam"
            VALUE "SteamPath" ERROR_VARIABLE registry_error)
    endif()
    set(libraries "")
    if(steam)
        file(TO_CMAKE_PATH "${steam}" steam)
        list(APPEND libraries "${steam}")
        if(EXISTS "${steam}/steamapps/libraryfolders.vdf")
            file(STRINGS "${steam}/steamapps/libraryfolders.vdf" lines REGEX "^[ \t]*\"path\"")
            foreach(line IN LISTS lines)
                if(line MATCHES "\"path\"[ \t]+\"([^\"]+)\"")
                    string(REPLACE "\\\\" "/" library "${CMAKE_MATCH_1}")
                    file(TO_CMAKE_PATH "${library}" library)
                    list(APPEND libraries "${library}")
                endif()
            endforeach()
        endif()
        list(REMOVE_DUPLICATES libraries)
    endif()
    set(${out_steam} "${steam}" PARENT_SCOPE)
    set(${out_libraries} "${libraries}" PARENT_SCOPE)
endfunction()

function(source_sdk_find_app out_var app_folder marker)
    foreach(library IN LISTS ARGN)
        if(EXISTS "${library}/steamapps/common/${app_folder}/${marker}")
            set(${out_var} "${library}/steamapps/common/${app_folder}" PARENT_SCOPE)
            return()
        endif()
    endforeach()
    set(${out_var} "" PARENT_SCOPE)
endfunction()

source_sdk_find_steam_libraries(source_sdk_steam_dir source_sdk_steam_libraries)
source_sdk_find_app(source_sdk_default_hl2_dir "Half-Life 2" "hl2/hl2_pak_dir.vpk" ${source_sdk_steam_libraries})
source_sdk_find_app(source_sdk_default_base_dir "Source SDK Base 2013 Singleplayer" "hl2.exe"
    ${source_sdk_steam_libraries})
set(source_sdk_default_mod_dir "")
if(source_sdk_steam_dir)
    set(source_sdk_default_mod_dir "${source_sdk_steam_dir}/steamapps/sourcemods/${SOURCE_SDK_MOD_NAME}")
endif()

set(SOURCE_SDK_HL2_DIR "${source_sdk_default_hl2_dir}" CACHE PATH "Retail Half-Life 2 install whose hl2, episodic and ep2 content the mod mounts.")
set(SOURCE_SDK_BASE_DIR "${source_sdk_default_base_dir}" CACHE PATH "Source SDK Base 2013 Singleplayer install (hl2.exe) that runs the mod.")
set(SOURCE_SDK_MOD_DIR "${source_sdk_default_mod_dir}" CACHE PATH "Deployed mod folder, normally <Steam>/steamapps/sourcemods/<SOURCE_SDK_MOD_NAME>.")

if(SOURCE_SDK_DEPLOY_MOD)
    if(NOT SOURCE_SDK_MOD_DIR)
        message(FATAL_ERROR "SOURCE_SDK_DEPLOY_MOD=ON needs SOURCE_SDK_MOD_DIR (Steam was not found).")
    endif()
    if(NOT EXISTS "${SOURCE_SDK_HL2_DIR}/hl2/hl2_pak_dir.vpk")
        message(FATAL_ERROR "SOURCE_SDK_HL2_DIR must point at a Half-Life 2 install, got '${SOURCE_SDK_HL2_DIR}'.")
    endif()
    set(source_sdk_mod_template "${CMAKE_SOURCE_DIR}/../game/${SOURCE_SDK_MOD_NAME}/gameinfo.txt.in")
    if(NOT EXISTS "${source_sdk_mod_template}")
        message(FATAL_ERROR "Missing mod template ${source_sdk_mod_template}.")
    endif()
    configure_file("${source_sdk_mod_template}" "${SOURCE_SDK_MOD_DIR}/gameinfo.txt" @ONLY)
    file(MAKE_DIRECTORY "${SOURCE_SDK_MOD_DIR}/bin" "${SOURCE_SDK_MOD_DIR}/custom")

    # Retail Half-Life 2 ships UI files for its newer engine: HudLayout.res
    # uses [$DECK] conditionals this KeyValues cannot parse, and its scheme
    # fonts miss glyphs. The mod folder comes first: use the SDK's own files.
    set(source_sdk_mod_hl2 "${CMAKE_SOURCE_DIR}/../game/mod_hl2")
    foreach(file IN ITEMS resource/ClientScheme.res resource/GameMenu.res resource/HL2EP2.ttf scripts/HudLayout.res)
        configure_file("${source_sdk_mod_hl2}/${file}" "${SOURCE_SDK_MOD_DIR}/${file}" COPYONLY)
    endforeach()
    configure_file("${source_sdk_mod_hl2}/resource/mod_hl2_english.txt"
        "${SOURCE_SDK_MOD_DIR}/resource/${SOURCE_SDK_MOD_NAME}_english.txt" COPYONLY)

    # Copy the game DLLs into the mod unless another folder was chosen.
    if(NOT SOURCE_SDK_GAME_DLL_OUTPUT_DIR)
        set(SOURCE_SDK_COPY_GAME_DLLS ON CACHE BOOL "Copy built game DLLs to SOURCE_SDK_GAME_DLL_OUTPUT_DIR after build." FORCE)
        set(SOURCE_SDK_GAME_DLL_OUTPUT_DIR "${SOURCE_SDK_MOD_DIR}/bin" CACHE PATH
            "Directory where built game DLLs are copied when SOURCE_SDK_COPY_GAME_DLLS is ON." FORCE)
    endif()
    message(STATUS "Mod: ${SOURCE_SDK_MOD_DIR} (Half-Life 2 content: ${SOURCE_SDK_HL2_DIR})")
endif()
