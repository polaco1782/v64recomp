if(NOT TARGET CURL::libcurl)
    find_package(CURL 7.85 REQUIRED)
endif()
add_library(recomp_miniz STATIC "${PROJECT_SOURCE_DIR}/third_party/miniz/miniz.c")
target_compile_definitions(recomp_miniz PRIVATE MINIZ_NO_ZLIB_COMPATIBLE_NAMES)

add_library(recomp_texture_editor STATIC editor.c editor.h editor_ai.c editor_ai.h editor_ai_proxy.c
    texture_pack.c texture_pack.h)
target_compile_definitions(recomp_texture_editor PRIVATE SDL_MAIN_HANDLED)
target_include_directories(recomp_texture_editor SYSTEM PRIVATE
    "${PROJECT_SOURCE_DIR}/third_party/miniz" "${PROJECT_SOURCE_DIR}/third_party/stb")
target_link_libraries(recomp_texture_editor PRIVATE recomp_runtime recomp_miniz CURL::libcurl SDL2::SDL2)
if(MSVC)
    target_compile_options(recomp_texture_editor PRIVATE /W4 /fp:strict)
    # stb_image initializes a static float with a division, which MSVC rejects under /fp:strict.
    set_source_files_properties(texture_pack.c PROPERTIES COMPILE_OPTIONS /fp:precise)
else()
    target_compile_options(recomp_texture_editor PRIVATE -Wall -Wextra -Werror -g1 -fno-omit-frame-pointer -fno-fast-math -ffp-contract=off)
endif()
recomp_source_groups(recomp_texture_editor)
recomp_optimize_release_target(recomp_texture_editor)

configure_file("${PROJECT_SOURCE_DIR}/licenses/miniz.txt" "${RECOMP_PACKAGE_DIRECTORY}/licenses/miniz.txt" COPYONLY)
