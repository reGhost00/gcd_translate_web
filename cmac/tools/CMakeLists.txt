find_package(PkgConfig REQUIRED)
pkg_check_modules(DEPS REQUIRED mimalloc libuv opusfile vorbisfile wavpack)

if (MAC_BUILD_WITH_TESTS)
    pkg_check_modules(AVFORMAT REQUIRED libavformat libavcodec libavutil libswresample)
    add_executable(encode_random encode.random.c "./comm/misc.c")
    target_compile_definitions(encode_random PRIVATE ${ARGS})
    target_include_directories(encode_random PRIVATE ${AVFORMAT_INCLUDE_DIRS} ${DEPS_INCLUDE_DIRS} ${COMM_INCLUDES} "${CMAKE_CURRENT_SOURCE_DIR}/comm")
    target_link_libraries(encode_random ${AVFORMAT_LIBRARIES} ${DEPS_LIBRARIES} cmac)

    add_executable(decode_random decode.random.c "./comm/misc.c")
    target_compile_definitions(decode_random PRIVATE ${ARGS})
    target_include_directories(decode_random PRIVATE ${AVFORMAT_INCLUDE_DIRS} ${DEPS_INCLUDE_DIRS} ${COMM_INCLUDES} "${CMAKE_CURRENT_SOURCE_DIR}/comm")
    target_link_libraries(decode_random ${AVFORMAT_LIBRARIES} ${DEPS_LIBRARIES} cmac)

    add_executable(convert.cli convert.cli.c "./comm/tinyfiledialogs.c")
    target_compile_definitions(convert.cli PRIVATE ${ARGS})
    target_include_directories(convert.cli PRIVATE ${COMM_INCLUDES} "${CMAKE_CURRENT_SOURCE_DIR}/comm")
    target_link_libraries(convert.cli cmac)
endif()

if (MAC_BUILD_WITH_PLAYER)
    file(GLOB SRCS_COMM_TOOL "./comm/*.c")
    add_executable(player player.c ${SRCS_COMM_TOOL} ${SRCS_COMM} ${LIB_SRCS})
    target_compile_definitions(player PRIVATE ${ARGS})
    target_include_directories(player PRIVATE ${DEPS_INCLUDE_DIRS} ${COMM_INCLUDES} "${CMAKE_CURRENT_SOURCE_DIR}/comm")
    target_link_libraries(player ${DEPS_LIBRARIES} cmac)
endif()



