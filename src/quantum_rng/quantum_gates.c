#include "quantum_gates.h"
#include "quantum_entropy.h"
#include "quantum_constants.h"
#include "simd_ops.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifdef __x86_64__
    #if defined(__GNUC__) || defined(__clang__)
        #include <immintrin.h>
        #define GATES_X86_RUNTIME_AVX2 1
    #else
        #define GATES_X86_RUNTIME_AVX2 0
    #endif
#else
    #define GATES_X86_RUNTIME_AVX2 0
#endif

// Use constants from quantum_constants.h directly (QC_PI, QC_SQRT2_INV, etc.)

// ============================================================================
// HELPER FUNCTIONS
// ============================================================================

static inline int check_qubit_valid(const quantum_state_t *state, int qubit) {
    return (qubit >= 0 && qubit < (int)state->num_qubits);
}

static inline complex_t make_complex(double re, double im) {
#if defined(CMPLX)
    return CMPLX(re, im);
#elif defined(__GNUC__) || defined(__clang__)
    return __builtin_complex(re, im);
#else
    return re + im * I;
#endif
}

static inline double amp_prob(complex_t z) {
    double re = creal(z);
    double im = cimag(z);
    return re * re + im * im;
}

#if GATES_X86_RUNTIME_AVX2
static inline int gates_has_avx2_fma(void) {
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

static __attribute__((target("avx2,fma"))) void gates_hadamard_avx2(
    complex_t *amps,
    uint64_t state_dim,
    uint64_t stride
) {
    const __m256d inv_sqrt2 = _mm256_set1_pd(QC_SQRT2_INV);
    double *base_ptr = (double *)amps;

    if (stride == 1) {
        // Pair adjacent complex amplitudes: [a0, a1] and [b0, b1]
        for (uint64_t base = 0; base + 3 < state_dim; base += 4) {
            double *p = base_ptr + 2 * base;
            __m256d v0 = _mm256_loadu_pd(p);          // [a0, a1]
            __m256d v1 = _mm256_loadu_pd(p + 4);      // [b0, b1]
            __m256d lo = _mm256_permute2f128_pd(v0, v1, 0x20); // [a0, b0]
            __m256d hi = _mm256_permute2f128_pd(v0, v1, 0x31); // [a1, b1]
            __m256d out0 = _mm256_mul_pd(_mm256_add_pd(lo, hi), inv_sqrt2);
            __m256d out1 = _mm256_mul_pd(_mm256_sub_pd(lo, hi), inv_sqrt2);
            _mm256_storeu_pd(p, _mm256_permute2f128_pd(out0, out1, 0x20));
            _mm256_storeu_pd(p + 4, _mm256_permute2f128_pd(out0, out1, 0x31));
        }
        return;
    }

    const uint64_t block_size = stride << 1;
    if (stride >= 4) {
        for (uint64_t base = 0; base < state_dim; base += block_size) {
            double *p0 = base_ptr + 2 * base;
            double *p1 = p0 + 2 * stride;
            for (uint64_t i = 0; i < stride; i += 4) {
                __m256d a0 = _mm256_loadu_pd(p0 + 2 * i);
                __m256d b0 = _mm256_loadu_pd(p1 + 2 * i);
                __m256d a1 = _mm256_loadu_pd(p0 + 2 * i + 4);
                __m256d b1 = _mm256_loadu_pd(p1 + 2 * i + 4);
                _mm256_storeu_pd(p0 + 2 * i, _mm256_mul_pd(_mm256_add_pd(a0, b0), inv_sqrt2));
                _mm256_storeu_pd(p1 + 2 * i, _mm256_mul_pd(_mm256_sub_pd(a0, b0), inv_sqrt2));
                _mm256_storeu_pd(p0 + 2 * i + 4, _mm256_mul_pd(_mm256_add_pd(a1, b1), inv_sqrt2));
                _mm256_storeu_pd(p1 + 2 * i + 4, _mm256_mul_pd(_mm256_sub_pd(a1, b1), inv_sqrt2));
            }
        }
    } else {
        // stride == 2
        for (uint64_t base = 0; base < state_dim; base += block_size) {
            double *p0 = base_ptr + 2 * base;
            double *p1 = p0 + 4;
            __m256d a = _mm256_loadu_pd(p0);
            __m256d b = _mm256_loadu_pd(p1);
            _mm256_storeu_pd(p0, _mm256_mul_pd(_mm256_add_pd(a, b), inv_sqrt2));
            _mm256_storeu_pd(p1, _mm256_mul_pd(_mm256_sub_pd(a, b), inv_sqrt2));
        }
    }
}

static __attribute__((target("avx2,fma"))) void gates_ry_block_avx2(
    complex_t *amp0,
    complex_t *amp1,
    uint64_t count,
    const __m256d vcos,
    const __m256d vsin
) {
    double *p0 = (double *)amp0;
    double *p1 = (double *)amp1;
    uint64_t i = 0;

    for (; i + 3 < count; i += 4) {
        __m256d a0 = _mm256_loadu_pd(p0 + 2 * i);
        __m256d b0 = _mm256_loadu_pd(p1 + 2 * i);
        __m256d a1 = _mm256_loadu_pd(p0 + 2 * i + 4);
        __m256d b1 = _mm256_loadu_pd(p1 + 2 * i + 4);
        __m256d o0_0 = _mm256_fnmadd_pd(vsin, b0, _mm256_mul_pd(vcos, a0));
        __m256d o1_0 = _mm256_fmadd_pd(vsin, a0, _mm256_mul_pd(vcos, b0));
        __m256d o0_1 = _mm256_fnmadd_pd(vsin, b1, _mm256_mul_pd(vcos, a1));
        __m256d o1_1 = _mm256_fmadd_pd(vsin, a1, _mm256_mul_pd(vcos, b1));
        _mm256_storeu_pd(p0 + 2 * i, o0_0);
        _mm256_storeu_pd(p1 + 2 * i, o1_0);
        _mm256_storeu_pd(p0 + 2 * i + 4, o0_1);
        _mm256_storeu_pd(p1 + 2 * i + 4, o1_1);
    }

    for (; i + 1 < count; i += 2) {
        __m256d a = _mm256_loadu_pd(p0 + 2 * i);
        __m256d b = _mm256_loadu_pd(p1 + 2 * i);
        __m256d o0 = _mm256_fnmadd_pd(vsin, b, _mm256_mul_pd(vcos, a));
        __m256d o1 = _mm256_fmadd_pd(vsin, a, _mm256_mul_pd(vcos, b));
        _mm256_storeu_pd(p0 + 2 * i, o0);
        _mm256_storeu_pd(p1 + 2 * i, o1);
    }
}

static __attribute__((target("avx2,fma"))) void gates_ry_avx2(
    complex_t *amps,
    uint64_t state_dim,
    uint64_t stride,
    double cos_half,
    double sin_half
) {
    const __m256d vcos = _mm256_set1_pd(cos_half);
    const __m256d vsin = _mm256_set1_pd(sin_half);
    double *base_ptr = (double *)amps;

    if (stride == 1) {
        for (uint64_t base = 0; base + 3 < state_dim; base += 4) {
            double *p = base_ptr + 2 * base;
            __m256d v0 = _mm256_loadu_pd(p);
            __m256d v1 = _mm256_loadu_pd(p + 4);
            __m256d lo = _mm256_permute2f128_pd(v0, v1, 0x20); // [a0, b0]
            __m256d hi = _mm256_permute2f128_pd(v0, v1, 0x31); // [a1, b1]
            __m256d out0 = _mm256_fnmadd_pd(vsin, hi, _mm256_mul_pd(vcos, lo));
            __m256d out1 = _mm256_fmadd_pd(vsin, lo, _mm256_mul_pd(vcos, hi));
            _mm256_storeu_pd(p, _mm256_permute2f128_pd(out0, out1, 0x20));
            _mm256_storeu_pd(p + 4, _mm256_permute2f128_pd(out0, out1, 0x31));
        }
        return;
    }

    const uint64_t block_size = stride << 1;
    for (uint64_t base = 0; base < state_dim; base += block_size) {
        gates_ry_block_avx2(&amps[base], &amps[base + stride], stride, vcos, vsin);
    }
}

static __attribute__((target("avx2,fma"))) void gates_cnot_avx2(
    complex_t *amps,
    uint64_t dim,
    uint64_t low_bit,
    uint64_t high_bit,
    uint64_t ctrl_bit,
    uint64_t targ_bit
) {
    const uint64_t low_step = low_bit << 1;
    const uint64_t high_step = high_bit << 1;
    for (uint64_t b_high = 0; b_high < dim; b_high += high_step) {
        const uint64_t end_low = b_high + high_bit;
        for (uint64_t b_low = b_high; b_low < end_low; b_low += low_step) {
            double *p0 = (double *)&amps[b_low + ctrl_bit];
            double *p1 = (double *)&amps[b_low + ctrl_bit + targ_bit];
            uint64_t k = 0;
            for (; k + 3 < low_bit; k += 4) {
                __m256d a0 = _mm256_loadu_pd(p0 + 2 * k);
                __m256d a1 = _mm256_loadu_pd(p0 + 2 * k + 4);
                __m256d b0 = _mm256_loadu_pd(p1 + 2 * k);
                __m256d b1 = _mm256_loadu_pd(p1 + 2 * k + 4);
                _mm256_storeu_pd(p0 + 2 * k, b0);
                _mm256_storeu_pd(p0 + 2 * k + 4, b1);
                _mm256_storeu_pd(p1 + 2 * k, a0);
                _mm256_storeu_pd(p1 + 2 * k + 4, a1);
            }
            for (; k + 1 < low_bit; k += 2) {
                __m256d a = _mm256_loadu_pd(p0 + 2 * k);
                __m256d b = _mm256_loadu_pd(p1 + 2 * k);
                _mm256_storeu_pd(p0 + 2 * k, b);
                _mm256_storeu_pd(p1 + 2 * k, a);
            }
        }
    }
}

static __attribute__((target("avx2,fma"))) void gates_cz_avx2(
    complex_t *amps,
    uint64_t dim,
    uint64_t low_bit,
    uint64_t high_bit
) {
    const __m256i sign_mask = _mm256_set1_epi64x((long long)0x8000000000000000ULL);
    const uint64_t low_step = low_bit << 1;
    const uint64_t high_step = high_bit << 1;
    const uint64_t both_bits = low_bit | high_bit;
    for (uint64_t b_high = 0; b_high < dim; b_high += high_step) {
        const uint64_t end_low = b_high + high_bit;
        for (uint64_t b_low = b_high; b_low < end_low; b_low += low_step) {
            char *p = (char *)&amps[b_low + both_bits];
            uint64_t k = 0;
            for (; k + 3 < low_bit; k += 4) {
                __m256i v0 = _mm256_loadu_si256((const __m256i *)(p + 16 * k));
                __m256i v1 = _mm256_loadu_si256((const __m256i *)(p + 16 * k + 32));
                _mm256_storeu_si256((__m256i *)(p + 16 * k), _mm256_xor_si256(v0, sign_mask));
                _mm256_storeu_si256((__m256i *)(p + 16 * k + 32), _mm256_xor_si256(v1, sign_mask));
            }
            for (; k + 1 < low_bit; k += 2) {
                __m256i v = _mm256_loadu_si256((const __m256i *)(p + 16 * k));
                _mm256_storeu_si256((__m256i *)(p + 16 * k), _mm256_xor_si256(v, sign_mask));
            }
        }
    }
}

static __attribute__((target("avx2,fma"))) void gates_cy_avx2(
    complex_t *amps,
    uint64_t dim,
    uint64_t low_bit,
    uint64_t high_bit,
    uint64_t ctrl_bit,
    uint64_t targ_bit
) {
    const long long sign_bit = (long long)0x8000000000000000ULL;
    const __m256i sign_neg_im = _mm256_set_epi64x(sign_bit, 0, sign_bit, 0);
    const __m256i sign_neg_re = _mm256_set_epi64x(0, sign_bit, 0, sign_bit);
    const uint64_t low_step = low_bit << 1;
    const uint64_t high_step = high_bit << 1;
    for (uint64_t b_high = 0; b_high < dim; b_high += high_step) {
        const uint64_t end_low = b_high + high_bit;
        for (uint64_t b_low = b_high; b_low < end_low; b_low += low_step) {
            char *p0 = (char *)&amps[b_low + ctrl_bit];
            char *p1 = (char *)&amps[b_low + ctrl_bit + targ_bit];
            uint64_t k = 0;
            for (; k + 3 < low_bit; k += 4) {
                __m256i a0 = _mm256_loadu_si256((const __m256i *)(p0 + 16 * k));
                __m256i b0 = _mm256_loadu_si256((const __m256i *)(p1 + 16 * k));
                __m256i a1 = _mm256_loadu_si256((const __m256i *)(p0 + 16 * k + 32));
                __m256i b1 = _mm256_loadu_si256((const __m256i *)(p1 + 16 * k + 32));
                _mm256_storeu_si256((__m256i *)(p0 + 16 * k), _mm256_xor_si256(_mm256_shuffle_epi32(b0, 0x4E), sign_neg_im));
                _mm256_storeu_si256((__m256i *)(p1 + 16 * k), _mm256_xor_si256(_mm256_shuffle_epi32(a0, 0x4E), sign_neg_re));
                _mm256_storeu_si256((__m256i *)(p0 + 16 * k + 32), _mm256_xor_si256(_mm256_shuffle_epi32(b1, 0x4E), sign_neg_im));
                _mm256_storeu_si256((__m256i *)(p1 + 16 * k + 32), _mm256_xor_si256(_mm256_shuffle_epi32(a1, 0x4E), sign_neg_re));
            }
            for (; k + 1 < low_bit; k += 2) {
                __m256i a = _mm256_loadu_si256((const __m256i *)(p0 + 16 * k));
                __m256i b = _mm256_loadu_si256((const __m256i *)(p1 + 16 * k));
                _mm256_storeu_si256((__m256i *)(p0 + 16 * k), _mm256_xor_si256(_mm256_shuffle_epi32(b, 0x4E), sign_neg_im));
                _mm256_storeu_si256((__m256i *)(p1 + 16 * k), _mm256_xor_si256(_mm256_shuffle_epi32(a, 0x4E), sign_neg_re));
            }
        }
    }
}

static __attribute__((target("avx2,fma"))) void gates_cphase_avx2(
    complex_t *amps,
    uint64_t dim,
    uint64_t low_bit,
    uint64_t high_bit,
    double pr,
    double pi
) {
    const __m256d c_vec = _mm256_set1_pd(pr);
    const __m256d d_vec = _mm256_set1_pd(pi);
    const uint64_t low_step = low_bit << 1;
    const uint64_t high_step = high_bit << 1;
    const uint64_t both_bits = low_bit | high_bit;
    for (uint64_t b_high = 0; b_high < dim; b_high += high_step) {
        const uint64_t end_low = b_high + high_bit;
        for (uint64_t b_low = b_high; b_low < end_low; b_low += low_step) {
            double *p = (double *)&amps[b_low + both_bits];
            uint64_t k = 0;
            for (; k + 3 < low_bit; k += 4) {
                __m256d v0 = _mm256_loadu_pd(p + 2 * k);
                __m256d v1 = _mm256_loadu_pd(p + 2 * k + 4);
                __m256d s0 = _mm256_permute_pd(v0, 0x5);
                __m256d s1 = _mm256_permute_pd(v1, 0x5);
                _mm256_storeu_pd(p + 2 * k, _mm256_fmaddsub_pd(v0, c_vec, _mm256_mul_pd(s0, d_vec)));
                _mm256_storeu_pd(p + 2 * k + 4, _mm256_fmaddsub_pd(v1, c_vec, _mm256_mul_pd(s1, d_vec)));
            }
            for (; k + 1 < low_bit; k += 2) {
                __m256d v = _mm256_loadu_pd(p + 2 * k);
                __m256d s = _mm256_permute_pd(v, 0x5);
                _mm256_storeu_pd(p + 2 * k, _mm256_fmaddsub_pd(v, c_vec, _mm256_mul_pd(s, d_vec)));
            }
        }
    }
}

static __attribute__((target("avx2,fma"))) void gates_cry_avx2(
    complex_t *amps,
    uint64_t dim,
    uint64_t low_bit,
    uint64_t high_bit,
    uint64_t ctrl_bit,
    uint64_t targ_bit,
    double cos_half,
    double sin_half
) {
    const __m256d vcos = _mm256_set1_pd(cos_half);
    const __m256d vsin = _mm256_set1_pd(sin_half);
    const uint64_t low_step = low_bit << 1;
    const uint64_t high_step = high_bit << 1;
    for (uint64_t b_high = 0; b_high < dim; b_high += high_step) {
        const uint64_t end_low = b_high + high_bit;
        for (uint64_t b_low = b_high; b_low < end_low; b_low += low_step) {
            const uint64_t idx0 = b_low + ctrl_bit;
            gates_ry_block_avx2(&amps[idx0], &amps[idx0 + targ_bit], low_bit, vcos, vsin);
        }
    }
}

static __attribute__((target("avx2,fma"))) void gates_rx_block_avx2(
    complex_t *amp0,
    complex_t *amp1,
    uint64_t count,
    double cos_half,
    double sin_half
) {
    // a0' = (c*r0 + s*i1) + i*(c*i0 - s*r1) -> fmsubadd(c, v0, s * permute(v1, 0x5))
    // a1' = (c*r1 + s*i0) + i*(c*i1 - s*r0) -> fmsubadd(c, v1, s * permute(v0, 0x5))
    const __m256d vcos = _mm256_set1_pd(cos_half);
    const __m256d vsin = _mm256_set1_pd(sin_half);
    double *p0 = (double *)amp0;
    double *p1 = (double *)amp1;
    uint64_t i = 0;

    for (; i + 3 < count; i += 4) {
        __m256d a0 = _mm256_loadu_pd(p0 + 2 * i);
        __m256d b0 = _mm256_loadu_pd(p1 + 2 * i);
        __m256d a1 = _mm256_loadu_pd(p0 + 2 * i + 4);
        __m256d b1 = _mm256_loadu_pd(p1 + 2 * i + 4);
        __m256d sa0 = _mm256_permute_pd(a0, 0x5);
        __m256d sb0 = _mm256_permute_pd(b0, 0x5);
        __m256d sa1 = _mm256_permute_pd(a1, 0x5);
        __m256d sb1 = _mm256_permute_pd(b1, 0x5);
        _mm256_storeu_pd(p0 + 2 * i, _mm256_fmsubadd_pd(vcos, a0, _mm256_mul_pd(vsin, sb0)));
        _mm256_storeu_pd(p1 + 2 * i, _mm256_fmsubadd_pd(vcos, b0, _mm256_mul_pd(vsin, sa0)));
        _mm256_storeu_pd(p0 + 2 * i + 4, _mm256_fmsubadd_pd(vcos, a1, _mm256_mul_pd(vsin, sb1)));
        _mm256_storeu_pd(p1 + 2 * i + 4, _mm256_fmsubadd_pd(vcos, b1, _mm256_mul_pd(vsin, sa1)));
    }

    for (; i + 1 < count; i += 2) {
        __m256d a = _mm256_loadu_pd(p0 + 2 * i);
        __m256d b = _mm256_loadu_pd(p1 + 2 * i);
        __m256d sa = _mm256_permute_pd(a, 0x5);
        __m256d sb = _mm256_permute_pd(b, 0x5);
        _mm256_storeu_pd(p0 + 2 * i, _mm256_fmsubadd_pd(vcos, a, _mm256_mul_pd(vsin, sb)));
        _mm256_storeu_pd(p1 + 2 * i, _mm256_fmsubadd_pd(vcos, b, _mm256_mul_pd(vsin, sa)));
    }
}

static __attribute__((target("avx2,fma"))) void gates_pauli_y_block_avx2(
    complex_t *amp0,
    complex_t *amp1,
    uint64_t count
) {
    // amp0' = -I * amp1 = [ im1, -re1, ...]
    // amp1' =  I * amp0 = [-im0,  re0, ...]
    // Operate in the integer domain so -ffast-math / -fno-signed-zeros cannot fold -0.0.
    const long long sign_bit = (long long)0x8000000000000000ULL;
    const __m256i sign_neg_im = _mm256_set_epi64x(sign_bit, 0, sign_bit, 0);
    const __m256i sign_neg_re = _mm256_set_epi64x(0, sign_bit, 0, sign_bit);
    char *p0 = (char *)amp0;
    char *p1 = (char *)amp1;
    uint64_t i = 0;

    for (; i + 3 < count; i += 4) {
        __m256i a0 = _mm256_loadu_si256((const __m256i *)(p0 + 16 * i));
        __m256i b0 = _mm256_loadu_si256((const __m256i *)(p1 + 16 * i));
        __m256i a1 = _mm256_loadu_si256((const __m256i *)(p0 + 16 * i + 32));
        __m256i b1 = _mm256_loadu_si256((const __m256i *)(p1 + 16 * i + 32));
        _mm256_storeu_si256((__m256i *)(p0 + 16 * i), _mm256_xor_si256(_mm256_shuffle_epi32(b0, 0x4E), sign_neg_im));
        _mm256_storeu_si256((__m256i *)(p1 + 16 * i), _mm256_xor_si256(_mm256_shuffle_epi32(a0, 0x4E), sign_neg_re));
        _mm256_storeu_si256((__m256i *)(p0 + 16 * i + 32), _mm256_xor_si256(_mm256_shuffle_epi32(b1, 0x4E), sign_neg_im));
        _mm256_storeu_si256((__m256i *)(p1 + 16 * i + 32), _mm256_xor_si256(_mm256_shuffle_epi32(a1, 0x4E), sign_neg_re));
    }

    for (; i + 1 < count; i += 2) {
        __m256i a = _mm256_loadu_si256((const __m256i *)(p0 + 16 * i));
        __m256i b = _mm256_loadu_si256((const __m256i *)(p1 + 16 * i));
        _mm256_storeu_si256((__m256i *)(p0 + 16 * i), _mm256_xor_si256(_mm256_shuffle_epi32(b, 0x4E), sign_neg_im));
        _mm256_storeu_si256((__m256i *)(p1 + 16 * i), _mm256_xor_si256(_mm256_shuffle_epi32(a, 0x4E), sign_neg_re));
    }
}
#endif /* GATES_X86_RUNTIME_AVX2 */

// ============================================================================
// SINGLE-QUBIT GATES
// ============================================================================

qs_error_t gate_pauli_x(quantum_state_t *state, int qubit) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, qubit)) return QS_ERROR_INVALID_QUBIT;

    // X gate: |0⟩ ↔ |1⟩
    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const uint64_t stride = 1ULL << qubit;
    const uint64_t block_size = stride << 1;

    if (stride == 1) {
        for (uint64_t base = 0; base < dim; base += 2) {
            complex_t temp = amps[base];
            amps[base] = amps[base + 1];
            amps[base + 1] = temp;
        }
    } else {
        for (uint64_t base = 0; base < dim; base += block_size) {
            simd_complex_swap(&amps[base], &amps[base + stride], stride);
        }
    }

    return QS_SUCCESS;
}

