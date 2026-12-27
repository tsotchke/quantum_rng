#include "simd_ops.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

// Platform detection
#ifdef __x86_64__
    #include <cpuid.h>
    #if defined(__GNUC__) || defined(__clang__)
        #include <immintrin.h>
        #define SIMD_X86_RUNTIME_AVX2 1
    #else
        #define SIMD_X86_RUNTIME_AVX2 0
        #ifdef __SSE2__
            #include <emmintrin.h>  // SSE2
        #endif
        #ifdef __SSE3__
            #include <pmmintrin.h>  // SSE3: _mm_hadd_pd, _mm_addsub_pd
        #endif
        #ifdef __AVX2__
            #include <immintrin.h>  // AVX2
        #endif
    #endif
#else
    #define SIMD_X86_RUNTIME_AVX2 0
#endif

#if defined(__ARM_NEON) || defined(__ARM_NEON__) || defined(__aarch64__)
    #include <arm_neon.h>
    #define NEON_AVAILABLE 1
#else
    #define NEON_AVAILABLE 0
#endif

/**
 * @file simd_ops.c
 * @brief SIMD-optimized operations for quantum RNG
 *
 * Provides vectorized implementations (runtime-dispatched AVX2+FMA on x86_64,
 * SSE2/SSE3, and ARM NEON) with automatic fallback to scalar code.
 */

#if defined(__GNUC__) || defined(__clang__)
static inline __attribute__((unused)) complex_t simd_make_complex(double re, double im) {
#else
static inline complex_t simd_make_complex(double re, double im) {
#endif
#if defined(CMPLX)
    return CMPLX(re, im);
#elif defined(__GNUC__) || defined(__clang__)
    return __builtin_complex(re, im);
#else
    return re + im * I;
#endif
}

// ============================================================================
// CPU FEATURE DETECTION
// ============================================================================

simd_capabilities_t simd_detect_capabilities(void) {
    simd_capabilities_t caps = {0};

#ifdef __x86_64__
    unsigned int eax, ebx, ecx, edx;

    // Basic features (CPUID function 1)
    if (__get_cpuid(1, &eax, &ebx, &ecx, &edx)) {
        caps.has_sse2 = (edx & (1u << 26)) != 0;
        caps.has_sse3 = (ecx & (1u << 0)) != 0;
        caps.has_ssse3 = (ecx & (1u << 9)) != 0;
        caps.has_sse4_1 = (ecx & (1u << 19)) != 0;
        caps.has_avx = (ecx & (1u << 28)) != 0;
        caps.has_fma = (ecx & (1u << 12)) != 0;
    }

    // Extended features (CPUID function 7)
    if (__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx)) {
        caps.has_avx2 = (ebx & (1u << 5)) != 0;
    }
#elif defined(__aarch64__)
    // ARM NEON is mandatory on AArch64
    caps.has_sse2 = 1;  // Map to NEON capability
#endif

    return caps;
}

const char* simd_capabilities_string(const simd_capabilities_t *caps) {
    if (!caps) return "Unknown";

    static char buffer[256];
    buffer[0] = '\0';

#ifdef __x86_64__
    if (caps->has_avx2) strcat(buffer, "AVX2 ");
    if (caps->has_avx) strcat(buffer, "AVX ");
    if (caps->has_fma) strcat(buffer, "FMA ");
    if (caps->has_sse4_1) strcat(buffer, "SSE4.1 ");
    if (caps->has_ssse3) strcat(buffer, "SSSE3 ");
    if (caps->has_sse3) strcat(buffer, "SSE3 ");
    if (caps->has_sse2) strcat(buffer, "SSE2 ");
#elif defined(__aarch64__)
    if (caps->has_sse2) strcat(buffer, "ARM_NEON ");  // sse2 flag used for NEON
#endif

    if (buffer[0] == '\0') {
        return "Scalar only";
    }

    return buffer;
}

