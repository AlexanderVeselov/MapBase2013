# RadeonRays 4.1 (thirdparty/RadeonRays_SDK) as a static library with only its DX12 compute backend,
# for RenderNext's ray traced sun shadows. Its own CMakeLists.txt needs an installed spdlog and gtest,
# so the sources are listed here; spdlog comes header-only from thirdparty/spdlog.

set(RADEONRAYS_ROOT "${SOURCE_SDK_ROOT}/thirdparty/RadeonRays_SDK/src/core")
set(RADEONRAYS_DXC "${SOURCE_SDK_ROOT}/thirdparty/GpuApi/third_party/dxc_2022_12_16/bin/x86/dxc.exe")

# Signed replacements for the SDK's embedded kernels, found before ${RADEONRAYS_ROOT}/src/dx.
set(RADEONRAYS_KERNEL_DIR "${CMAKE_BINARY_DIR}/radeonrays_kernels")
set(RADEONRAYS_KERNEL_HEADER "${RADEONRAYS_KERNEL_DIR}/src/dx/mapped_kernels.h")
file(GLOB_RECURSE RADEONRAYS_KERNEL_SOURCES CONFIGURE_DEPENDS
    "${RADEONRAYS_ROOT}/src/dx/kernels/*.hlsl"
    "${RADEONRAYS_ROOT}/src/dx/algorithm/kernels/*.hlsl")
add_custom_command(
    OUTPUT "${RADEONRAYS_KERNEL_HEADER}"
    COMMAND "${CMAKE_COMMAND}"
        "-DDXC=${RADEONRAYS_DXC}"
        "-DRR_DX_DIR=${RADEONRAYS_ROOT}/src/dx"
        "-DOUTPUT=${RADEONRAYS_KERNEL_HEADER}"
        "-DWORK_DIR=${RADEONRAYS_KERNEL_DIR}/blobs"
        -P "${CMAKE_CURRENT_LIST_DIR}/RadeonRaysKernels.cmake"
    DEPENDS ${RADEONRAYS_KERNEL_SOURCES} "${CMAKE_CURRENT_LIST_DIR}/RadeonRaysKernels.cmake"
    COMMENT "Compiling RadeonRays kernels"
    VERBATIM)

add_library(radeonrays STATIC
    "${RADEONRAYS_ROOT}/src/radeonrays.cpp"
    "${RADEONRAYS_ROOT}/src/utils/logger.cpp"
    "${RADEONRAYS_ROOT}/src/dx/algorithm/compress_triangles.cpp"
    "${RADEONRAYS_ROOT}/src/dx/algorithm/radix_sort.cpp"
    "${RADEONRAYS_ROOT}/src/dx/algorithm/scan.cpp"
    "${RADEONRAYS_ROOT}/src/dx/command_stream.cpp"
    "${RADEONRAYS_ROOT}/src/dx/common.cpp"
    "${RADEONRAYS_ROOT}/src/dx/device.cpp"
    "${RADEONRAYS_ROOT}/src/dx/fallback_intersector.cpp"
    "${RADEONRAYS_ROOT}/src/dx/geometry_trace.cpp"
    "${RADEONRAYS_ROOT}/src/dx/hlbvh_builder.cpp"
    "${RADEONRAYS_ROOT}/src/dx/hlbvh_top_level_builder.cpp"
    "${RADEONRAYS_ROOT}/src/dx/intersector_dispatch.cpp"
    "${RADEONRAYS_ROOT}/src/dx/restructure_hlbvh.cpp"
    "${RADEONRAYS_ROOT}/src/dx/scene_trace.cpp"
    "${RADEONRAYS_ROOT}/src/dx/shader_compiler.cpp"
    "${RADEONRAYS_ROOT}/src/dx/update_hlbvh.cpp"
    "${RADEONRAYS_KERNEL_HEADER}"
)

target_compile_features(radeonrays PRIVATE cxx_std_17)
target_include_directories(radeonrays
    PUBLIC
        "${RADEONRAYS_ROOT}/include"
    PRIVATE
        "${RADEONRAYS_KERNEL_DIR}"
        "${RADEONRAYS_ROOT}"
        "${RADEONRAYS_ROOT}/src"
        "${SOURCE_SDK_ROOT}/thirdparty/spdlog/include"
        "${SOURCE_SDK_ROOT}/thirdparty/GpuApi/third_party/dxc_2022_12_16/inc"
)
# RR_EXPORT_API keeps RR_API from becoming dllimport, for consumers too. RR_EMBEDDED_KERNELS makes it
# take the kernels from the generated mapped_kernels.h instead of compiling them from files.
target_compile_definitions(radeonrays
    PUBLIC
        RR_EXPORT_API
    PRIVATE
        RR_ENABLE_DX12=1
        RR_EMBEDDED_KERNELS
        NOMINMAX
        WIN32_LEAN_AND_MEAN
)
if(MSVC)
    target_compile_options(radeonrays PRIVATE /W0 /EHsc /bigobj /utf-8)
endif()
target_link_libraries(radeonrays PRIVATE d3d12 dxgi dxguid)
set_property(TARGET radeonrays PROPERTY FOLDER "thirdparty")