qs_error_t gate_pauli_y(quantum_state_t *state, int qubit) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, qubit)) return QS_ERROR_INVALID_QUBIT;

    // Y gate: |0⟩ → i|1⟩, |1⟩ → -i|0⟩
    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const uint64_t stride = 1ULL << qubit;
    const uint64_t block_size = stride << 1;

#if GATES_X86_RUNTIME_AVX2
    if (stride >= 2 && gates_has_avx2_fma()) {
        for (uint64_t base = 0; base < dim; base += block_size) {
            gates_pauli_y_block_avx2(&amps[base], &amps[base + stride], stride);
        }
        return QS_SUCCESS;
    }
#endif

    for (uint64_t base = 0; base < dim; base += block_size) {
        complex_t *p0 = &amps[base];
        complex_t *p1 = &amps[base + stride];
        for (uint64_t i = 0; i < stride; i++) {
            double r0 = creal(p0[i]), i0 = cimag(p0[i]);
            double r1 = creal(p1[i]), i1 = cimag(p1[i]);
            p0[i] = make_complex(i1, -r1);   // -I * amp_1
            p1[i] = make_complex(-i0, r0);   //  I * amp_0
        }
    }

    return QS_SUCCESS;
}

qs_error_t gate_pauli_z(quantum_state_t *state, int qubit) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, qubit)) return QS_ERROR_INVALID_QUBIT;

    // Z gate: |0⟩ → |0⟩, |1⟩ → -|1⟩
    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const uint64_t stride = 1ULL << qubit;
    const uint64_t block_size = stride << 1;

    if (stride == 1) {
        for (uint64_t base = 0; base < dim; base += 2) {
            amps[base + 1] = -amps[base + 1];
        }
    } else {
        for (uint64_t base = 0; base < dim; base += block_size) {
            simd_negate(&amps[base + stride], stride);
        }
    }

    return QS_SUCCESS;
}

