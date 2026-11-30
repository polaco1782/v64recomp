if(NOT TARGET SDL2::SDL2)
    find_package(SDL2 REQUIRED)
endif()
add_library(recomp_rdp STATIC backends/rdp_triangle.c include/rdp_triangle.h)
target_link_libraries(recomp_rdp PUBLIC recomp_runtime)
if(MSVC)
    target_compile_options(recomp_rdp PRIVATE /W4 /fp:strict)
else()
    target_compile_options(recomp_rdp PRIVATE -Wall -Wextra -Werror -g1 -fno-omit-frame-pointer -fno-fast-math -ffp-contract=off)
endif()
add_library(recomp_input STATIC backends/input.c backends/renderer_input.c include/renderer_input.h)
target_include_directories(recomp_input PUBLIC include)
target_compile_definitions(recomp_input PRIVATE SDL_MAIN_HANDLED)
target_link_libraries(recomp_input PRIVATE SDL2::SDL2)
add_library(recomp_rdp_gles2 STATIC
    backends/gles2/interpolation.c
    backends/gles2/rdp.c
    backends/gles2/render_queue.c
    backends/gles2/context.c
    backends/renderer_controls.c
    backends/gles2/framebuffer.c
    backends/gles2/hq2x.c
    backends/gles2/hq2x.h
    backends/gles2/textures.c
    backends/gles2/diagnostics/diagnostics.h
    backends/gles2/diagnostics/views.c
    backends/gles2/diagnostics/combiner.c
    backends/gles2/diagnostics/blend_inspector.c
    backends/gles2/combiner.c
    backends/gles2/diagnostics/wireframe.c
    backends/gles2/internal.h
    backends/gles2/screen_space.h
    include/rdp_gles2.h)
target_link_libraries(recomp_rdp_gles2 PUBLIC recomp_rdp SDL2::SDL2 PRIVATE recomp_input)
target_compile_definitions(recomp_rdp_gles2 PRIVATE SDL_MAIN_HANDLED)
target_include_directories(recomp_rdp_gles2 PRIVATE backends)
target_include_directories(recomp_rdp_gles2 SYSTEM PRIVATE "${PROJECT_SOURCE_DIR}/third_party/stb")
configure_file("licenses/stb.txt" "${CMAKE_BINARY_DIR}/bin/licenses/stb.txt" COPYONLY)

configure_file("licenses/hq2x.txt" "${CMAKE_BINARY_DIR}/bin/licenses/hq2x.txt" COPYONLY)

set(_imgui "${PROJECT_SOURCE_DIR}/third_party/cimgui/imgui")
option(RECOMP_GLES2_CHEATS "Build the GameShark overlay from the pinned Dear ImGui sources" ON)
if(RECOMP_GLES2_CHEATS)
    enable_language(CXX)
    add_library(recomp_imgui STATIC third_party/cimgui/cimgui.cpp
        "${_imgui}/imgui.cpp" "${_imgui}/imgui_demo.cpp" "${_imgui}/imgui_draw.cpp"
        "${_imgui}/imgui_tables.cpp" "${_imgui}/imgui_widgets.cpp"
        "${_imgui}/backends/imgui_impl_sdl2.cpp" "${_imgui}/backends/imgui_impl_opengl3.cpp")
    target_compile_features(recomp_imgui PRIVATE cxx_std_17)
    target_compile_definitions(recomp_imgui PRIVATE IMGUI_IMPL_OPENGL_ES3 IMGUI_DISABLE_OBSOLETE_FUNCTIONS
        "IMGUI_IMPL_API=extern \"C\"" CIMGUI_NO_EXPORT)
    target_include_directories(recomp_imgui SYSTEM PRIVATE "${_imgui}")
    target_link_libraries(recomp_imgui PRIVATE SDL2::SDL2)
    add_library(recomp_gles2_cheats STATIC backends/cheat_database.c backends/cheat_overlay.c)
    target_compile_definitions(recomp_gles2_cheats PRIVATE SDL_MAIN_HANDLED CIMGUI_NO_EXPORT)
    target_include_directories(recomp_gles2_cheats SYSTEM PRIVATE third_party/cimgui)
    target_link_libraries(recomp_gles2_cheats PRIVATE recomp_runtime recomp_imgui SDL2::SDL2)
    if(NOT EMSCRIPTEN)
        find_package(CURL 7.85 REQUIRED)
        find_path(RECOMP_GLES3_INCLUDE_DIR GLES3/gl3.h REQUIRED)
        find_library(RECOMP_GLES_LIBRARY NAMES GLESv2 libGLESv2 REQUIRED)
        target_include_directories(recomp_imgui SYSTEM PRIVATE "${RECOMP_GLES3_INCLUDE_DIR}")
        target_link_libraries(recomp_imgui PRIVATE "${RECOMP_GLES_LIBRARY}")
        target_link_libraries(recomp_gles2_cheats PRIVATE CURL::libcurl)
    endif()
    configure_file("third_party/cimgui/LICENSE" "${CMAKE_BINARY_DIR}/bin/licenses/cimgui.txt" COPYONLY)
    configure_file("${_imgui}/LICENSE.txt" "${CMAKE_BINARY_DIR}/bin/licenses/Dear-ImGui.txt" COPYONLY)
    target_link_libraries(recomp_rdp_gles2 PRIVATE recomp_gles2_cheats)
    target_compile_definitions(recomp_rdp_gles2 PRIVATE RECOMP_GLES2_CHEATS)
