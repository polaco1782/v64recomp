# Build directly against the v64recomp branch of the RT64 fork.
set(RECOMP_RT64_SOURCE_DIR "" CACHE PATH "Recursive checkout of the patched v64recomp RT64 fork")
set(_rt64_src "${RECOMP_RT64_SOURCE_DIR}/src")
if(NOT EXISTS "${_rt64_src}/hle/rt64_application.h" OR
        NOT EXISTS "${_rt64_src}/contrib/plume/CMakeLists.txt")
    message(FATAL_ERROR "Set RECOMP_RT64_SOURCE_DIR to a recursive checkout of the patched RT64 fork")
endif()
file(STRINGS "${_rt64_src}/hle/rt64_application.h" _rt64_lle REGEX "processRecompiledRDP")
file(STRINGS "${_rt64_src}/hle/rt64_state.h" _rt64_native_aspect REGEX "float nativeAspect.*forcePresent")
if(NOT _rt64_lle OR NOT _rt64_native_aspect)
    message(FATAL_ERROR "RT64 checkout lacks the v64recomp raw-RDP or VI aspect support; see docs/rdp-plugins.md")
endif()

enable_language(CXX)
set(RT64_STATIC ON CACHE BOOL "" FORCE)
set(RT64_SDL_WINDOW_VULKAN OFF CACHE BOOL "" FORCE)
add_subdirectory("${RECOMP_RT64_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/rt64" EXCLUDE_FROM_ALL)
target_link_libraries(rt64 SDL2::SDL2)
include("${CMAKE_CURRENT_LIST_DIR}/RT64Fixes.cmake")

add_library(recomp_rdp_rt64_module MODULE backends/rt64/plugin.cpp)
target_compile_features(recomp_rdp_rt64_module PRIVATE cxx_std_17)
target_compile_definitions(recomp_rdp_rt64_module PRIVATE HLSL_CPU FFX_GCC IMGUI_IMPL_VULKAN_NO_PROTOTYPES SDL_MAIN_HANDLED)
target_include_directories(recomp_rdp_rt64_module PRIVATE include)
target_include_directories(recomp_rdp_rt64_module SYSTEM PRIVATE
    "${_rt64_src}" "${_rt64_src}/contrib" "${_rt64_src}/contrib/plume"
    "${_rt64_src}/contrib/imgui" "${_rt64_src}/contrib/hlslpp/include"
    "${_rt64_src}/contrib/mupen64plus-core/src/api")
target_link_libraries(recomp_rdp_rt64_module PRIVATE rt64 SDL2::SDL2 recomp_input)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(recomp_rdp_rt64_module PRIVATE "LINKER:--exclude-libs,ALL" "LINKER:-z,defs")
endif()
set_target_properties(recomp_rdp_rt64_module PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
recomp_rdp_module_output(recomp_rdp_rt64_module rt64)
install(TARGETS recomp_rdp_rt64_module DESTINATION . COMPONENT rt64)
configure_file("${RECOMP_RT64_SOURCE_DIR}/LICENSE" "${CMAKE_BINARY_DIR}/bin/licenses/RT64.txt" COPYONLY)
install(FILES "${CMAKE_BINARY_DIR}/bin/licenses/RT64.txt" DESTINATION licenses COMPONENT rt64)
foreach(_notice IN ITEMS
        ddspp/LICENSE hlslpp/LICENSE im3d/LICENSE imgui/LICENSE.txt implot/LICENSE
        nativefiledialog-extended/LICENSE plume/LICENSE re-spirv/LICENSE spirv-cross/LICENSE
        stb/LICENSE xxHash/LICENSE zstd/LICENSE
        plume/contrib/Vulkan-Headers/LICENSE.md plume/contrib/Vulkan-Headers/LICENSES/Apache-2.0.txt
        plume/contrib/Vulkan-Headers/LICENSES/MIT.txt
        plume/contrib/VulkanMemoryAllocator/LICENSE.txt plume/contrib/volk/LICENSE.md)
    string(REPLACE "/" "-" _filename "RT64-${_notice}")
    configure_file("${_rt64_src}/contrib/${_notice}"
        "${CMAKE_BINARY_DIR}/bin/licenses/${_filename}" COPYONLY)
    install(FILES "${CMAKE_BINARY_DIR}/bin/licenses/${_filename}" DESTINATION licenses COMPONENT rt64)
endforeach()
if(WIN32)
    set(_dxc_bin "${_rt64_src}/contrib/dxc/bin/x64")
    foreach(_dll IN ITEMS dxcompiler.dll dxil.dll)
        add_custom_command(TARGET recomp_rdp_rt64_module POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_dxc_bin}/${_dll}"
                "$<TARGET_FILE_DIR:recomp_rdp_rt64_module>" VERBATIM)
        install(FILES "${_dxc_bin}/${_dll}" DESTINATION . COMPONENT rt64)
    endforeach()
endif()