qs_error_t gate_hadamard(quantum_state_t *state, int qubit) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, qubit)) return QS_ERROR_INVALID_QUBIT;

    // H gate: |0⟩ → (|0⟩ + |1⟩)/√2, |1⟩ → (|0⟩ - |1⟩)/√2
    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const uint64_t stride = 1ULL << qubit;
    const uint64_t block_size = stride << 1;

#if GATES_X86_RUNTIME_AVX2
    if (dim >= 4 && gates_has_avx2_fma()) {
        gates_hadamard_avx2(amps, dim, stride);
        return QS_SUCCESS;
    }
#endif

    for (uint64_t base = 0; base < dim; base += block_size) {
        complex_t *p0 = &amps[base];
        complex_t *p1 = &amps[base + stride];
        for (uint64_t i = 0; i < stride; i++) {
            double r0 = creal(p0[i]), i0 = cimag(p0[i]);
            double r1 = creal(p1[i]), i1 = cimag(p1[i]);
            p0[i] = make_complex((r0 + r1) * QC_SQRT2_INV, (i0 + i1) * QC_SQRT2_INV);
            p1[i] = make_complex((r0 - r1) * QC_SQRT2_INV, (i0 - i1) * QC_SQRT2_INV);
        }
    }

    return QS_SUCCESS;
}