#if SIMD_X86_RUNTIME_AVX2
static inline int simd_has_avx2_fma(void) {
#if defined(__AVX2__) && defined(__FMA__)
    return 1;
#else
    static int cached = -1;
    int val = __atomic_load_n(&cached, __ATOMIC_RELAXED);
    if (__builtin_expect(val >= 0, 1)) {
        return val;
    }
    int supported = (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma")) ? 1 : 0;
    __atomic_store_n(&cached, supported, __ATOMIC_RELAXED);
    return supported;
#endif
}

// ============================================================================
// RUNTIME-DISPATCHED AVX2+FMA KERNELS (x86_64)
// ============================================================================

static __attribute__((target("avx2,fma"))) double simd_sum_squared_magnitudes_avx2(
    const complex_t *amplitudes,
    size_t n
) {
    __m256d acc0 = _mm256_setzero_pd();
    __m256d acc1 = _mm256_setzero_pd();
    const double *ptr = (const double *)amplitudes;
    size_t i = 0;

    for (; i + 3 < n; i += 4) {
        __m256d v0 = _mm256_loadu_pd(ptr + 2 * i);
        __m256d v1 = _mm256_loadu_pd(ptr + 2 * i + 4);
        acc0 = _mm256_fmadd_pd(v0, v0, acc0);
        acc1 = _mm256_fmadd_pd(v1, v1, acc1);
    }

    for (; i + 1 < n; i += 2) {
        __m256d v = _mm256_loadu_pd(ptr + 2 * i);
        acc0 = _mm256_fmadd_pd(v, v, acc0);
    }

    __m256d sum_vec = _mm256_add_pd(acc0, acc1);
    __m128d sum_lo = _mm256_castpd256_pd128(sum_vec);
    __m128d sum_hi = _mm256_extractf128_pd(sum_vec, 1);
    __m128d sum128 = _mm_add_pd(sum_lo, sum_hi);
    double sum = _mm_cvtsd_f64(_mm_add_sd(sum128, _mm_unpackhi_pd(sum128, sum128)));

    if (i < n) {
        double re = ptr[2 * i];
        double im = ptr[2 * i + 1];
        sum += re * re + im * im;
    }

    return sum;
}

static __attribute__((target("avx2,fma"))) void simd_normalize_amplitudes_avx2(
    complex_t *amplitudes,
    size_t n,
    double inv_norm
) {
    __m256d inv_vec = _mm256_set1_pd(inv_norm);
    double *ptr = (double *)amplitudes;
    size_t i = 0;

    for (; i + 3 < n; i += 4) {
        __m256d v0 = _mm256_loadu_pd(ptr + 2 * i);
        __m256d v1 = _mm256_loadu_pd(ptr + 2 * i + 4);
        _mm256_storeu_pd(ptr + 2 * i, _mm256_mul_pd(v0, inv_vec));
        _mm256_storeu_pd(ptr + 2 * i + 4, _mm256_mul_pd(v1, inv_vec));
    }

    for (; i + 1 < n; i += 2) {
        __m256d v = _mm256_loadu_pd(ptr + 2 * i);
        _mm256_storeu_pd(ptr + 2 * i, _mm256_mul_pd(v, inv_vec));
    }

    if (i < n) {
        ptr[2 * i] *= inv_norm;
        ptr[2 * i + 1] *= inv_norm;
    }
}

static __attribute__((target("avx2,fma"))) void simd_compute_probabilities_avx2(
    const complex_t *amplitudes,
    double *probabilities,
    size_t n
) {
    const double *ptr = (const double *)amplitudes;
    size_t i = 0;

    // 4 complex numbers (8 doubles) -> 4 contiguous probabilities via unpack + FMA + permute4x64
    for (; i + 3 < n; i += 4) {
        __m256d v0 = _mm256_loadu_pd(ptr + 2 * i);      // [r0, i0, r1, i1]
        __m256d v1 = _mm256_loadu_pd(ptr + 2 * i + 4);  // [r2, i2, r3, i3]
        __m256d re = _mm256_unpacklo_pd(v0, v1);        // [r0, r2, r1, r3]
        __m256d im = _mm256_unpackhi_pd(v0, v1);        // [i0, i2, i1, i3]
        __m256d p_perm = _mm256_fmadd_pd(im, im, _mm256_mul_pd(re, re)); // [p0, p2, p1, p3]
        __m256d probs = _mm256_permute4x64_pd(p_perm, 0xD8);             // [p0, p1, p2, p3]
        _mm256_storeu_pd(&probabilities[i], probs);
    }

    for (; i + 1 < n; i += 2) {
        __m128d v0 = _mm_loadu_pd(ptr + 2 * i);         // [r0, i0]
        __m128d v1 = _mm_loadu_pd(ptr + 2 * i + 2);     // [r1, i1]
        __m128d re = _mm_unpacklo_pd(v0, v1);           // [r0, r1]
        __m128d im = _mm_unpackhi_pd(v0, v1);           // [i0, i1]
        __m128d probs = _mm_fmadd_pd(im, im, _mm_mul_pd(re, re));
        _mm_storeu_pd(&probabilities[i], probs);
    }

    if (i < n) {
        double re = ptr[2 * i];
        double im = ptr[2 * i + 1];
        probabilities[i] = re * re + im * im;
    }
}

static __attribute__((target("avx2,fma"))) void simd_xor_bytes_avx2(
    uint8_t *dest,
    const uint8_t *src,
    size_t n
) {
    size_t i = 0;
    for (; i + 31 < n; i += 32) {
        __m256i d = _mm256_loadu_si256((const __m256i *)(dest + i));
        __m256i s = _mm256_loadu_si256((const __m256i *)(src + i));
        _mm256_storeu_si256((__m256i *)(dest + i), _mm256_xor_si256(d, s));
    }
    for (; i + 15 < n; i += 16) {
        __m128i d = _mm_loadu_si128((const __m128i *)(dest + i));
        __m128i s = _mm_loadu_si128((const __m128i *)(src + i));
        _mm_storeu_si128((__m128i *)(dest + i), _mm_xor_si128(d, s));
    }
    for (; i < n; i++) {
        dest[i] ^= src[i];
    }
}

static __attribute__((target("avx2,fma"))) void simd_mix_entropy_rotate_avx2(
    uint8_t *output,
    size_t size
) {
    size_t i = 0;
    for (; i + 31 < size; i += 32) {
        __m256i data = _mm256_loadu_si256((const __m256i *)(output + i));
        __m256i rotated = _mm256_or_si256(
            _mm256_slli_epi32(data, 3),
            _mm256_srli_epi32(data, 29)
        );
        _mm256_storeu_si256((__m256i *)(output + i), _mm256_xor_si256(data, rotated));
    }
    // Preserve identical 16-byte 32-bit-lane boundary behavior as SSE2 path
    for (; i + 15 < size; i += 16) {
        __m128i data = _mm_loadu_si128((const __m128i *)(output + i));
        __m128i rotated = _mm_or_si128(
            _mm_slli_epi32(data, 3),
            _mm_srli_epi32(data, 29)
        );
        _mm_storeu_si128((__m128i *)(output + i), _mm_xor_si128(data, rotated));
    }
    for (; i < size; i++) {
        output[i] ^= (uint8_t)((output[i] << 3) | (output[i] >> 5));
    }
}

static __attribute__((target("avx2,fma"))) void simd_complex_swap_avx2(
    complex_t *amp0,
    complex_t *amp1,
    size_t n
) {
    double *p0 = (double *)amp0;
    double *p1 = (double *)amp1;
    size_t i = 0;

    for (; i + 3 < n; i += 4) {
        __m256d a0 = _mm256_loadu_pd(p0 + 2 * i);
        __m256d a1 = _mm256_loadu_pd(p0 + 2 * i + 4);
        __m256d b0 = _mm256_loadu_pd(p1 + 2 * i);
        __m256d b1 = _mm256_loadu_pd(p1 + 2 * i + 4);
        _mm256_storeu_pd(p0 + 2 * i, b0);
        _mm256_storeu_pd(p0 + 2 * i + 4, b1);
        _mm256_storeu_pd(p1 + 2 * i, a0);
        _mm256_storeu_pd(p1 + 2 * i + 4, a1);
    }

    for (; i + 1 < n; i += 2) {
        __m256d a = _mm256_loadu_pd(p0 + 2 * i);
        __m256d b = _mm256_loadu_pd(p1 + 2 * i);
        _mm256_storeu_pd(p0 + 2 * i, b);
        _mm256_storeu_pd(p1 + 2 * i, a);
    }

    if (i < n) {
        __m128d a = _mm_loadu_pd(p0 + 2 * i);
        __m128d b = _mm_loadu_pd(p1 + 2 * i);
        _mm_storeu_pd(p0 + 2 * i, b);
        _mm_storeu_pd(p1 + 2 * i, a);
    }
}

static __attribute__((target("avx2,fma"))) void simd_multiply_by_i_avx2(
    complex_t *amplitudes,
    size_t n,
    int negate
) {
    // (a + bi) * (+i) = -b + ai -> swap 64-bit halves, flip sign bit on even lanes (0, 2)
    // (a + bi) * (-i) =  b - ai -> swap 64-bit halves, flip sign bit on odd  lanes (1, 3)
    // Operate in the integer domain so -ffast-math / -fno-signed-zeros cannot fold -0.0.
    const long long sign_bit = (long long)0x8000000000000000ULL;
    const __m256i sign_mask = negate
        ? _mm256_set_epi64x(sign_bit, 0, sign_bit, 0)
        : _mm256_set_epi64x(0, sign_bit, 0, sign_bit);
    char *ptr = (char *)amplitudes;
    size_t i = 0;

    for (; i + 3 < n; i += 4) {
        __m256i v0 = _mm256_loadu_si256((const __m256i *)(ptr + 16 * i));
        __m256i v1 = _mm256_loadu_si256((const __m256i *)(ptr + 16 * i + 32));
        __m256i s0 = _mm256_shuffle_epi32(v0, 0x4E);
        __m256i s1 = _mm256_shuffle_epi32(v1, 0x4E);
        _mm256_storeu_si256((__m256i *)(ptr + 16 * i), _mm256_xor_si256(s0, sign_mask));
        _mm256_storeu_si256((__m256i *)(ptr + 16 * i + 32), _mm256_xor_si256(s1, sign_mask));
    }

    for (; i + 1 < n; i += 2) {
        __m256i v = _mm256_loadu_si256((const __m256i *)(ptr + 16 * i));
        __m256i s = _mm256_shuffle_epi32(v, 0x4E);
        _mm256_storeu_si256((__m256i *)(ptr + 16 * i), _mm256_xor_si256(s, sign_mask));
    }

    if (i < n) {
        __m128i v = _mm_loadu_si128((const __m128i *)(ptr + 16 * i));
        __m128i s = _mm_shuffle_epi32(v, 0x4E);
        _mm_storeu_si128((__m128i *)(ptr + 16 * i), _mm_xor_si128(s, _mm256_castsi256_si128(sign_mask)));
    }
}

static __attribute__((target("avx2,fma"))) void simd_negate_avx2(
    complex_t *amplitudes,
    size_t n
) {
    const __m256i sign_mask = _mm256_set1_epi64x((long long)0x8000000000000000ULL);
    char *ptr = (char *)amplitudes;
    size_t i = 0;

    for (; i + 3 < n; i += 4) {
        __m256i v0 = _mm256_loadu_si256((const __m256i *)(ptr + 16 * i));
        __m256i v1 = _mm256_loadu_si256((const __m256i *)(ptr + 16 * i + 32));
        _mm256_storeu_si256((__m256i *)(ptr + 16 * i), _mm256_xor_si256(v0, sign_mask));
        _mm256_storeu_si256((__m256i *)(ptr + 16 * i + 32), _mm256_xor_si256(v1, sign_mask));
    }

    for (; i + 1 < n; i += 2) {
        __m256i v = _mm256_loadu_si256((const __m256i *)(ptr + 16 * i));
        _mm256_storeu_si256((__m256i *)(ptr + 16 * i), _mm256_xor_si256(v, sign_mask));
    }

    if (i < n) {
        __m128i v = _mm_loadu_si128((const __m128i *)(ptr + 16 * i));
        _mm_storeu_si128((__m128i *)(ptr + 16 * i), _mm_xor_si128(v, _mm256_castsi256_si128(sign_mask)));
    }
}

static __attribute__((target("avx2,fma"))) void simd_apply_phase_avx2(
    complex_t *amplitudes,
    double phase_re,
    double phase_im,
    size_t n
) {
    // (a + bi) * (c + di) = (a*c - b*d) + (b*c + a*d)i
    __m256d c_vec = _mm256_set1_pd(phase_re);
    __m256d d_vec = _mm256_set1_pd(phase_im);
    double *ptr = (double *)amplitudes;
    size_t i = 0;

    for (; i + 3 < n; i += 4) {
        __m256d v0 = _mm256_loadu_pd(ptr + 2 * i);
        __m256d v1 = _mm256_loadu_pd(ptr + 2 * i + 4);
        __m256d s0 = _mm256_permute_pd(v0, 0x5);
        __m256d s1 = _mm256_permute_pd(v1, 0x5);
        __m256d r0 = _mm256_fmaddsub_pd(v0, c_vec, _mm256_mul_pd(s0, d_vec));
        __m256d r1 = _mm256_fmaddsub_pd(v1, c_vec, _mm256_mul_pd(s1, d_vec));
        _mm256_storeu_pd(ptr + 2 * i, r0);
        _mm256_storeu_pd(ptr + 2 * i + 4, r1);
    }

    for (; i + 1 < n; i += 2) {
        __m256d v = _mm256_loadu_pd(ptr + 2 * i);
        __m256d s = _mm256_permute_pd(v, 0x5);
        __m256d r = _mm256_fmaddsub_pd(v, c_vec, _mm256_mul_pd(s, d_vec));
        _mm256_storeu_pd(ptr + 2 * i, r);
    }

    if (i < n) {
        __m128d v = _mm_loadu_pd(ptr + 2 * i);
        __m128d s = _mm_permute_pd(v, 0x1);
        __m128d r = _mm_fmaddsub_pd(
            v,
            _mm256_castpd256_pd128(c_vec),
            _mm_mul_pd(s, _mm256_castpd256_pd128(d_vec))
        );
        _mm_storeu_pd(ptr + 2 * i, r);
    }
}

static __attribute__((target("avx2,fma"))) uint64_t simd_cumulative_probability_search_avx2(
    const complex_t *amplitudes,
    size_t n,
    double random_threshold
) {
    const double *ptr = (const double *)amplitudes;
    double cumulative = 0.0;
    size_t i = 0;

    // Evaluate 4 probabilities at once without _mm256_hadd_pd or stack spill
    for (; i + 3 < n; i += 4) {
        __m256d v0 = _mm256_loadu_pd(ptr + 2 * i);      // [r0, i0, r1, i1]
        __m256d v1 = _mm256_loadu_pd(ptr + 2 * i + 4);  // [r2, i2, r3, i3]
        __m256d re = _mm256_unpacklo_pd(v0, v1);        // [r0, r2, r1, r3]
        __m256d im = _mm256_unpackhi_pd(v0, v1);        // [i0, i2, i1, i3]
        __m256d p = _mm256_fmadd_pd(im, im, _mm256_mul_pd(re, re)); // [p0, p2, p1, p3]

        __m128d lo = _mm256_castpd256_pd128(p);         // [p0, p2]
        __m128d hi = _mm256_extractf128_pd(p, 1);       // [p1, p3]
        __m128d s01_23 = _mm_add_pd(lo, hi);            // [p0+p1, p2+p3]
        double block_sum = _mm_cvtsd_f64(_mm_add_sd(s01_23, _mm_unpackhi_pd(s01_23, s01_23)));
        double next_cum = cumulative + block_sum;

        if (__builtin_expect(random_threshold < next_cum, 0)) {
            cumulative += _mm_cvtsd_f64(lo);
            if (random_threshold < cumulative) return i;
            cumulative += _mm_cvtsd_f64(hi);
            if (random_threshold < cumulative) return i + 1;
            cumulative += _mm_cvtsd_f64(_mm_unpackhi_pd(lo, lo));
            if (random_threshold < cumulative) return i + 2;
            cumulative += _mm_cvtsd_f64(_mm_unpackhi_pd(hi, hi));
            if (random_threshold < cumulative) return i + 3;
        } else {
            cumulative = next_cum;
        }
    }

    for (; i < n; i++) {
        double re = ptr[2 * i];
        double im = ptr[2 * i + 1];
        cumulative += re * re + im * im;
        if (random_threshold < cumulative) return i;
    }

    return n - 1;
}
#endif /* SIMD_X86_RUNTIME_AVX2 */

// ============================================================================
// VECTORIZED OPERATIONS
// ============================================================================

double simd_sum_squared_magnitudes(const complex_t *amplitudes, size_t n) {
    if (!amplitudes || n == 0) return 0.0;

#if SIMD_X86_RUNTIME_AVX2
    if (n >= 2 && simd_has_avx2_fma()) {
        return simd_sum_squared_magnitudes_avx2(amplitudes, n);
    }
#endif

#if defined(__SSE2__) && defined(__x86_64__) && !defined(__aarch64__)
    const double *ptr = (const double *)amplitudes;
    __m128d sum0 = _mm_setzero_pd();
    __m128d sum1 = _mm_setzero_pd();
    size_t i = 0;

    for (; i + 1 < n; i += 2) {
        __m128d d0 = _mm_loadu_pd(ptr + 2 * i);
        __m128d d1 = _mm_loadu_pd(ptr + 2 * i + 2);
        sum0 = _mm_add_pd(sum0, _mm_mul_pd(d0, d0));
        sum1 = _mm_add_pd(sum1, _mm_mul_pd(d1, d1));
    }

    if (i < n) {
        __m128d d = _mm_loadu_pd(ptr + 2 * i);
        sum0 = _mm_add_pd(sum0, _mm_mul_pd(d, d));
    }

    __m128d sum_vec = _mm_add_pd(sum0, sum1);
    return _mm_cvtsd_f64(_mm_add_sd(sum_vec, _mm_unpackhi_pd(sum_vec, sum_vec)));

#elif NEON_AVAILABLE
    const double *ptr = (const double *)amplitudes;
    float64x2_t sum0 = vdupq_n_f64(0.0);
    float64x2_t sum1 = vdupq_n_f64(0.0);
    size_t i = 0;

    for (; i + 1 < n; i += 2) {
        float64x2_t d0 = vld1q_f64(ptr + 2 * i);
        float64x2_t d1 = vld1q_f64(ptr + 2 * i + 2);
#if defined(__aarch64__)
        sum0 = vfmaq_f64(sum0, d0, d0);
        sum1 = vfmaq_f64(sum1, d1, d1);
#else
        sum0 = vaddq_f64(sum0, vmulq_f64(d0, d0));
        sum1 = vaddq_f64(sum1, vmulq_f64(d1, d1));
#endif
    }

    if (i < n) {
        float64x2_t d = vld1q_f64(ptr + 2 * i);
        sum0 = vaddq_f64(sum0, vmulq_f64(d, d));
    }

    float64x2_t sum_vec = vaddq_f64(sum0, sum1);
    return vgetq_lane_f64(sum_vec, 0) + vgetq_lane_f64(sum_vec, 1);

#else
    double sum = 0.0;
    for (size_t i = 0; i < n; i++) {
        double re = creal(amplitudes[i]);
        double im = cimag(amplitudes[i]);
        sum += re * re + im * im;
    }
    return sum;
#endif
}

void simd_normalize_amplitudes(complex_t *amplitudes, size_t n, double norm) {
    if (!amplitudes || n == 0 || norm == 0.0) return;

    const double inv_norm = 1.0 / norm;

#if SIMD_X86_RUNTIME_AVX2
    if (n >= 2 && simd_has_avx2_fma()) {
        simd_normalize_amplitudes_avx2(amplitudes, n, inv_norm);
        return;
    }
#endif

#if defined(__SSE2__) && defined(__x86_64__) && !defined(__aarch64__)
    __m128d inv_vec = _mm_set1_pd(inv_norm);
    double *ptr = (double *)amplitudes;
    size_t i = 0;

    for (; i + 1 < n; i += 2) {
        __m128d d0 = _mm_loadu_pd(ptr + 2 * i);
        __m128d d1 = _mm_loadu_pd(ptr + 2 * i + 2);
        _mm_storeu_pd(ptr + 2 * i, _mm_mul_pd(d0, inv_vec));
        _mm_storeu_pd(ptr + 2 * i + 2, _mm_mul_pd(d1, inv_vec));
    }

    if (i < n) {
        __m128d d = _mm_loadu_pd(ptr + 2 * i);
        _mm_storeu_pd(ptr + 2 * i, _mm_mul_pd(d, inv_vec));
    }

#elif NEON_AVAILABLE
    float64x2_t inv_vec = vdupq_n_f64(inv_norm);
    double *ptr = (double *)amplitudes;

    for (size_t i = 0; i < n; i++) {
        float64x2_t data = vld1q_f64(ptr + 2 * i);
        vst1q_f64(ptr + 2 * i, vmulq_f64(data, inv_vec));
    }

#else
    for (size_t i = 0; i < n; i++) {
        amplitudes[i] = simd_make_complex(creal(amplitudes[i]) * inv_norm,
                                          cimag(amplitudes[i]) * inv_norm);
    }
#endif
}

void simd_matrix2x2_vec_multiply(
    const complex_t matrix[4],
    const complex_t input[2],
    complex_t output[2]
) {
    if (!matrix || !input || !output) return;

#if defined(__SSE3__) && defined(__x86_64__) && !defined(__aarch64__)
    // Load matrix elements
    __m128d m00 = _mm_loadu_pd((const double *)&matrix[0]);  // a + bi
    __m128d m01 = _mm_loadu_pd((const double *)&matrix[1]);  // c + di
    __m128d m10 = _mm_loadu_pd((const double *)&matrix[2]);  // e + fi
    __m128d m11 = _mm_loadu_pd((const double *)&matrix[3]);  // g + hi

    // Load input
    __m128d v0 = _mm_loadu_pd((const double *)&input[0]);
    __m128d v1 = _mm_loadu_pd((const double *)&input[1]);

    // Complex multiplication: (a+bi)(c+di) = (ac-bd) + (ad+bc)i
    // out[0] = m00*v0 + m01*v1
    __m128d v0_flip = _mm_shuffle_pd(v0, v0, 1);
    __m128d v1_flip = _mm_shuffle_pd(v1, v1, 1);

    __m128d m00_real = _mm_shuffle_pd(m00, m00, 0);
    __m128d m00_imag = _mm_shuffle_pd(m00, m00, 3);
    __m128d result0 = _mm_addsub_pd(_mm_mul_pd(m00_real, v0), _mm_mul_pd(m00_imag, v0_flip));

    __m128d m01_real = _mm_shuffle_pd(m01, m01, 0);
    __m128d m01_imag = _mm_shuffle_pd(m01, m01, 3);
    result0 = _mm_add_pd(result0, _mm_addsub_pd(_mm_mul_pd(m01_real, v1), _mm_mul_pd(m01_imag, v1_flip)));
    _mm_storeu_pd((double *)&output[0], result0);

    // out[1] = m10*v0 + m11*v1
    __m128d m10_real = _mm_shuffle_pd(m10, m10, 0);
    __m128d m10_imag = _mm_shuffle_pd(m10, m10, 3);
    __m128d result1 = _mm_addsub_pd(_mm_mul_pd(m10_real, v0), _mm_mul_pd(m10_imag, v0_flip));

    __m128d m11_real = _mm_shuffle_pd(m11, m11, 0);
    __m128d m11_imag = _mm_shuffle_pd(m11, m11, 3);
    result1 = _mm_add_pd(result1, _mm_addsub_pd(_mm_mul_pd(m11_real, v1), _mm_mul_pd(m11_imag, v1_flip)));
    _mm_storeu_pd((double *)&output[1], result1);

#else
    output[0] = matrix[0] * input[0] + matrix[1] * input[1];
    output[1] = matrix[2] * input[0] + matrix[3] * input[1];
#endif
}

complex_t simd_complex_multiply(complex_t z1, complex_t z2) {
#if defined(__SSE3__) && defined(__x86_64__) && !defined(__aarch64__)
    __m128d a = _mm_loadu_pd((const double *)&z1);
    __m128d b = _mm_loadu_pd((const double *)&z2);

    // (a+bi)(c+di) = (ac-bd) + (ad+bc)i
    __m128d b_flip = _mm_shuffle_pd(b, b, 1);
    __m128d a_real = _mm_shuffle_pd(a, a, 0);
    __m128d a_imag = _mm_shuffle_pd(a, a, 3);

    __m128d result = _mm_addsub_pd(_mm_mul_pd(a_real, b), _mm_mul_pd(a_imag, b_flip));

    complex_t output;
    _mm_storeu_pd((double *)&output, result);
    return output;

#else
    double a = creal(z1), b = cimag(z1);
    double c = creal(z2), d = cimag(z2);
    return simd_make_complex(a * c - b * d, a * d + b * c);
#endif
}

void simd_compute_probabilities(
    const complex_t *amplitudes,
    double *probabilities,
    size_t n
) {
    if (!amplitudes || !probabilities || n == 0) return;

#if SIMD_X86_RUNTIME_AVX2
    if (n >= 2 && simd_has_avx2_fma()) {
        simd_compute_probabilities_avx2(amplitudes, probabilities, n);
        return;
    }
#endif

#if defined(__SSE2__) && defined(__x86_64__) && !defined(__aarch64__)
    const double *ptr = (const double *)amplitudes;
    size_t i = 0;

    for (; i + 1 < n; i += 2) {
        __m128d v0 = _mm_loadu_pd(ptr + 2 * i);
        __m128d v1 = _mm_loadu_pd(ptr + 2 * i + 2);
        __m128d re = _mm_unpacklo_pd(v0, v1);
        __m128d im = _mm_unpackhi_pd(v0, v1);
        __m128d probs = _mm_add_pd(_mm_mul_pd(re, re), _mm_mul_pd(im, im));
        _mm_storeu_pd(&probabilities[i], probs);
    }

    if (i < n) {
        double re = ptr[2 * i];
        double im = ptr[2 * i + 1];
        probabilities[i] = re * re + im * im;
    }

#elif NEON_AVAILABLE && defined(__aarch64__)
    const double *ptr = (const double *)amplitudes;
    size_t i = 0;

    for (; i + 1 < n; i += 2) {
        float64x2_t v0 = vld1q_f64(ptr + 2 * i);
        float64x2_t v1 = vld1q_f64(ptr + 2 * i + 2);
        float64x2_t re = vuzp1q_f64(v0, v1);
        float64x2_t im = vuzp2q_f64(v0, v1);
        float64x2_t probs = vfmaq_f64(vmulq_f64(re, re), im, im);
        vst1q_f64(&probabilities[i], probs);
    }

    if (i < n) {
        double re = ptr[2 * i];
        double im = ptr[2 * i + 1];
        probabilities[i] = re * re + im * im;
    }

#else
    for (size_t i = 0; i < n; i++) {
        double re = creal(amplitudes[i]);
        double im = cimag(amplitudes[i]);
        probabilities[i] = re * re + im * im;
    }
#endif
}

// ============================================================================
// ENTROPY MIXING OPERATIONS
// ============================================================================

void simd_xor_bytes(uint8_t *dest, const uint8_t *src, size_t n) {
    if (!dest || !src || n == 0) return;

#if SIMD_X86_RUNTIME_AVX2
    if (n >= 32 && simd_has_avx2_fma()) {
        simd_xor_bytes_avx2(dest, src, n);
        return;
    }
#endif

#if defined(__SSE2__) && defined(__x86_64__) && !defined(__aarch64__)
    size_t i = 0;
    for (; i + 15 < n; i += 16) {
        __m128i d = _mm_loadu_si128((const __m128i *)(dest + i));
        __m128i s = _mm_loadu_si128((const __m128i *)(src + i));
        _mm_storeu_si128((__m128i *)(dest + i), _mm_xor_si128(d, s));
    }

    for (; i < n; i++) {
        dest[i] ^= src[i];
    }

#else
    for (size_t i = 0; i < n; i++) {
        dest[i] ^= src[i];
    }
#endif
}

void simd_mix_entropy(
    const uint8_t *state,
    const uint8_t *entropy,
    uint8_t *output,
    size_t size
) {
    if (!state || !entropy || !output || size == 0) return;

    // Copy state to output, then XOR with entropy
    memcpy(output, state, size);
    simd_xor_bytes(output, entropy, size);

#if SIMD_X86_RUNTIME_AVX2
    if (size >= 32 && simd_has_avx2_fma()) {
        simd_mix_entropy_rotate_avx2(output, size);
        return;
    }
#endif

#if defined(__SSE2__) && defined(__x86_64__) && !defined(__aarch64__)
    size_t i = 0;
    for (; i + 15 < size; i += 16) {
        __m128i data = _mm_loadu_si128((const __m128i *)(output + i));
        __m128i rotated = _mm_or_si128(
            _mm_slli_epi32(data, 3),
            _mm_srli_epi32(data, 29)
        );
        _mm_storeu_si128((__m128i *)(output + i), _mm_xor_si128(data, rotated));
    }

    for (; i < size; i++) {
        output[i] ^= (uint8_t)((output[i] << 3) | (output[i] >> 5));
    }

#else
    for (size_t i = 0; i < size; i++) {
        output[i] ^= (uint8_t)((output[i] << 3) | (output[i] >> 5));
    }
#endif
}

// ============================================================================
// QUANTUM GATE PRIMITIVES (SIMD-OPTIMIZED)
// ============================================================================

void simd_complex_swap(complex_t *amp0, complex_t *amp1, size_t n) {
    if (!amp0 || !amp1 || n == 0) return;

#if SIMD_X86_RUNTIME_AVX2
    if (n >= 2 && simd_has_avx2_fma()) {
        simd_complex_swap_avx2(amp0, amp1, n);
        return;
    }
#endif

#if NEON_AVAILABLE
    double *p0 = (double *)amp0;
    double *p1 = (double *)amp1;
    for (size_t i = 0; i < n; i++) {
        float64x2_t a = vld1q_f64(p0 + 2 * i);
        float64x2_t b = vld1q_f64(p1 + 2 * i);
        vst1q_f64(p0 + 2 * i, b);
        vst1q_f64(p1 + 2 * i, a);
    }

#elif defined(__SSE2__) && defined(__x86_64__)
    double *p0 = (double *)amp0;
    double *p1 = (double *)amp1;
    for (size_t i = 0; i < n; i++) {
        __m128d a = _mm_loadu_pd(p0 + 2 * i);
        __m128d b = _mm_loadu_pd(p1 + 2 * i);
        _mm_storeu_pd(p0 + 2 * i, b);
        _mm_storeu_pd(p1 + 2 * i, a);
    }

#else
    for (size_t i = 0; i < n; i++) {
        complex_t temp = amp0[i];
        amp0[i] = amp1[i];
        amp1[i] = temp;
    }
#endif
}

void simd_multiply_by_i(complex_t *amplitudes, size_t n, int negate) {
    if (!amplitudes || n == 0) return;

#if SIMD_X86_RUNTIME_AVX2
    if (n >= 2 && simd_has_avx2_fma()) {
        simd_multiply_by_i_avx2(amplitudes, n, negate);
        return;
    }
#endif

#if NEON_AVAILABLE
    // (a + bi) * (+i) = -b + ai; (a + bi) * (-i) = b - ai
    float64x2_t neg_mask = negate ? (float64x2_t){1.0, -1.0} : (float64x2_t){-1.0, 1.0};
    double *ptr = (double *)amplitudes;

    for (size_t i = 0; i < n; i++) {
        float64x2_t data = vld1q_f64(ptr + 2 * i);
        float64x2_t swapped = vextq_f64(data, data, 1);
        vst1q_f64(ptr + 2 * i, vmulq_f64(swapped, neg_mask));
    }

#elif defined(__SSE2__) && defined(__x86_64__)
    const long long sign_bit = (long long)0x8000000000000000ULL;
    const __m128i sign_mask = negate
        ? _mm_set_epi64x(sign_bit, 0)
        : _mm_set_epi64x(0, sign_bit);
    char *ptr = (char *)amplitudes;

    for (size_t i = 0; i < n; i++) {
        __m128i data = _mm_loadu_si128((const __m128i *)(ptr + 16 * i));
        __m128i swapped = _mm_shuffle_epi32(data, 0x4E);
        _mm_storeu_si128((__m128i *)(ptr + 16 * i), _mm_xor_si128(swapped, sign_mask));
    }

#else
    if (negate) {
        for (size_t i = 0; i < n; i++) {
            double re = creal(amplitudes[i]);
            double im = cimag(amplitudes[i]);
            amplitudes[i] = simd_make_complex(im, -re);
        }
    } else {
        for (size_t i = 0; i < n; i++) {
            double re = creal(amplitudes[i]);
            double im = cimag(amplitudes[i]);
            amplitudes[i] = simd_make_complex(-im, re);
        }
    }
#endif
}

void simd_negate(complex_t *amplitudes, size_t n) {
    if (!amplitudes || n == 0) return;

#if SIMD_X86_RUNTIME_AVX2
    if (n >= 2 && simd_has_avx2_fma()) {
        simd_negate_avx2(amplitudes, n);
        return;
    }
#endif

#if NEON_AVAILABLE
    double *ptr = (double *)amplitudes;
    for (size_t i = 0; i < n; i++) {
        float64x2_t data = vld1q_f64(ptr + 2 * i);
        vst1q_f64(ptr + 2 * i, vnegq_f64(data));
    }

#elif defined(__SSE2__) && defined(__x86_64__)
    const __m128i sign_mask = _mm_set1_epi64x((long long)0x8000000000000000ULL);
    char *ptr = (char *)amplitudes;

    for (size_t i = 0; i < n; i++) {
        __m128i data = _mm_loadu_si128((const __m128i *)(ptr + 16 * i));
        _mm_storeu_si128((__m128i *)(ptr + 16 * i), _mm_xor_si128(data, sign_mask));
    }

#else
    for (size_t i = 0; i < n; i++) {
        amplitudes[i] = -amplitudes[i];
    }
#endif
}

void simd_apply_phase(complex_t *amplitudes, complex_t phase, size_t n) {
    if (!amplitudes || n == 0) return;

    const double phase_re = creal(phase);
    const double phase_im = cimag(phase);

#if SIMD_X86_RUNTIME_AVX2
    if (n >= 2 && simd_has_avx2_fma()) {
        simd_apply_phase_avx2(amplitudes, phase_re, phase_im, n);
        return;
    }
#endif

#if NEON_AVAILABLE
    float64x2_t phase_real_vec = vdupq_n_f64(phase_re);
    float64x2_t phase_imag_vec = vdupq_n_f64(phase_im);
    float64x2_t neg_mask = {-1.0, 1.0};
    double *ptr = (double *)amplitudes;

    for (size_t i = 0; i < n; i++) {
        float64x2_t amp = vld1q_f64(ptr + 2 * i);
        float64x2_t prod_real = vmulq_f64(amp, phase_real_vec);
        float64x2_t amp_swap = vextq_f64(amp, amp, 1);
        float64x2_t prod_imag = vmulq_f64(vmulq_f64(amp_swap, phase_imag_vec), neg_mask);
        vst1q_f64(ptr + 2 * i, vaddq_f64(prod_real, prod_imag));
    }

#elif defined(__SSE3__) && defined(__x86_64__)
    __m128d c_vec = _mm_set1_pd(phase_re);
    __m128d d_vec = _mm_set1_pd(phase_im);
    double *ptr = (double *)amplitudes;

    for (size_t i = 0; i < n; i++) {
        __m128d v = _mm_loadu_pd(ptr + 2 * i);
        __m128d v_swap = _mm_shuffle_pd(v, v, 1);
        __m128d res = _mm_addsub_pd(_mm_mul_pd(v, c_vec), _mm_mul_pd(v_swap, d_vec));
        _mm_storeu_pd(ptr + 2 * i, res);
    }

#elif defined(__SSE2__) && defined(__x86_64__)
    __m128d c_vec = _mm_set1_pd(phase_re);
    __m128d d_vec = _mm_set_pd(phase_im, -phase_im);
    double *ptr = (double *)amplitudes;

    for (size_t i = 0; i < n; i++) {
        __m128d v = _mm_loadu_pd(ptr + 2 * i);
        __m128d v_swap = _mm_shuffle_pd(v, v, 1);
        __m128d res = _mm_add_pd(_mm_mul_pd(v, c_vec), _mm_mul_pd(v_swap, d_vec));
        _mm_storeu_pd(ptr + 2 * i, res);
    }

#else
    for (size_t i = 0; i < n; i++) {
        double a = creal(amplitudes[i]);
        double b = cimag(amplitudes[i]);
        amplitudes[i] = simd_make_complex(a * phase_re - b * phase_im,
                                          a * phase_im + b * phase_re);
    }
#endif
}

// ============================================================================
// QUANTUM MEASUREMENT OPTIMIZATIONS (CRITICAL FOR GROVER)
// ============================================================================

uint64_t simd_cumulative_probability_search(
    const complex_t *amplitudes,
    size_t n,
    double random_threshold
) {
    if (!amplitudes || n == 0) return 0;

#if SIMD_X86_RUNTIME_AVX2
    if (n >= 4 && simd_has_avx2_fma()) {
        return simd_cumulative_probability_search_avx2(amplitudes, n, random_threshold);
    }
#endif

    double cumulative = 0.0;

#if NEON_AVAILABLE
    const double *ptr = (const double *)amplitudes;
    size_t i = 0;

    for (; i + 1 < n; i += 2) {
        float64x2_t amp0 = vld1q_f64(ptr + 2 * i);
        float64x2_t amp1 = vld1q_f64(ptr + 2 * i + 2);
        float64x2_t mag0_sq = vmulq_f64(amp0, amp0);
        float64x2_t mag1_sq = vmulq_f64(amp1, amp1);

        double prob0 = vgetq_lane_f64(mag0_sq, 0) + vgetq_lane_f64(mag0_sq, 1);
        double prob1 = vgetq_lane_f64(mag1_sq, 0) + vgetq_lane_f64(mag1_sq, 1);

        double next_cum = cumulative + prob0 + prob1;
        if (random_threshold < next_cum) {
            cumulative += prob0;
            if (random_threshold < cumulative) return i;
            cumulative += prob1;
            if (random_threshold < cumulative) return i + 1;
        } else {
            cumulative = next_cum;
        }
    }

    for (; i < n; i++) {
        double re = ptr[2 * i];
        double im = ptr[2 * i + 1];
        cumulative += re * re + im * im;
        if (random_threshold < cumulative) return i;
    }

#elif defined(__SSE2__) && defined(__x86_64__)
    const double *ptr = (const double *)amplitudes;
    size_t i = 0;

    for (; i + 1 < n; i += 2) {
        __m128d v0 = _mm_loadu_pd(ptr + 2 * i);
        __m128d v1 = _mm_loadu_pd(ptr + 2 * i + 2);
        __m128d re = _mm_unpacklo_pd(v0, v1);
        __m128d im = _mm_unpackhi_pd(v0, v1);
        __m128d probs = _mm_add_pd(_mm_mul_pd(re, re), _mm_mul_pd(im, im));

        double block_sum = _mm_cvtsd_f64(_mm_add_sd(probs, _mm_unpackhi_pd(probs, probs)));
        double next_cum = cumulative + block_sum;
        if (random_threshold < next_cum) {
            cumulative += _mm_cvtsd_f64(probs);
            if (random_threshold < cumulative) return i;
            cumulative += _mm_cvtsd_f64(_mm_unpackhi_pd(probs, probs));
            if (random_threshold < cumulative) return i + 1;
        } else {
            cumulative = next_cum;
        }
    }

    for (; i < n; i++) {
        double re = ptr[2 * i];
        double im = ptr[2 * i + 1];
        cumulative += re * re + im * im;
        if (random_threshold < cumulative) return i;
    }

#else
    for (size_t i = 0; i < n; i++) {
        double re = creal(amplitudes[i]);
        double im = cimag(amplitudes[i]);
        cumulative += re * re + im * im;
        if (random_threshold < cumulative) return i;
    }
#endif

    return n - 1;
}

uint64_t simd_fast_measurement_sample(
    const complex_t *amplitudes,
    size_t n,
    double random_threshold
) {
    return simd_cumulative_probability_search(amplitudes, n, random_threshold);
}