endif()
if(NOT EMSCRIPTEN)
    add_subdirectory(backends/gles2/texture_editor)
    target_sources(recomp_rdp_gles2 PRIVATE backends/gles2/rice.c backends/gles2/picker.c backends/gles2/rice.h)
    target_link_libraries(recomp_rdp_gles2 PRIVATE recomp_texture_editor)
    # Optional ROM-free GPU regression, not linked into game builds.
    add_executable(recomp_check_rdp_coverage EXCLUDE_FROM_ALL tools/analysis/check_rdp_coverage.c)
    target_include_directories(recomp_check_rdp_coverage PRIVATE backends backends/gles2)
    target_compile_definitions(recomp_check_rdp_coverage PRIVATE SDL_MAIN_HANDLED)
    if(TARGET recomp_gles2_cheats)
        target_compile_definitions(recomp_check_rdp_coverage PRIVATE RECOMP_GLES2_CHEATS)
    endif()
    target_link_libraries(recomp_check_rdp_coverage PRIVATE recomp_rdp_gles2)
endif()
if(MSVC)
    target_compile_options(recomp_rdp_gles2 PRIVATE /W4 /fp:strict)
else()
    target_compile_options(recomp_rdp_gles2 PRIVATE -Wall -Wextra -Werror -g1 -fno-omit-frame-pointer -fno-fast-math -ffp-contract=off)
endif()
option(RECOMP_GLES_BUILTIN "Link GLES into desktop executables as the default backend" ON)
add_library(recomp_renderer STATIC backends/renderer.c backends/torch_lights.c include/rdp_plugin.h include/torch_lights.h)
target_link_libraries(recomp_renderer PUBLIC recomp_runtime recomp_rsp SDL2::SDL2)
if(EMSCRIPTEN OR RECOMP_GLES_BUILTIN)
    target_sources(recomp_renderer PRIVATE backends/gles2/plugin.c)
    target_link_libraries(recomp_renderer PRIVATE recomp_rdp_gles2)
    target_compile_definitions(recomp_renderer PRIVATE RECOMP_GLES_BUILTIN)
    if(TARGET recomp_gles2_cheats)
        target_compile_definitions(recomp_renderer PRIVATE RECOMP_GLES2_CHEATS)
    endif()
endif()
if(MSVC)
    target_compile_options(recomp_renderer PRIVATE /W4)
else()
    target_compile_options(recomp_renderer PRIVATE -Wall -Wextra -Werror -g1 -fno-omit-frame-pointer)
endif()

if(NOT EMSCRIPTEN)
    add_library(recomp_rdp_gles_module MODULE backends/gles2/plugin.c)
    target_link_libraries(recomp_rdp_gles_module PRIVATE recomp_rdp_gles2)
    target_compile_definitions(recomp_rdp_gles_module PRIVATE RECOMP_GLES_MODULE)
    if(TARGET recomp_gles2_cheats)
        target_compile_definitions(recomp_rdp_gles_module PRIVATE RECOMP_GLES2_CHEATS)
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_link_options(recomp_rdp_gles_module PRIVATE "LINKER:--exclude-libs,ALL" "LINKER:-z,defs")
    endif()
    set_target_properties(recomp_rdp_gles_module PROPERTIES C_VISIBILITY_PRESET hidden)
    recomp_rdp_module_output(recomp_rdp_gles_module gles3)
    add_executable(recomp_check_rdp_plugin EXCLUDE_FROM_ALL tools/analysis/check_rdp_plugin.c)
    set_target_properties(recomp_check_rdp_plugin PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    target_link_libraries(recomp_check_rdp_plugin PRIVATE recomp_renderer)
    add_dependencies(recomp_check_rdp_plugin recomp_rdp_gles_module)
endif()
