if(SOURCE_SDK_GAME STREQUAL "episodic")
    include(client_episodic_sources.cmake)
    include(client_episodic_pch.cmake)
    set(CLIENT_GAME_SOURCES ${CLIENT_EPISODIC_SOURCES})
    set(CLIENT_NO_PCH_SOURCES ${CLIENT_EPISODIC_NO_PCH_SOURCES})
    set(CLIENT_GAME_CAPS EPISODIC)
    set(CLIENT_VPC_GAME episodic)
    set(CLIENT_PROTO_SUFFIX episodic)
    set(CLIENT_IS_EPISODIC TRUE)
elseif(SOURCE_SDK_GAME STREQUAL "hl2")
    include(client_hl2_sources.cmake)
    include(client_hl2_pch.cmake)
    set(CLIENT_GAME_SOURCES ${CLIENT_HL2_SOURCES})
    set(CLIENT_NO_PCH_SOURCES ${CLIENT_HL2_NO_PCH_SOURCES})
    set(CLIENT_GAME_CAPS VALVE)
    set(CLIENT_VPC_GAME valve)
    set(CLIENT_PROTO_SUFFIX hl2)
    set(CLIENT_IS_EPISODIC FALSE)
else()
    message(FATAL_ERROR "Unsupported SOURCE_SDK_GAME=${SOURCE_SDK_GAME}. Expected episodic or hl2.")
endif()

