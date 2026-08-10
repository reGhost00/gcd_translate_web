cmake_minimum_required(VERSION 4.0)
project(cmac VERSION 0.1 LANGUAGES C)

set(CMAKE_C_STANDARD 23)
set(CMAKE_C_STANDARD_REQUIRED ON)

if (NOT MAC_FEATURE_DETECTED)
    if(NOT CMAKE_C_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
        message(FATAL_ERROR "maclite only supports GCC and Clang-family compilers.")
    endif()

    include(CheckCSourceCompiles)
    # ---------- SSE4.2 ----------
    check_c_source_compiles("
#include <nmmintrin.h>
__attribute__((target(\"sse4.2\"))) int test_sse42(void) {
    __m128i a = _mm_set1_epi64x(1);
    __m128i b = _mm_set1_epi64x(2);
    __m128i c = _mm_cmpgt_epi64(a, b);   /* SSE4.2: pcmpgtq */
    return _mm_cvtsi128_si32(c);
}
int main(void) {
    return test_sse42();
}" MAC_HAVE_SSE42_SUPPORT)

    # ---------- AVX2 ----------
    check_c_source_compiles("
#include <immintrin.h>
__attribute__((target(\"avx2\"))) int test_avx2(void) {
    __m256i a = _mm256_set1_epi32(1);
    __m256i b = _mm256_set1_epi32(2);
    __m256i c = _mm256_add_epi32(a, b);  /* AVX2: vpaddd */
    return _mm256_extract_epi32(c, 0);
}
int main(void) {
    return test_avx2();
}" MAC_HAVE_AVX2_SUPPORT)

    # ---------- AVX512-VBMI2 ----------
    # 注意：VBMI2 依赖 AVX512F 基础，target 属性需同时列出
    check_c_source_compiles("
#include <immintrin.h>
__attribute__((target(\"avx512f,avx512vbmi2\"))) int test_avx512_vbmi2(void) {
    __m512i a = _mm512_set1_epi16(1);
    __m512i b = _mm512_set1_epi16(2);
    __m512i c = _mm512_shrdi_epi16(a, b, 4);  /* VBMI2: vpshrdw */
    return _mm512_cvtsi512_si32(c);
}
int main(void) {
    return test_avx512_vbmi2();
}" MAC_HAVE_AVX512_SUPPORT)

    set(MAC_FEATURE_DETECTED ON CACHE INTERNAL "feature detection completed")
endif()

option(MAC_BUILD_WITH_TESTS "build encode/decode tests" ON)
option(MAC_BUILD_WITH_PLAYER "build player demo" ON)
option(MAC_BUILD_WITH_PLAYER_PROCESS "build player demo with process mode" ON)
option(MAC_BUILD_WITH_PLAYER_PUSH "build player demo with push mode" OFF)
option(MAC_BUILD_WITH_PLAYER_PUSH_PULL "build player demo with push-pull mode" OFF)

set(MAC_BUILD_WITH_PLAYER_PROCESS OFF)
set(MAC_BUILD_WITH_PLAYER_PUSH OFF)
set(MAC_BUILD_WITH_PLAYER_PUSH_PULL OFF)

if(WIN32)
    set(ARGS WIN32_LEAN_AND_MEAN NOMINMAX)
else()
    set(ARGS)
endif()

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    list(APPEND ARGS P_DEBUG MAC_DEBUG)
endif()

file(GLOB SRCS_COMM "comm/*.c")
set(COMM_INCLUDES "${CMAKE_SOURCE_DIR}/comm" "${CMAKE_SOURCE_DIR}/libs")
add_subdirectory(libs)

if (MAC_BUILD_WITH_TESTS OR MAC_BUILD_WITH_PLAYER)
    add_subdirectory(tools)
endif()


