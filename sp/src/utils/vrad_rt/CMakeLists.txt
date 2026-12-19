cmake_minimum_required(VERSION 3.22)
project(vrad_rt LANGUAGES CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Configure vrad_rt separately with -A x64")
endif()

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(GPU_API_BUILD_VULKAN OFF CACHE BOOL "" FORCE)
set(GPU_API_BUILD_SAMPLES OFF CACHE BOOL "" FORCE)
get_filename_component(GPU "${CMAKE_CURRENT_SOURCE_DIR}/../../thirdparty/GpuApi" ABSOLUTE)
add_subdirectory("${GPU}" gpuapi)

add_executable(vrad_rt main.cpp bsp.cpp scene.cpp ambient.cpp materials.cpp vtf.cpp lights.cpp gpu.cpp view.cpp)
target_compile_features(vrad_rt PRIVATE cxx_std_20)
target_compile_definitions(vrad_rt PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
target_compile_definitions(vrad_rt PRIVATE $<$<CONFIG:Debug>:_HAS_ITERATOR_DEBUGGING=0>)
target_include_directories(vrad_rt PRIVATE ../../public "${GPU}/src/d3d12")
target_link_libraries(vrad_rt PRIVATE GpuApi glfw3::glfw3)
set(DXC "${GPU}/third_party/dxc_2022_12_16/bin/x64")
add_custom_target(bake_assets
    COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:vrad_rt>"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/bake.hlsl" "${CMAKE_CURRENT_SOURCE_DIR}/view.hlsl" "${CMAKE_CURRENT_SOURCE_DIR}/probes.hlsli" "${CMAKE_CURRENT_SOURCE_DIR}/probes_vs.hlsl" "${CMAKE_CURRENT_SOURCE_DIR}/probes_ps.hlsl" "${CMAKE_CURRENT_SOURCE_DIR}/../../game/client/render_next/shaders/vrad_light.hlsli" "${DXC}/dxcompiler.dll" "${DXC}/dxil.dll"
        "$<TARGET_FILE_DIR:vrad_rt>" VERBATIM)
add_dependencies(vrad_rt bake_assets)

include(CTest)
if(BUILD_TESTING)
    add_executable(test_lightmaps test_lightmaps.cpp)
    target_compile_features(test_lightmaps PRIVATE cxx_std_17)
    target_include_directories(test_lightmaps PRIVATE ../../public)
    add_test(NAME lightmap_loader COMMAND test_lightmaps)
    set(RENDER_NEXT "${CMAKE_CURRENT_SOURCE_DIR}/../../game/client/render_next")
    add_executable(test_render_math test_render_math.cpp)
    target_compile_features(test_render_math PRIVATE cxx_std_20)
    target_compile_definitions(test_render_math PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
        $<$<CONFIG:Debug>:_HAS_ITERATOR_DEBUGGING=0>)
    target_include_directories(test_render_math PRIVATE ../../public "${GPU}/src/d3d12")
    target_link_libraries(test_render_math PRIVATE GpuApi)
    add_dependencies(test_render_math bake_assets)
    add_test(NAME render_math_gpu COMMAND test_render_math "${RENDER_NEXT}/shaders"
        "${CMAKE_CURRENT_SOURCE_DIR}/test_render_math.hlsl")
    add_executable(test_local_shadow_budget test_local_shadow_budget.cpp)
    target_compile_features(test_local_shadow_budget PRIVATE cxx_std_17)
    target_include_directories(test_local_shadow_budget PRIVATE "${RENDER_NEXT}")
    add_test(NAME local_shadow_budget COMMAND test_local_shadow_budget)
    add_executable(test_local_shadow_cache test_local_shadow_cache.cpp)
    target_compile_features(test_local_shadow_cache PRIVATE cxx_std_17)
    target_include_directories(test_local_shadow_cache PRIVATE "${RENDER_NEXT}")
    add_test(NAME local_shadow_cache COMMAND test_local_shadow_cache)
    add_executable(test_cascades test_cascades.cpp)
    target_compile_features(test_cascades PRIVATE cxx_std_17)
    target_include_directories(test_cascades PRIVATE "${RENDER_NEXT}")
    add_test(NAME cascade_stability COMMAND test_cascades)
    add_executable(test_world_partition test_world_partition.cpp)
    target_compile_features(test_world_partition PRIVATE cxx_std_17)
    target_include_directories(test_world_partition PRIVATE "${RENDER_NEXT}")
    add_test(NAME world_partition COMMAND test_world_partition)
    add_executable(test_motion_history test_motion_history.cpp)
    target_compile_features(test_motion_history PRIVATE cxx_std_17)
    target_include_directories(test_motion_history PRIVATE "${RENDER_NEXT}")
    add_test(NAME entity_motion_history COMMAND test_motion_history)
    foreach(shader auto_exposure.cs bloom_downsample.cs bloom_upsample.cs copy_background.cs post_process.cs
            copy_depth.cs render_decal.ps render_scene.vs render_scene.ps
            render_shadowmap.vs render_shadowmap.ps render_sky.cs render_translucent.ps
            rt_prepass.ps rt_reflect_rays.cs rt_reflect_shade.cs rt_resolve.cs
            rt_sun_finalize.cs rt_sun_rays.cs taa_resolve.cs)
        get_filename_component(stage "${shader}" LAST_EXT)
        string(SUBSTRING "${stage}" 1 2 stage)
        add_test(NAME "compile_${shader}" COMMAND "${DXC}/dxc.exe" -T "${stage}_6_5" -E main -Zpr
            -Fo "${CMAKE_CURRENT_BINARY_DIR}/${shader}.dxil" "${RENDER_NEXT}/shaders/${shader}")
    endforeach()
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        set(VRAD_REFERENCE_SDK "" CACHE PATH "Optional Source SDK Base 2013 Singleplayer installation for VRAD parity test")
        if(VRAD_REFERENCE_SDK)
            add_test(NAME vrad_reference COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/test_vrad_reference.py" "${VRAD_REFERENCE_SDK}" "$<TARGET_FILE:vrad_rt>")
        endif()
        add_test(NAME bake_gpu COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_bake.py"
            "$<TARGET_FILE:vrad_rt>" "${CMAKE_CURRENT_SOURCE_DIR}/../../../game/mod_hl2/maps/sdk_vehicles.bsp")
    endif()
endif()
