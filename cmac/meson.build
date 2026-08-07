project('maclite', 'c', version: '0.3')
cc = meson.get_compiler('c')
#
# compiler check
if not (cc.get_id() in ['gcc', 'clang'])
  error('maclite only supports GCC and Clang-family compilers.')
endif

if cc.has_argument('-std=c11')
  if cc.has_argument('-std=c23')
    c_std_flag = '-std=c23'
    have_c23 = true
  else
    c_std_flag = '-std=c11'
  endif
else
  error('Need at least C11 support.')
endif

add_global_arguments(c_std_flag, language: 'c')

#
# simd check

has_sse42 = cc.compiles('''
#include <nmmintrin.h>
__attribute__((target("sse4.2"))) int test_sse42(void) {
    __m128i a = _mm_set1_epi64x(1);
    __m128i b = _mm_set1_epi64x(2);
    __m128i c = _mm_cmpgt_epi64(a, b);
    return _mm_cvtsi128_si32(c);
}
int main(void) {
    return test_sse42();
}
''', name: 'SSE4.2 support')

has_avx2 = cc.compiles('''
#include <immintrin.h>
__attribute__((target("avx2"))) int test_avx2(void) {
    __m256i a = _mm256_set1_epi32(1);
    __m256i b = _mm256_set1_epi32(2);
    __m256i c = _mm256_add_epi32(a, b);
    return _mm256_extract_epi32(c, 0);
}
int main(void) {
    return test_avx2();
}
''', name: 'AVX2 support')

has_avx512 = cc.compiles('''
#include <immintrin.h>
__attribute__((target("avx512f,avx512vbmi2"))) int test_avx512_vbmi2(void) {
    __m512i a = _mm512_set1_epi16(1);
    __m512i b = _mm512_set1_epi16(2);
    __m512i c = _mm512_shrdi_epi16(a, b, 4);
    return _mm512_cvtsi512_si32(c);
}
int main(void) {
    return test_avx512_vbmi2();
}
''', name: 'AVX512-VBMI2 support')

summary({
  'SSE4.2': has_sse42,
  'AVX2': has_avx2,
  'AVX512-VBMI2': has_avx512,
}, section: 'CPU features')


deps = [dependency('threads')]

if host_machine.system() == 'windows'
    add_project_arguments('-DMAC_OS_WINDOW', language: 'c')
endif

if have_c23
    add_project_arguments('-DMAC_HAVE_C23', language: 'c')
endif

if has_sse42
    add_project_arguments('-DMAC_HAVE_SSE42', language: 'c')
endif

if has_avx2
    add_project_arguments('-DMAC_HAVE_AVX2', language: 'c')
endif

if has_avx512
  add_project_arguments('-DMAC_HAVE_AVX512', language: 'c')
endif

# Route the container library's allocator through the project-wide
# def_alloc, so that all container allocations go through the same
# allocator the rest of the project uses.
add_project_arguments('-DCTER_MALLOC(sz)=def_alloc.malloc((size_t)(sz))', language: 'c')
add_project_arguments('-DCTER_REALLOC(p,sz)=def_alloc.realloc((p),(size_t)(sz))', language: 'c')
add_project_arguments('-DCTER_FREE(p)=def_alloc.free((p))', language: 'c')

buildtype = get_option('buildtype')
if buildtype == 'debugoptimized' or buildtype == 'debug'
    add_project_arguments('-DMAC_DEBUG', '-DCTER_DEBUG', language: 'c')
    extra_srcs = [
        'libs/adpcm-lib.c',
        'libs/adpcm-dns.c',
        'libs/cter.c',
        'libs/sc_map.c'
    ]
else
    extra_srcs = [
        'libs/adpcm-lib.c',
        'libs/adpcm-dns.c',
        'libs/cter.c',
    ]
endif

lib_srcs = [
    'srcs/codec.c',
    'srcs/encode.c',
    'srcs/decode.c',
    'srcs/misc.c',
]

maclite_lib = static_library(
    'maclite',
    [lib_srcs, extra_srcs],
    include_directories : ['srcs', 'libs', '.'],
    dependencies : deps,
    gnu_symbol_visibility : 'default',
)

maclite_dep = declare_dependency(
    link_with : maclite_lib,
    include_directories : ['srcs', 'libs', '.'],
    dependencies : deps,
)

subdir('tools')