qs_error_t gate_s(quantum_state_t *state, int qubit) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, qubit)) return QS_ERROR_INVALID_QUBIT;

    // S gate: |0⟩ → |0⟩, |1⟩ → i|1⟩
    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const uint64_t stride = 1ULL << qubit;
    const uint64_t block_size = stride << 1;

    if (stride == 1) {
        for (uint64_t base = 0; base < dim; base += 2) {
            complex_t a = amps[base + 1];
            amps[base + 1] = make_complex(-cimag(a), creal(a));
        }
    } else {
        for (uint64_t base = 0; base < dim; base += block_size) {
            simd_multiply_by_i(&amps[base + stride], stride, 0);
        }
    }

    return QS_SUCCESS;
}

qs_error_t gate_s_dagger(quantum_state_t *state, int qubit) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, qubit)) return QS_ERROR_INVALID_QUBIT;

    // S† gate: |0⟩ → |0⟩, |1⟩ → -i|1⟩
    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const uint64_t stride = 1ULL << qubit;
    const uint64_t block_size = stride << 1;

    if (stride == 1) {
        for (uint64_t base = 0; base < dim; base += 2) {
            complex_t a = amps[base + 1];
            amps[base + 1] = make_complex(cimag(a), -creal(a));
        }
    } else {
        for (uint64_t base = 0; base < dim; base += block_size) {
            simd_multiply_by_i(&amps[base + stride], stride, 1);
        }
    }

    return QS_SUCCESS;
}

qs_error_t gate_t(quantum_state_t *state, int qubit) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, qubit)) return QS_ERROR_INVALID_QUBIT;

    // T gate: |0⟩ → |0⟩, |1⟩ → e^(iπ/4)|1⟩ = (1 + i)/√2 * |1⟩
    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const uint64_t stride = 1ULL << qubit;
    const uint64_t block_size = stride << 1;
    const complex_t phase = make_complex(QC_SQRT2_INV, QC_SQRT2_INV);

    if (stride == 1) {
        for (uint64_t base = 0; base < dim; base += 2) {
            double r = creal(amps[base + 1]);
            double im = cimag(amps[base + 1]);
            amps[base + 1] = make_complex((r - im) * QC_SQRT2_INV, (r + im) * QC_SQRT2_INV);
        }
    } else {
        for (uint64_t base = 0; base < dim; base += block_size) {
            simd_apply_phase(&amps[base + stride], phase, stride);
        }
    }

    return QS_SUCCESS;
}

qs_error_t gate_t_dagger(quantum_state_t *state, int qubit) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, qubit)) return QS_ERROR_INVALID_QUBIT;

    // T† gate: |0⟩ → |0⟩, |1⟩ → e^(-iπ/4)|1⟩ = (1 - i)/√2 * |1⟩
    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const uint64_t stride = 1ULL << qubit;
    const uint64_t block_size = stride << 1;
    const complex_t phase = make_complex(QC_SQRT2_INV, -QC_SQRT2_INV);

    if (stride == 1) {
        for (uint64_t base = 0; base < dim; base += 2) {
            double r = creal(amps[base + 1]);
            double im = cimag(amps[base + 1]);
            amps[base + 1] = make_complex((r + im) * QC_SQRT2_INV, (im - r) * QC_SQRT2_INV);
        }
    } else {
        for (uint64_t base = 0; base < dim; base += block_size) {
            simd_apply_phase(&amps[base + stride], phase, stride);
        }
    }

    return QS_SUCCESS;
}

qs_error_t gate_phase(quantum_state_t *state, int qubit, double theta) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, qubit)) return QS_ERROR_INVALID_QUBIT;

    // Phase gate: |0⟩ → |0⟩, |1⟩ → e^(iθ)|1⟩
    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const double pr = cos(theta);
    const double pi = sin(theta);
    const complex_t phase = make_complex(pr, pi);
    const uint64_t stride = 1ULL << qubit;
    const uint64_t block_size = stride << 1;

    if (stride == 1) {
        for (uint64_t base = 0; base < dim; base += 2) {
            double r = creal(amps[base + 1]);
            double im = cimag(amps[base + 1]);
            amps[base + 1] = make_complex(r * pr - im * pi, r * pi + im * pr);
        }
    } else {
        for (uint64_t base = 0; base < dim; base += block_size) {
            simd_apply_phase(&amps[base + stride], phase, stride);
        }
    }

    return QS_SUCCESS;
}

qs_error_t gate_rx(quantum_state_t *state, int qubit, double theta) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, qubit)) return QS_ERROR_INVALID_QUBIT;

    // R_X(θ) = cos(θ/2)I - i*sin(θ/2)X
    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const double cos_half = cos(theta * 0.5);
    const double sin_half = sin(theta * 0.5);
    const uint64_t stride = 1ULL << qubit;
    const uint64_t block_size = stride << 1;

#if GATES_X86_RUNTIME_AVX2
    if (stride >= 2 && gates_has_avx2_fma()) {
        for (uint64_t base = 0; base < dim; base += block_size) {
            gates_rx_block_avx2(&amps[base], &amps[base + stride], stride, cos_half, sin_half);
        }
        return QS_SUCCESS;
    }
#endif

    for (uint64_t base = 0; base < dim; base += block_size) {
        complex_t *p0 = &amps[base];
        complex_t *p1 = &amps[base + stride];
        for (uint64_t i = 0; i < stride; i++) {
            double r0 = creal(p0[i]), i0 = cimag(p0[i]);
            double r1 = creal(p1[i]), i1 = cimag(p1[i]);
            p0[i] = make_complex(cos_half * r0 + sin_half * i1, cos_half * i0 - sin_half * r1);
            p1[i] = make_complex(cos_half * r1 + sin_half * i0, cos_half * i1 - sin_half * r0);
        }
    }

    return QS_SUCCESS;
}

qs_error_t gate_ry(quantum_state_t *state, int qubit, double theta) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, qubit)) return QS_ERROR_INVALID_QUBIT;

    // R_Y(θ) = [cos(θ/2), -sin(θ/2); sin(θ/2), cos(θ/2)] (purely real coefficients)
    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const double cos_half = cos(theta * 0.5);
    const double sin_half = sin(theta * 0.5);
    const uint64_t stride = 1ULL << qubit;
    const uint64_t block_size = stride << 1;

#if GATES_X86_RUNTIME_AVX2
    if (dim >= 4 && gates_has_avx2_fma()) {
        gates_ry_avx2(amps, dim, stride, cos_half, sin_half);
        return QS_SUCCESS;
    }
#endif

    for (uint64_t base = 0; base < dim; base += block_size) {
        complex_t *p0 = &amps[base];
        complex_t *p1 = &amps[base + stride];
        for (uint64_t i = 0; i < stride; i++) {
            double r0 = creal(p0[i]), i0 = cimag(p0[i]);
            double r1 = creal(p1[i]), i1 = cimag(p1[i]);
            p0[i] = make_complex(cos_half * r0 - sin_half * r1, cos_half * i0 - sin_half * i1);
            p1[i] = make_complex(sin_half * r0 + cos_half * r1, sin_half * i0 + cos_half * i1);
        }
    }

    return QS_SUCCESS;
}

qs_error_t gate_rz(quantum_state_t *state, int qubit, double theta) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, qubit)) return QS_ERROR_INVALID_QUBIT;

    // R_Z(θ) = [e^(-iθ/2) 0; 0 e^(iθ/2)]
    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const double cos_half = cos(theta * 0.5);
    const double sin_half = sin(theta * 0.5);
    const complex_t phase_0 = make_complex(cos_half, -sin_half);
    const complex_t phase_1 = make_complex(cos_half, sin_half);
    const uint64_t stride = 1ULL << qubit;
    const uint64_t block_size = stride << 1;

    if (stride == 1) {
        for (uint64_t base = 0; base < dim; base += 2) {
            double r0 = creal(amps[base]), i0 = cimag(amps[base]);
            double r1 = creal(amps[base + 1]), i1 = cimag(amps[base + 1]);
            amps[base] = make_complex(r0 * cos_half + i0 * sin_half, i0 * cos_half - r0 * sin_half);
            amps[base + 1] = make_complex(r1 * cos_half - i1 * sin_half, i1 * cos_half + r1 * sin_half);
        }
    } else {
        for (uint64_t base = 0; base < dim; base += block_size) {
            simd_apply_phase(&amps[base], phase_0, stride);
            simd_apply_phase(&amps[base + stride], phase_1, stride);
        }
    }

    return QS_SUCCESS;
}

