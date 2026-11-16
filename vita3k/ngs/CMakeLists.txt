add_library(
	ngs
	STATIC
	src/modules/atrac9.cpp
	src/modules/compressor.cpp
	src/modules/delay.cpp
	src/modules/distortion.cpp
	src/modules/envelope.cpp
	src/modules/equalizer.cpp
	src/modules/filter.cpp
	src/modules/generator.cpp
	src/modules/mixer.cpp
	src/modules/output.cpp
	src/modules/pauser.cpp
	src/modules/pitchshift.cpp
	src/modules/player.cpp
	src/modules/reverb.cpp
	src/definitions.cpp
	src/ngs.cpp
	src/rack_storage.cpp
	src/rate_resampler.cpp
	src/route.cpp
	src/scheduler.cpp)

target_include_directories(ngs PUBLIC include)
target_link_libraries(ngs PUBLIC codec)
target_link_libraries(ngs PRIVATE util mem kernel cpu ffmpeg)

option(VITA3K_NGS_STORAGE_TESTS "Build experimental NGS storage fixtures" OFF)
if(VITA3K_NGS_STORAGE_TESTS AND NOT ANDROID)
    add_executable(ngs-storage-tests tests/rack_storage_tests.cpp)
    target_link_libraries(ngs-storage-tests PRIVATE ngs mem kernel cpu googletest util)
    add_test(NAME ngs-storage COMMAND ngs-storage-tests)
    # EmuEnv/app libraries refer to the application's load/run entry points.
    # Link their production definitions; the game-free fixture never calls them.
    add_executable(ngs-api-tests tests/rack_api_tests.cpp ../interface.cpp)
    target_link_libraries(ngs-api-tests PRIVATE modules emuenv ngs mem kernel cpu googletest gui-qt gdbstub)
    add_test(NAME ngs-api COMMAND ngs-api-tests)
    set_tests_properties(ngs-api PROPERTIES TIMEOUT 30)
endif()