if(SOURCE_SDK_RENDER_NEXT)
    list(APPEND CLIENT_GAME_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/render_next/source_adapter/bsp/lightmap_baker.cpp")
    list(APPEND CLIENT_NO_PCH_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/render_next/source_adapter/bsp/lightmap_baker.cpp")
endif()

source_sdk_shared_library(client
    ${CLIENT_GAME_SOURCES}
)

source_sdk_copy_game_dll(client)

source_sdk_msvc_precompiled_header(client
    cbase.h
    "${CMAKE_CURRENT_SOURCE_DIR}/stdafx.cpp"
    client
    ${CLIENT_NO_PCH_SOURCES}
)

target_include_directories(client PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/hl2"
    "${CMAKE_CURRENT_SOURCE_DIR}/hl2/elements"
    "${SOURCE_SDK_ROOT}/game/shared/hl2"
    "${SOURCE_SDK_ROOT}/public"
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${SOURCE_SDK_ROOT}/game/client/generated_proto_mod_${CLIENT_PROTO_SUFFIX}"
    "${SOURCE_SDK_ROOT}/thirdparty/protobuf-2.3.0/src"
    "${SOURCE_SDK_ROOT}/vgui2/include"
    "${SOURCE_SDK_ROOT}/vgui2/controls"
    "${SOURCE_SDK_ROOT}/game/shared"
    "${CMAKE_CURRENT_SOURCE_DIR}/game_controls"
)

if(SOURCE_SDK_SIXENSE)
    target_include_directories(client PRIVATE
        "${SOURCE_SDK_ROOT}/thirdparty/sixensesdk/include"
    )
endif()

if(CLIENT_IS_EPISODIC)
    target_include_directories(client PRIVATE
        "${SOURCE_SDK_ROOT}/game/shared/episodic"
    )
endif()

target_compile_definitions(client PRIVATE
    NO_STRING_T
    CLIENT_DLL
    VECTOR
    VERSION_SAFE_STEAM_API_INTERFACES
    PROTECTED_THINGS_ENABLE
    strncpy=use_Q_strncpy_instead
    _snprintf=use_Q_snprintf_instead
    ENABLE_CHROMEHTMLWINDOW
    fopen=dont_use_fopen
    HL2_CLIENT_DLL
    _EXTERNAL_DLL_EXT=.dll
    VPCGAMECAPS=${CLIENT_GAME_CAPS}
    VPCGAME=${CLIENT_VPC_GAME}
    SOURCE1=1
    ASW_PROJECTED_TEXTURES
    DYNAMIC_RTT_SHADOWS
    GLOWS_ENABLE
)

if(SOURCE_SDK_MAPBASE_VSCRIPT)
    target_compile_definitions(client PRIVATE MAPBASE_VSCRIPT)
endif()

if(SOURCE_SDK_NEW_RESPONSE_SYSTEM)
    target_compile_definitions(client PRIVATE NEW_RESPONSE_SYSTEM)
endif()

if(SOURCE_SDK_MAPBASE_RPC)
    target_compile_definitions(client PRIVATE
        MAPBASE_RPC
        DISCORD_RPC
        STEAM_RPC
    )
endif()

if(CLIENT_IS_EPISODIC)
    target_compile_definitions(client PRIVATE HL2_EPISODIC)
endif()

source_sdk_imported_library(bitmap)
source_sdk_imported_library(choreoobjects)
source_sdk_imported_library(dmxloader)
source_sdk_imported_library(matsys_controls)
source_sdk_imported_library(particles)
source_sdk_imported_library(tier2)
source_sdk_imported_library(tier3)
source_sdk_imported_library(vtf)
source_sdk_imported_library(steam_api)
source_sdk_imported_library(libz)
source_sdk_imported_library(libprotobuf)
source_sdk_imported_common_library(libcurl)

if(SOURCE_SDK_MAPBASE_RPC)
    source_sdk_imported_library(discord-rpc)
endif()

target_link_libraries(client PRIVATE
    bitmap
    choreoobjects
    dmxloader
    mathlib
    raytrace
    matsys_controls
    particles
    tier2
    tier3
    vgui_controls
    vtf
    steam_api
    libcurl
    libz
    libprotobuf
)

if(SOURCE_SDK_MAPBASE_VSCRIPT)
    target_link_libraries(client PRIVATE vscript)
endif()

if(SOURCE_SDK_NEW_RESPONSE_SYSTEM)
    target_link_libraries(client PRIVATE responserules)
endif()

if(SOURCE_SDK_MAPBASE_RPC)
    target_link_libraries(client PRIVATE discord-rpc)
endif()

if(SOURCE_SDK_RENDER_NEXT)
    target_compile_definitions(client PRIVATE SOURCE_SDK_RENDER_NEXT)
    # Keep the x64 DXR tool and its DXC runtime isolated from the Win32 client.
    # The nested build is incremental, including changes to bake.hlsl.
    if(CMAKE_GENERATOR MATCHES "Visual Studio")
        include(ExternalProject)
        set(baker_build "${CMAKE_BINARY_DIR}/render_next_baker")
        ExternalProject_Add(vrad_rt_host
            SOURCE_DIR "${SOURCE_SDK_ROOT}/utils/vrad_rt"
            BINARY_DIR "${baker_build}"
            CMAKE_GENERATOR "${CMAKE_GENERATOR}"
            CMAKE_GENERATOR_PLATFORM x64
            CMAKE_ARGS -DBUILD_TESTING=OFF
            BUILD_COMMAND "${CMAKE_COMMAND}" --build <BINARY_DIR> --config Release --target vrad_rt
            BUILD_ALWAYS TRUE
            INSTALL_COMMAND "")
        set(baker_files "${baker_build}/Release/vrad_rt.exe" "${baker_build}/Release/bake.hlsl" "${baker_build}/Release/view.hlsl" "${baker_build}/Release/probes.hlsli" "${baker_build}/Release/probes_vs.hlsl" "${baker_build}/Release/probes_ps.hlsl" "${baker_build}/Release/vrad_light.hlsli"
            "${baker_build}/Release/dxcompiler.dll" "${baker_build}/Release/dxil.dll")
        add_custom_target(stage_vrad_rt
            COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:client>/vrad_rt"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different ${baker_files} "$<TARGET_FILE_DIR:client>/vrad_rt"
            VERBATIM)
        if(SOURCE_SDK_COPY_GAME_DLLS)
            add_custom_command(TARGET stage_vrad_rt POST_BUILD
                COMMAND "${CMAKE_COMMAND}" -E make_directory "${SOURCE_SDK_GAME_DLL_OUTPUT_DIR}/vrad_rt"
                COMMAND "${CMAKE_COMMAND}" -E copy_if_different ${baker_files} "${SOURCE_SDK_GAME_DLL_OUTPUT_DIR}/vrad_rt"
                VERBATIM)
        endif()
        add_dependencies(stage_vrad_rt vrad_rt_host)
        add_dependencies(client stage_vrad_rt)
    endif()
    target_include_directories(client PRIVATE
        "${SOURCE_SDK_ROOT}/thirdparty/GpuApi/src/d3d12"
    )
    target_link_libraries(client PRIVATE
        GpuApi
        imguizmo
        radeonrays
        d3d11.lib
        d3d11.lib
        d3d12.lib
        dxgi.lib
        d3dcompiler.lib
    )

    set(gpu_api_dxc_bin_dir "${SOURCE_SDK_ROOT}/thirdparty/GpuApi/third_party/dxc_2022_12_16/bin/x86")

    add_custom_command(TARGET client POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${gpu_api_dxc_bin_dir}/dxcompiler.dll" "$<TARGET_FILE_DIR:client>/dxcompiler.dll"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${gpu_api_dxc_bin_dir}/dxil.dll" "$<TARGET_FILE_DIR:client>/dxil.dll"
        COMMENT "Copying GpuApi DXC runtime next to client.dll"
        VERBATIM
    )

    if(SOURCE_SDK_COPY_GAME_DLLS)
        add_custom_command(TARGET client POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${gpu_api_dxc_bin_dir}/dxcompiler.dll" "${SOURCE_SDK_GAME_DLL_OUTPUT_DIR}/dxcompiler.dll"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${gpu_api_dxc_bin_dir}/dxil.dll" "${SOURCE_SDK_GAME_DLL_OUTPUT_DIR}/dxil.dll"
            COMMENT "Copying GpuApi DXC runtime to ${SOURCE_SDK_GAME_DLL_OUTPUT_DIR}"
            VERBATIM
        )
    endif()
endif()