qs_error_t gate_u3(quantum_state_t *state, int qubit, double theta, double phi, double lambda) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, qubit)) return QS_ERROR_INVALID_QUBIT;

    // U3(θ,φ,λ) = [cos(θ/2), -e^(iλ)sin(θ/2); e^(iφ)sin(θ/2), e^(i(φ+λ))cos(θ/2)]
    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const double cos_half = cos(theta * 0.5);
    const double sin_half = sin(theta * 0.5);

    // Precompute the 4 matrix elements once outside the loop
    const double m01_r = -sin_half * cos(lambda);
    const double m01_i = -sin_half * sin(lambda);
    const double m10_r = sin_half * cos(phi);
    const double m10_i = sin_half * sin(phi);
    const double m11_r = cos_half * cos(phi + lambda);
    const double m11_i = cos_half * sin(phi + lambda);

    const uint64_t stride = 1ULL << qubit;
    const uint64_t block_size = stride << 1;

    for (uint64_t base = 0; base < dim; base += block_size) {
        complex_t *p0 = &amps[base];
        complex_t *p1 = &amps[base + stride];
        for (uint64_t i = 0; i < stride; i++) {
            double r0 = creal(p0[i]), i0 = cimag(p0[i]);
            double r1 = creal(p1[i]), i1 = cimag(p1[i]);

            p0[i] = make_complex(
                cos_half * r0 + (m01_r * r1 - m01_i * i1),
                cos_half * i0 + (m01_r * i1 + m01_i * r1)
            );
            p1[i] = make_complex(
                (m10_r * r0 - m10_i * i0) + (m11_r * r1 - m11_i * i1),
                (m10_r * i0 + m10_i * r0) + (m11_r * i1 + m11_i * r1)
            );
        }
    }

    return QS_SUCCESS;
}

// ============================================================================
// TWO-QUBIT GATES
// ============================================================================

qs_error_t gate_cnot(quantum_state_t *state, int control, int target) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, control)) return QS_ERROR_INVALID_QUBIT;
    if (!check_qubit_valid(state, target)) return QS_ERROR_INVALID_QUBIT;
    if (control == target) return QS_ERROR_INVALID_QUBIT;

    // CNOT: flip target if control is |1⟩ (branchless 2-qubit stride block loop)
    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const int low = (control < target) ? control : target;
    const int high = (control < target) ? target : control;
    const uint64_t low_bit = 1ULL << low;
    const uint64_t high_bit = 1ULL << high;
    const uint64_t low_step = low_bit << 1;
    const uint64_t high_step = high_bit << 1;
    const uint64_t ctrl_bit = 1ULL << control;
    const uint64_t targ_bit = 1ULL << target;

    if (low_bit == 1) {
        for (uint64_t b_high = 0; b_high < dim; b_high += high_step) {
            const uint64_t end_low = b_high + high_bit;
            for (uint64_t b_low = b_high; b_low < end_low; b_low += 2) {
                const uint64_t idx0 = b_low + ctrl_bit;
                const uint64_t idx1 = idx0 + targ_bit;
                complex_t temp = amps[idx0];
                amps[idx0] = amps[idx1];
                amps[idx1] = temp;
            }
        }
    } else {
#if GATES_X86_RUNTIME_AVX2
        if (gates_has_avx2_fma()) {
            gates_cnot_avx2(amps, dim, low_bit, high_bit, ctrl_bit, targ_bit);
            return QS_SUCCESS;
        }
#endif
        for (uint64_t b_high = 0; b_high < dim; b_high += high_step) {
            const uint64_t end_low = b_high + high_bit;
            for (uint64_t b_low = b_high; b_low < end_low; b_low += low_step) {
                const uint64_t idx0 = b_low + ctrl_bit;
                simd_complex_swap(&amps[idx0], &amps[idx0 + targ_bit], low_bit);
            }
        }
    }

    return QS_SUCCESS;
}

qs_error_t gate_cz(quantum_state_t *state, int control, int target) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, control)) return QS_ERROR_INVALID_QUBIT;
    if (!check_qubit_valid(state, target)) return QS_ERROR_INVALID_QUBIT;
    if (control == target) return QS_ERROR_INVALID_QUBIT;

    // CZ: apply phase -1 if both qubits are |1⟩ (branchless 2-qubit stride block loop)
    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const int low = (control < target) ? control : target;
    const int high = (control < target) ? target : control;
    const uint64_t low_bit = 1ULL << low;
    const uint64_t high_bit = 1ULL << high;
    const uint64_t low_step = low_bit << 1;
    const uint64_t high_step = high_bit << 1;
    const uint64_t both_bits = low_bit | high_bit;

    if (low_bit == 1) {
        for (uint64_t b_high = 0; b_high < dim; b_high += high_step) {
            const uint64_t end_low = b_high + high_bit;
            for (uint64_t b_low = b_high; b_low < end_low; b_low += 2) {
                const uint64_t idx = b_low + both_bits;
                amps[idx] = -amps[idx];
            }
        }
    } else {
#if GATES_X86_RUNTIME_AVX2
        if (gates_has_avx2_fma()) {
            gates_cz_avx2(amps, dim, low_bit, high_bit);
            return QS_SUCCESS;
        }
#endif
        for (uint64_t b_high = 0; b_high < dim; b_high += high_step) {
            const uint64_t end_low = b_high + high_bit;
            for (uint64_t b_low = b_high; b_low < end_low; b_low += low_step) {
                simd_negate(&amps[b_low + both_bits], low_bit);
            }
        }
    }

    return QS_SUCCESS;
}

qs_error_t gate_cy(quantum_state_t *state, int control, int target) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, control)) return QS_ERROR_INVALID_QUBIT;
    if (!check_qubit_valid(state, target)) return QS_ERROR_INVALID_QUBIT;
    if (control == target) return QS_ERROR_INVALID_QUBIT;

    // CY: apply Y gate to target if control is |1⟩ (branchless 2-qubit stride block loop)
    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const int low = (control < target) ? control : target;
    const int high = (control < target) ? target : control;
    const uint64_t low_bit = 1ULL << low;
    const uint64_t high_bit = 1ULL << high;
    const uint64_t low_step = low_bit << 1;
    const uint64_t high_step = high_bit << 1;
    const uint64_t ctrl_bit = 1ULL << control;
    const uint64_t targ_bit = 1ULL << target;

#if GATES_X86_RUNTIME_AVX2
    if (low_bit >= 2 && gates_has_avx2_fma()) {
        gates_cy_avx2(amps, dim, low_bit, high_bit, ctrl_bit, targ_bit);
        return QS_SUCCESS;
    }
#endif

    for (uint64_t b_high = 0; b_high < dim; b_high += high_step) {
        const uint64_t end_low = b_high + high_bit;
        for (uint64_t b_low = b_high; b_low < end_low; b_low += low_step) {
            complex_t *p0 = &amps[b_low + ctrl_bit];
            complex_t *p1 = &amps[b_low + ctrl_bit + targ_bit];
            for (uint64_t k = 0; k < low_bit; k++) {
                double r0 = creal(p0[k]), i0 = cimag(p0[k]);
                double r1 = creal(p1[k]), i1 = cimag(p1[k]);
                p0[k] = make_complex(i1, -r1);
                p1[k] = make_complex(-i0, r0);
            }
        }
    }

    return QS_SUCCESS;
}

qs_error_t gate_swap(quantum_state_t *state, int qubit1, int qubit2) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, qubit1)) return QS_ERROR_INVALID_QUBIT;
    if (!check_qubit_valid(state, qubit2)) return QS_ERROR_INVALID_QUBIT;
    if (qubit1 == qubit2) return QS_SUCCESS;

    // SWAP: exchange |01⟩ and |10⟩ amplitudes (branchless 2-qubit stride block loop)
    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const int low = (qubit1 < qubit2) ? qubit1 : qubit2;
    const int high = (qubit1 < qubit2) ? qubit2 : qubit1;
    const uint64_t low_bit = 1ULL << low;
    const uint64_t high_bit = 1ULL << high;
    const uint64_t low_step = low_bit << 1;
    const uint64_t high_step = high_bit << 1;

    if (low_bit == 1) {
        for (uint64_t b_high = 0; b_high < dim; b_high += high_step) {
            const uint64_t end_low = b_high + high_bit;
            for (uint64_t b_low = b_high; b_low < end_low; b_low += 2) {
                const uint64_t idx0 = b_low + 1;
                const uint64_t idx1 = b_low + high_bit;
                complex_t temp = amps[idx0];
                amps[idx0] = amps[idx1];
                amps[idx1] = temp;
            }
        }
    } else {
        for (uint64_t b_high = 0; b_high < dim; b_high += high_step) {
            const uint64_t end_low = b_high + high_bit;
            for (uint64_t b_low = b_high; b_low < end_low; b_low += low_step) {
                simd_complex_swap(&amps[b_low + low_bit], &amps[b_low + high_bit], low_bit);
            }
        }
    }

    return QS_SUCCESS;
}

