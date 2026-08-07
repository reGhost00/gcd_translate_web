file(GLOB SRCS_LIBS "./srcs/*.c" "./comm/*.c")
add_library(cmac ${SRCS_LIBS} ${SRCS_COMM})
target_compile_definitions(cmac PRIVATE ${ARGS} MAC_TEST_APE)
target_include_directories(cmac PRIVATE ${COMM_INCLUDES} "${CMAKE_CURRENT_SOURCE_DIR}/comm")