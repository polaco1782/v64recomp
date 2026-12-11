set(RECOMP_ROM "${CMAKE_SOURCE_DIR}/local/quake.us.z64")
set(RECOMP_SAVE "${CMAKE_SOURCE_DIR}/local/saves/quake-us.mpk")
set(RECOMP_GAME_SOURCES controls.c reaper.c zeus.c reflections.c)
set(RECOMP_OPTIMIZE_DEBUG_DEFAULT ON)
set(RECOMP_GAME_60FPS ON)
set_property(SOURCE "${CMAKE_SOURCE_DIR}/runtime/game.c" APPEND PROPERTY COMPILE_DEFINITIONS RECOMP_LEVEL_REFLECTIONS)
include("${CMAKE_SOURCE_DIR}/cmake/Game.cmake")

set(QUAKE_REAPER_ARCHIVE "" CACHE FILEPATH "Optional private ReaperBot 0.81 distribution zip")
set(QUAKE_ZEUS_ARCHIVE "" CACHE FILEPATH "Optional private ZeusBot 2.05 standard distribution zip")
foreach(bot IN ITEMS reaper zeus)
    string(TOUPPER "${bot}" upper)
    set(archive "${QUAKE_${upper}_ARCHIVE}")
    if(archive)
        set(program "${RECOMP_GENERATED}/${bot}_program.inc")
        add_custom_command(OUTPUT "${program}"
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/bot_program.py"
                    "${archive}" "${program}" --bot "${bot}"
            DEPENDS "${archive}" "${CMAKE_CURRENT_SOURCE_DIR}/bot_program.py"
            VERBATIM)
        add_custom_target(quake_${bot}_program DEPENDS "${program}")
        add_dependencies(${RECOMP_GAME} quake_${bot}_program)
        set_property(SOURCE ${bot}.c APPEND PROPERTY COMPILE_DEFINITIONS QUAKE_${upper}_PROGRAM=1)
    endif()
endforeach()