qs_error_t gate_cphase(quantum_state_t *state, int control, int target, double theta) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, control)) return QS_ERROR_INVALID_QUBIT;
    if (!check_qubit_valid(state, target)) return QS_ERROR_INVALID_QUBIT;
    if (control == target) return QS_ERROR_INVALID_QUBIT;

    // Controlled-Phase: apply e^(iθ) if both control and target are |1⟩
    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const double pr = cos(theta);
    const double pi = sin(theta);
    const complex_t phase = make_complex(pr, pi);
    const int low = (control < target) ? control : target;
    const int high = (control < target) ? target : control;
    const uint64_t low_bit = 1ULL << low;
    const uint64_t high_bit = 1ULL << high;
    const uint64_t low_step = low_bit << 1;
    const uint64_t high_step = high_bit << 1;
    const uint64_t both_bits = low_bit | high_bit;

    if (low_bit == 1) {
        for (uint64_t b_high = 0; b_high < dim; b_high += high_step) {
            const uint64_t end_low = b_high + high_bit;
            for (uint64_t b_low = b_high; b_low < end_low; b_low += 2) {
                const uint64_t idx = b_low + both_bits;
                double r = creal(amps[idx]);
                double im = cimag(amps[idx]);
                amps[idx] = make_complex(r * pr - im * pi, r * pi + im * pr);
            }
        }
    } else {
#if GATES_X86_RUNTIME_AVX2
        if (gates_has_avx2_fma()) {
            gates_cphase_avx2(amps, dim, low_bit, high_bit, pr, pi);
            return QS_SUCCESS;
        }
#endif
        for (uint64_t b_high = 0; b_high < dim; b_high += high_step) {
            const uint64_t end_low = b_high + high_bit;
            for (uint64_t b_low = b_high; b_low < end_low; b_low += low_step) {
                simd_apply_phase(&amps[b_low + both_bits], phase, low_bit);
            }
        }
    }

    return QS_SUCCESS;
}

qs_error_t gate_crx(quantum_state_t *state, int control, int target, double theta) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, control)) return QS_ERROR_INVALID_QUBIT;
    if (!check_qubit_valid(state, target)) return QS_ERROR_INVALID_QUBIT;
    if (control == target) return QS_ERROR_INVALID_QUBIT;

    // Controlled-RX: apply RX to target if control is |1⟩
    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const double cos_half = cos(theta * 0.5);
    const double sin_half = sin(theta * 0.5);
    const int low = (control < target) ? control : target;
    const int high = (control < target) ? target : control;
    const uint64_t low_bit = 1ULL << low;
    const uint64_t high_bit = 1ULL << high;
    const uint64_t low_step = low_bit << 1;
    const uint64_t high_step = high_bit << 1;
    const uint64_t ctrl_bit = 1ULL << control;
    const uint64_t targ_bit = 1ULL << target;

#if GATES_X86_RUNTIME_AVX2
    if (low_bit >= 2 && gates_has_avx2_fma()) {
        for (uint64_t b_high = 0; b_high < dim; b_high += high_step) {
            const uint64_t end_low = b_high + high_bit;
            for (uint64_t b_low = b_high; b_low < end_low; b_low += low_step) {
                const uint64_t idx0 = b_low + ctrl_bit;
                gates_rx_block_avx2(&amps[idx0], &amps[idx0 + targ_bit], low_bit, cos_half, sin_half);
            }
        }
        return QS_SUCCESS;
    }
#endif

    for (uint64_t b_high = 0; b_high < dim; b_high += high_step) {
        const uint64_t end_low = b_high + high_bit;
        for (uint64_t b_low = b_high; b_low < end_low; b_low += low_step) {
            complex_t *p0 = &amps[b_low + ctrl_bit];
            complex_t *p1 = &amps[b_low + ctrl_bit + targ_bit];
            for (uint64_t k = 0; k < low_bit; k++) {
                double r0 = creal(p0[k]), i0 = cimag(p0[k]);
                double r1 = creal(p1[k]), i1 = cimag(p1[k]);
                p0[k] = make_complex(cos_half * r0 + sin_half * i1, cos_half * i0 - sin_half * r1);
                p1[k] = make_complex(cos_half * r1 + sin_half * i0, cos_half * i1 - sin_half * r0);
            }
        }
    }

    return QS_SUCCESS;
}

qs_error_t gate_cry(quantum_state_t *state, int control, int target, double theta) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, control)) return QS_ERROR_INVALID_QUBIT;
    if (!check_qubit_valid(state, target)) return QS_ERROR_INVALID_QUBIT;
    if (control == target) return QS_ERROR_INVALID_QUBIT;

    // Controlled-RY: apply RY to target if control is |1⟩
    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const double cos_half = cos(theta * 0.5);
    const double sin_half = sin(theta * 0.5);
    const int low = (control < target) ? control : target;
    const int high = (control < target) ? target : control;
    const uint64_t low_bit = 1ULL << low;
    const uint64_t high_bit = 1ULL << high;
    const uint64_t low_step = low_bit << 1;
    const uint64_t high_step = high_bit << 1;
    const uint64_t ctrl_bit = 1ULL << control;
    const uint64_t targ_bit = 1ULL << target;

#if GATES_X86_RUNTIME_AVX2
    if (low_bit >= 2 && gates_has_avx2_fma()) {
        gates_cry_avx2(amps, dim, low_bit, high_bit, ctrl_bit, targ_bit, cos_half, sin_half);
        return QS_SUCCESS;
    }
#endif

    for (uint64_t b_high = 0; b_high < dim; b_high += high_step) {
        const uint64_t end_low = b_high + high_bit;
        for (uint64_t b_low = b_high; b_low < end_low; b_low += low_step) {
            complex_t *p0 = &amps[b_low + ctrl_bit];
            complex_t *p1 = &amps[b_low + ctrl_bit + targ_bit];
            for (uint64_t k = 0; k < low_bit; k++) {
                double r0 = creal(p0[k]), i0 = cimag(p0[k]);
                double r1 = creal(p1[k]), i1 = cimag(p1[k]);
                p0[k] = make_complex(cos_half * r0 - sin_half * r1, cos_half * i0 - sin_half * i1);
                p1[k] = make_complex(sin_half * r0 + cos_half * r1, sin_half * i0 + cos_half * i1);
            }
        }
    }

    return QS_SUCCESS;
}

qs_error_t gate_crz(quantum_state_t *state, int control, int target, double theta) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, control)) return QS_ERROR_INVALID_QUBIT;
    if (!check_qubit_valid(state, target)) return QS_ERROR_INVALID_QUBIT;
    if (control == target) return QS_ERROR_INVALID_QUBIT;

    // Controlled-RZ: apply RZ to target if control is |1⟩
    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const double cos_half = cos(theta * 0.5);
    const double sin_half = sin(theta * 0.5);
    const complex_t phase_0 = make_complex(cos_half, -sin_half);
    const complex_t phase_1 = make_complex(cos_half, sin_half);
    const int low = (control < target) ? control : target;
    const int high = (control < target) ? target : control;
    const uint64_t low_bit = 1ULL << low;
    const uint64_t high_bit = 1ULL << high;
    const uint64_t low_step = low_bit << 1;
    const uint64_t high_step = high_bit << 1;
    const uint64_t ctrl_bit = 1ULL << control;
    const uint64_t targ_bit = 1ULL << target;

    if (low_bit == 1) {
        for (uint64_t b_high = 0; b_high < dim; b_high += high_step) {
            const uint64_t end_low = b_high + high_bit;
            for (uint64_t b_low = b_high; b_low < end_low; b_low += 2) {
                const uint64_t idx0 = b_low + ctrl_bit;
                const uint64_t idx1 = idx0 + targ_bit;
                double r0 = creal(amps[idx0]), i0 = cimag(amps[idx0]);
                double r1 = creal(amps[idx1]), i1 = cimag(amps[idx1]);
                amps[idx0] = make_complex(r0 * cos_half + i0 * sin_half, i0 * cos_half - r0 * sin_half);
                amps[idx1] = make_complex(r1 * cos_half - i1 * sin_half, i1 * cos_half + r1 * sin_half);
            }
        }
    } else {
        for (uint64_t b_high = 0; b_high < dim; b_high += high_step) {
            const uint64_t end_low = b_high + high_bit;
            for (uint64_t b_low = b_high; b_low < end_low; b_low += low_step) {
                const uint64_t idx0 = b_low + ctrl_bit;
                simd_apply_phase(&amps[idx0], phase_0, low_bit);
                simd_apply_phase(&amps[idx0 + targ_bit], phase_1, low_bit);
            }
        }
    }

    return QS_SUCCESS;
}

// ============================================================================
// THREE-QUBIT GATES
// ============================================================================

