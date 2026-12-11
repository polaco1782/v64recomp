set(RECOMP_ROM "${CMAKE_SOURCE_DIR}/local/goldeneye.us.z64")
set(RECOMP_SAVE "${CMAKE_SOURCE_DIR}/local/saves/goldeneye-us.eeprom")
set(RECOMP_GAME_SOURCES input.c audio_dma.c fov.c ai.c graphics.c)
set(RECOMP_OPTIMIZE_DEBUG_DEFAULT ON)
set(RECOMP_GAME_60FPS ON)
include("${CMAKE_SOURCE_DIR}/cmake/Game.cmake")
target_link_libraries(${RECOMP_GAME} PRIVATE recomp_rdp)

# The optional speed policy specializes FP helpers through IPO. The default
# compact CPU policy keeps these helpers shared instead of copying them into
# translated functions; the size audit measured substantial expansion from IPO.
if(NOT RECOMP_OPTIMIZE_SIZE)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT goldeneye_ipo_supported OUTPUT goldeneye_ipo_error LANGUAGES ${RECOMP_GAME_LANGUAGES})
    if(goldeneye_ipo_supported)
        set_property(TARGET goldeneye-us recomp_runtime PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
        target_compile_definitions(recomp_runtime PRIVATE "$<$<CONFIG:Release>:RECOMP_FPU_SPECIALIZE>")
    else()
        message(STATUS "GoldenEye Release IPO unavailable: ${goldeneye_ipo_error}")
    endif()
endif()