qs_error_t gate_toffoli(quantum_state_t *state, int control1, int control2, int target) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, control1)) return QS_ERROR_INVALID_QUBIT;
    if (!check_qubit_valid(state, control2)) return QS_ERROR_INVALID_QUBIT;
    if (!check_qubit_valid(state, target)) return QS_ERROR_INVALID_QUBIT;
    if (control1 == control2 || control1 == target || control2 == target) {
        return QS_ERROR_INVALID_QUBIT;
    }

    // Toffoli (CCNOT): enumerate only the state_dim/8 matching states directly
    complex_t *amps = state->amplitudes;
    const uint64_t ctrl_mask = (1ULL << control1) | (1ULL << control2);
    const uint64_t targ_bit = 1ULL << target;
    const uint64_t free_mask = (state->state_dim - 1ULL) & ~(ctrl_mask | targ_bit);

    uint64_t s = 0;
    do {
        const uint64_t idx0 = ctrl_mask | s;
        const uint64_t idx1 = idx0 | targ_bit;
        complex_t temp = amps[idx0];
        amps[idx0] = amps[idx1];
        amps[idx1] = temp;
        s = (s - free_mask) & free_mask;
    } while (s != 0);

    return QS_SUCCESS;
}

qs_error_t gate_fredkin(quantum_state_t *state, int control, int target1, int target2) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, control)) return QS_ERROR_INVALID_QUBIT;
    if (!check_qubit_valid(state, target1)) return QS_ERROR_INVALID_QUBIT;
    if (!check_qubit_valid(state, target2)) return QS_ERROR_INVALID_QUBIT;
    if (control == target1 || control == target2 || target1 == target2) {
        return QS_ERROR_INVALID_QUBIT;
    }

    // Fredkin (CSWAP): enumerate only the state_dim/8 pairs where control=1, t1=0, t2=1
    complex_t *amps = state->amplitudes;
    const uint64_t ctrl_bit = 1ULL << control;
    const uint64_t t1_bit = 1ULL << target1;
    const uint64_t t2_bit = 1ULL << target2;
    const uint64_t fixed_mask = ctrl_bit | t1_bit | t2_bit;
    const uint64_t free_mask = (state->state_dim - 1ULL) & ~fixed_mask;
    const uint64_t base01 = ctrl_bit | t2_bit;
    const uint64_t base10 = ctrl_bit | t1_bit;

    uint64_t s = 0;
    do {
        const uint64_t idx0 = base01 | s;
        const uint64_t idx1 = base10 | s;
        complex_t temp = amps[idx0];
        amps[idx0] = amps[idx1];
        amps[idx1] = temp;
        s = (s - free_mask) & free_mask;
    } while (s != 0);

    return QS_SUCCESS;
}

// ============================================================================
// MULTI-QUBIT GATES
// ============================================================================

qs_error_t gate_mcx(quantum_state_t *state, const int *controls, size_t num_controls, int target) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!controls || num_controls == 0) return QS_ERROR_INVALID_QUBIT;
    if (!check_qubit_valid(state, target)) return QS_ERROR_INVALID_QUBIT;

    // Verify all control qubits are valid and unique while building control mask
    uint64_t ctrl_mask = 0;
    for (size_t i = 0; i < num_controls; i++) {
        if (!check_qubit_valid(state, controls[i])) return QS_ERROR_INVALID_QUBIT;
        if (controls[i] == target) return QS_ERROR_INVALID_QUBIT;
        uint64_t bit = 1ULL << controls[i];
        if (ctrl_mask & bit) return QS_ERROR_INVALID_QUBIT;
        ctrl_mask |= bit;
    }

    complex_t *amps = state->amplitudes;
    const uint64_t targ_bit = 1ULL << target;
    const uint64_t free_mask = (state->state_dim - 1ULL) & ~(ctrl_mask | targ_bit);

    uint64_t s = 0;
    do {
        const uint64_t idx0 = ctrl_mask | s;
        const uint64_t idx1 = idx0 | targ_bit;
        complex_t temp = amps[idx0];
        amps[idx0] = amps[idx1];
        amps[idx1] = temp;
        s = (s - free_mask) & free_mask;
    } while (s != 0);

    return QS_SUCCESS;
}

qs_error_t gate_mcz(quantum_state_t *state, const int *controls, size_t num_controls, int target) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!controls || num_controls == 0) return QS_ERROR_INVALID_QUBIT;
    if (!check_qubit_valid(state, target)) return QS_ERROR_INVALID_QUBIT;

    uint64_t all_mask = 1ULL << target;
    for (size_t c = 0; c < num_controls; c++) {
        if (!check_qubit_valid(state, controls[c])) return QS_ERROR_INVALID_QUBIT;
        all_mask |= (1ULL << controls[c]);
    }

    complex_t *amps = state->amplitudes;
    const uint64_t free_mask = (state->state_dim - 1ULL) & ~all_mask;

    uint64_t s = 0;
    do {
        const uint64_t idx = all_mask | s;
        amps[idx] = -amps[idx];
        s = (s - free_mask) & free_mask;
    } while (s != 0);

    return QS_SUCCESS;
}

qs_error_t gate_qft(quantum_state_t *state, const int *qubits, size_t num_qubits) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!qubits || num_qubits == 0) return QS_ERROR_INVALID_QUBIT;

    // Quantum Fourier Transform
    for (size_t i = 0; i < num_qubits; i++) {
        int qubit = qubits[i];

        // Hadamard on qubit i
        qs_error_t err = gate_hadamard(state, qubit);
        if (err != QS_SUCCESS) return err;

        // Controlled phase rotations
        for (size_t j = i + 1; j < num_qubits; j++) {
            int control = qubits[j];
            double theta = QC_PI / (1ULL << (j - i));

            err = gate_cphase(state, control, qubit, theta);
            if (err != QS_SUCCESS) return err;
        }
    }

    // Reverse qubit order (swap pairs)
    for (size_t i = 0; i < num_qubits / 2; i++) {
        qs_error_t err = gate_swap(state, qubits[i], qubits[num_qubits - 1 - i]);
        if (err != QS_SUCCESS) return err;
    }

    return QS_SUCCESS;
}

qs_error_t gate_iqft(quantum_state_t *state, const int *qubits, size_t num_qubits) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!qubits || num_qubits == 0) return QS_ERROR_INVALID_QUBIT;

    // Inverse QFT: reverse of QFT
    // Swap qubits first
    for (size_t i = 0; i < num_qubits / 2; i++) {
        qs_error_t err = gate_swap(state, qubits[i], qubits[num_qubits - 1 - i]);
        if (err != QS_SUCCESS) return err;
    }

    // Apply inverse operations in reverse order
    for (int i = (int)num_qubits - 1; i >= 0; i--) {
        int qubit = qubits[i];

        // Inverse controlled phase rotations
        for (int j = (int)num_qubits - 1; j > i; j--) {
            int control = qubits[j];
            double theta = -QC_PI / (1ULL << (j - i));

            qs_error_t err = gate_cphase(state, control, qubit, theta);
            if (err != QS_SUCCESS) return err;
        }

        // Hadamard (self-inverse)
        qs_error_t err = gate_hadamard(state, qubit);
        if (err != QS_SUCCESS) return err;
    }

    return QS_SUCCESS;
}

// ============================================================================
// MEASUREMENT
// ============================================================================

measurement_result_t quantum_measure(
    quantum_state_t *state,
    int qubit,
    measurement_basis_t basis,
    quantum_entropy_ctx_t *entropy
) {
    measurement_result_t result = {0, 0.0, 0.0};

    if (!state || !state->amplitudes || !check_qubit_valid(state, qubit)) {
        return result;
    }

    if (!entropy) {
        return result;
    }

    // Transform to measurement basis if needed
    if (basis == MEASURE_HADAMARD) {
        gate_hadamard(state, qubit);
    } else if (basis == MEASURE_CIRCULAR) {
        gate_s_dagger(state, qubit);
        gate_hadamard(state, qubit);
    }

    // Stride-based probability calculation without cabs()
    double prob_0 = 0.0;
    double prob_1 = 0.0;

    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const uint64_t stride = 1ULL << qubit;
    const uint64_t block_size = stride << 1;

    if (stride == 1) {
        for (uint64_t base = 0; base < dim; base += 2) {
            prob_0 += amp_prob(amps[base]);
            prob_1 += amp_prob(amps[base + 1]);
        }
    } else {
        for (uint64_t base = 0; base < dim; base += block_size) {
            prob_0 += simd_sum_squared_magnitudes(&amps[base], stride);
            prob_1 += simd_sum_squared_magnitudes(&amps[base + stride], stride);
        }
    }

    // Determine outcome using cryptographically secure random number
    double random;
    if (quantum_entropy_get_double(entropy, &random) != 0) {
        return result;
    }
    result.outcome = (random < prob_0) ? 0 : 1;
    result.probability = (result.outcome == 0) ? prob_0 : prob_1;

    // Calculate measurement entropy
    if (prob_0 > 1e-15) result.entropy -= prob_0 * log2(prob_0);
    if (prob_1 > 1e-15) result.entropy -= prob_1 * log2(prob_1);

    // Collapse wavefunction and renormalize surviving blocks directly
    const double norm_sq = result.probability;
    const int do_norm = (norm_sq > 1e-15);
    const double norm = do_norm ? sqrt(norm_sq) : 1.0;
    const double inv_norm = do_norm ? (1.0 / norm) : 1.0;

    if (result.outcome == 0) {
        if (stride == 1) {
            for (uint64_t base = 0; base < dim; base += 2) {
                if (do_norm) {
                    amps[base] = make_complex(creal(amps[base]) * inv_norm,
                                              cimag(amps[base]) * inv_norm);
                }
                amps[base + 1] = 0.0;
            }
        } else {
            for (uint64_t base = 0; base < dim; base += block_size) {
                memset(&amps[base + stride], 0, stride * sizeof(complex_t));
                if (do_norm) {
                    simd_normalize_amplitudes(&amps[base], stride, norm);
                }
            }
        }
    } else {
        if (stride == 1) {
            for (uint64_t base = 0; base < dim; base += 2) {
                amps[base] = 0.0;
                if (do_norm) {
                    amps[base + 1] = make_complex(creal(amps[base + 1]) * inv_norm,
                                                  cimag(amps[base + 1]) * inv_norm);
                }
            }
        } else {
            for (uint64_t base = 0; base < dim; base += block_size) {
                memset(&amps[base], 0, stride * sizeof(complex_t));
                if (do_norm) {
                    simd_normalize_amplitudes(&amps[base + stride], stride, norm);
                }
            }
        }
    }

    // Transform back if needed
    if (basis == MEASURE_HADAMARD) {
        gate_hadamard(state, qubit);
    } else if (basis == MEASURE_CIRCULAR) {
        gate_hadamard(state, qubit);
        gate_s(state, qubit);
    }

    // Record measurement
    quantum_state_record_measurement(state, result.outcome);

    return result;
}

qs_error_t quantum_measure_multi(
    quantum_state_t *state,
    const int *qubits,
    size_t num_qubits,
    int *outcomes,
    quantum_entropy_ctx_t *entropy
) {
    if (!state || !qubits || !outcomes) return QS_ERROR_INVALID_STATE;
    if (!entropy) return QS_ERROR_INVALID_STATE;

    for (size_t i = 0; i < num_qubits; i++) {
        measurement_result_t result = quantum_measure(state, qubits[i], MEASURE_COMPUTATIONAL, entropy);
        outcomes[i] = result.outcome;
    }

    return QS_SUCCESS;
}

double quantum_peek_probability(
    const quantum_state_t *state,
    int qubit,
    int outcome
) {
    if (!state || !state->amplitudes || !check_qubit_valid(state, qubit)) {
        return 0.0;
    }
    if (outcome != 0 && outcome != 1) {
        return 0.0;
    }

    const complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const uint64_t stride = 1ULL << qubit;
    const uint64_t block_size = stride << 1;
    const uint64_t offset = outcome ? stride : 0;
    double prob = 0.0;

    if (stride == 1) {
        for (uint64_t base = offset; base < dim; base += 2) {
            prob += amp_prob(amps[base]);
        }
    } else {
        for (uint64_t base = offset; base < dim; base += block_size) {
            prob += simd_sum_squared_magnitudes(&amps[base], stride);
        }
    }

    return prob;
}

uint64_t quantum_measure_all_fast(
    quantum_state_t *state,
    quantum_entropy_ctx_t *entropy
) {
    if (!state || !state->amplitudes || state->state_dim == 0 || !entropy) {
        return 0;
    }

    // Get random number for sampling
    double random;
    if (quantum_entropy_get_double(entropy, &random) != 0) {
        return 0;
    }

    // Sample basis state using SIMD cumulative probability search
    uint64_t sampled = simd_cumulative_probability_search(
        state->amplitudes,
        state->state_dim,
        random
    );

    // Collapse to sampled basis state
    memset(state->amplitudes, 0, state->state_dim * sizeof(complex_t));
    state->amplitudes[sampled] = 1.0;

    // Record measurement
    quantum_state_record_measurement(state, sampled);

    return sampled;
}

// ============================================================================
// UTILITY FUNCTIONS
// ============================================================================

qs_error_t apply_single_qubit_gate(
    quantum_state_t *state,
    int qubit,
    const complex_t matrix[2][2]
) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, qubit)) return QS_ERROR_INVALID_QUBIT;

    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const uint64_t stride = 1ULL << qubit;
    const uint64_t block_size = stride << 1;

    const double m00_r = creal(matrix[0][0]), m00_i = cimag(matrix[0][0]);
    const double m01_r = creal(matrix[0][1]), m01_i = cimag(matrix[0][1]);
    const double m10_r = creal(matrix[1][0]), m10_i = cimag(matrix[1][0]);
    const double m11_r = creal(matrix[1][1]), m11_i = cimag(matrix[1][1]);

    for (uint64_t base = 0; base < dim; base += block_size) {
        complex_t *p0 = &amps[base];
        complex_t *p1 = &amps[base + stride];
        for (uint64_t i = 0; i < stride; i++) {
            double r0 = creal(p0[i]), i0 = cimag(p0[i]);
            double r1 = creal(p1[i]), i1 = cimag(p1[i]);
            p0[i] = make_complex(
                (m00_r * r0 - m00_i * i0) + (m01_r * r1 - m01_i * i1),
                (m00_r * i0 + m00_i * r0) + (m01_r * i1 + m01_i * r1)
            );
            p1[i] = make_complex(
                (m10_r * r0 - m10_i * i0) + (m11_r * r1 - m11_i * i1),
                (m10_r * i0 + m10_i * r0) + (m11_r * i1 + m11_i * r1)
            );
        }
    }

    return QS_SUCCESS;
}

qs_error_t apply_two_qubit_gate(
    quantum_state_t *state,
    int qubit1,
    int qubit2,
    const complex_t matrix[4][4]
) {
    if (!state || !state->amplitudes) return QS_ERROR_INVALID_STATE;
    if (!check_qubit_valid(state, qubit1)) return QS_ERROR_INVALID_QUBIT;
    if (!check_qubit_valid(state, qubit2)) return QS_ERROR_INVALID_QUBIT;
    if (qubit1 == qubit2) return QS_ERROR_INVALID_QUBIT;

    // Branchless 2-qubit stride block loop over basis states |00⟩, |01⟩, |10⟩, |11⟩
    complex_t *amps = state->amplitudes;
    const uint64_t dim = state->state_dim;
    const int low_qubit = (qubit1 < qubit2) ? qubit1 : qubit2;
    const int high_qubit = (qubit1 < qubit2) ? qubit2 : qubit1;
    const uint64_t low_bit = 1ULL << low_qubit;
    const uint64_t high_bit = 1ULL << high_qubit;
    const uint64_t low_step = low_bit << 1;
    const uint64_t high_step = high_bit << 1;
    const uint64_t bit01 = (qubit1 > qubit2) ? high_bit : low_bit;
    const uint64_t bit10 = (qubit1 > qubit2) ? low_bit : high_bit;
    const uint64_t bit11 = low_bit | high_bit;

    for (uint64_t b_high = 0; b_high < dim; b_high += high_step) {
        const uint64_t end_low = b_high + high_bit;
        for (uint64_t b_low = b_high; b_low < end_low; b_low += low_step) {
            for (uint64_t k = 0; k < low_bit; k++) {
                const uint64_t idx_00 = b_low + k;
                const uint64_t idx_01 = idx_00 + bit01;
                const uint64_t idx_10 = idx_00 + bit10;
                const uint64_t idx_11 = idx_00 + bit11;

                const complex_t a0 = amps[idx_00];
                const complex_t a1 = amps[idx_01];
                const complex_t a2 = amps[idx_10];
                const complex_t a3 = amps[idx_11];

                amps[idx_00] = matrix[0][0] * a0 + matrix[0][1] * a1 + matrix[0][2] * a2 + matrix[0][3] * a3;
                amps[idx_01] = matrix[1][0] * a0 + matrix[1][1] * a1 + matrix[1][2] * a2 + matrix[1][3] * a3;
                amps[idx_10] = matrix[2][0] * a0 + matrix[2][1] * a1 + matrix[2][2] * a2 + matrix[2][3] * a3;
                amps[idx_11] = matrix[3][0] * a0 + matrix[3][1] * a1 + matrix[3][2] * a2 + matrix[3][3] * a3;
            }
        }
    }

    return QS_SUCCESS;
}

int verify_gate_normalization(const quantum_state_t *state) {
    return quantum_state_is_normalized(state, 1e-10);
}
