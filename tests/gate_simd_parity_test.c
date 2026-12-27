/**
 * @file gate_simd_parity_test.c
 * @brief Exhaustive parity and regression tests for quantum_gates, simd_ops, and quantum_state
 *
 * Compares all optimized stride-based gates, runtime-dispatched SIMD primitives,
 * measurement helpers, and partial trace against independent textbook scalar
 * reference implementations across qubit counts, target/control orderings, and
 * odd/unaligned array lengths.
 */

#include "../src/quantum_rng/quantum_state.h"
#include "../src/quantum_rng/quantum_gates.h"
#include "../src/quantum_rng/quantum_constants.h"
#include "../src/quantum_rng/simd_ops.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

#define TOL 1e-12

static int tests_run = 0;
static int tests_failed = 0;

/* Deterministic splitmix64 PRNG for reproducible test vectors */
static uint64_t rng_state = 0x9e3779b97f4a7c15ULL;

static uint64_t next_u64(void) {
    uint64_t z = (rng_state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static double next_uniform(void) {
    return (double)(next_u64() >> 11) * (1.0 / 9007199254740992.0);
}

static double next_signed(void) {
    return next_uniform() * 2.0 - 1.0;
}

static void fill_random_normalized_state(quantum_state_t *s) {
    double norm_sq = 0.0;
    for (size_t i = 0; i < s->state_dim; i++) {
        double re = next_signed();
        double im = next_signed();
        s->amplitudes[i] = re + im * I;
        norm_sq += re * re + im * im;
    }
    double inv = 1.0 / sqrt(norm_sq);
    for (size_t i = 0; i < s->state_dim; i++) {
        s->amplitudes[i] *= inv;
    }
}

static double max_complex_diff(const complex_t *a, const complex_t *b, size_t n) {
    double max_err = 0.0;
    for (size_t i = 0; i < n; i++) {
        double dr = fabs(creal(a[i]) - creal(b[i]));
        double di = fabs(cimag(a[i]) - cimag(b[i]));
        if (dr > max_err) max_err = dr;
        if (di > max_err) max_err = di;
    }
    return max_err;
}

static int is_ieee_nan_or_inf(double x) {
    uint64_t bits;
    memcpy(&bits, &x, sizeof(bits));
    return ((bits & 0x7ff0000000000000ULL) == 0x7ff0000000000000ULL);
}

static void check_complex_array(const char *label, const complex_t *got, const complex_t *ref, size_t n, double tol) {
    tests_run++;
    double err = max_complex_diff(got, ref, n);
    if (err > tol || is_ieee_nan_or_inf(err)) {
        printf("FAIL [%s]: max abs error = %.3e (tol %.1e)\n", label, err, tol);
        tests_failed++;
    }
}

static void check_double(const char *label, double got, double ref, double tol) {
    tests_run++;
    double err = fabs(got - ref);
    if (err > tol || is_ieee_nan_or_inf(err) || is_ieee_nan_or_inf(got)) {
        printf("FAIL [%s]: got=%.15g ref=%.15g err=%.3e\n", label, got, ref, err);
        tests_failed++;
    }
}

static void check_u64(const char *label, uint64_t got, uint64_t ref) {
    tests_run++;
    if (got != ref) {
        printf("FAIL [%s]: got=%llu ref=%llu\n", label,
               (unsigned long long)got, (unsigned long long)ref);
        tests_failed++;
    }
}

/* ============================================================================
 * INDEPENDENT TEXTBOOK SCALAR REFERENCE IMPLEMENTATIONS
 * ============================================================================ */

static void ref_single_qubit_2x2(complex_t *amps, size_t dim, int qubit,
                                 complex_t m00, complex_t m01,
                                 complex_t m10, complex_t m11) {
    uint64_t bit = 1ULL << qubit;
    for (uint64_t i = 0; i < dim; i++) {
        if ((i & bit) == 0) {
            uint64_t j = i | bit;
            complex_t a0 = amps[i];
            complex_t a1 = amps[j];
            amps[i] = m00 * a0 + m01 * a1;
            amps[j] = m10 * a0 + m11 * a1;
        }
    }
}

static void ref_controlled_2x2(complex_t *amps, size_t dim, int control, int target,
                               complex_t m00, complex_t m01,
                               complex_t m10, complex_t m11) {
    uint64_t cbit = 1ULL << control;
    uint64_t tbit = 1ULL << target;
    for (uint64_t i = 0; i < dim; i++) {
        if ((i & cbit) && !(i & tbit)) {
            uint64_t j = i | tbit;
            complex_t a0 = amps[i];
            complex_t a1 = amps[j];
            amps[i] = m00 * a0 + m01 * a1;
            amps[j] = m10 * a0 + m11 * a1;
        }
    }
}

static void ref_swap(complex_t *amps, size_t dim, int q1, int q2) {
    if (q1 == q2) return;
    uint64_t b1 = 1ULL << q1;
    uint64_t b2 = 1ULL << q2;
    for (uint64_t i = 0; i < dim; i++) {
        int v1 = (i & b1) != 0;
        int v2 = (i & b2) != 0;
        if (v1 == 0 && v2 == 1) {
            uint64_t j = i ^ b1 ^ b2;
            complex_t t = amps[i];
            amps[i] = amps[j];
            amps[j] = t;
        }
    }
}

static void ref_two_qubit_4x4(complex_t *amps, size_t dim, int q1, int q2,
                              const complex_t m[4][4]) {
    int low = (q1 < q2) ? q1 : q2;
    int high = (q1 < q2) ? q2 : q1;
    int swapped = (q1 > q2);
    uint64_t lb = 1ULL << low;
    uint64_t hb = 1ULL << high;
    for (uint64_t i = 0; i < dim; i++) {
        if (!(i & lb) && !(i & hb)) {
            uint64_t i00 = i;
            uint64_t i01 = swapped ? (i | hb) : (i | lb);
            uint64_t i10 = swapped ? (i | lb) : (i | hb);
            uint64_t i11 = i | lb | hb;
            complex_t in[4] = {amps[i00], amps[i01], amps[i10], amps[i11]};
            complex_t out[4] = {0, 0, 0, 0};
            for (int r = 0; r < 4; r++) {
                for (int c = 0; c < 4; c++) {
                    out[r] += m[r][c] * in[c];
                }
            }
            amps[i00] = out[0];
            amps[i01] = out[1];
            amps[i10] = out[2];
            amps[i11] = out[3];
        }
    }
}

static void ref_partial_trace(const quantum_state_t *state, const int *traced,
                              size_t num_traced, complex_t *rho) {
    size_t nq = state->num_qubits;
    size_t num_kept = nq - num_traced;
    size_t dim_kept = 1ULL << num_kept;
    size_t dim_traced = 1ULL << num_traced;
    int is_traced[MAX_QUBITS] = {0};
    for (size_t i = 0; i < num_traced; i++) is_traced[traced[i]] = 1;

    for (uint64_t ki = 0; ki < dim_kept; ki++) {
        for (uint64_t kj = 0; kj < dim_kept; kj++) {
            complex_t sum = 0.0;
            for (uint64_t t = 0; t < dim_traced; t++) {
                uint64_t bi = 0, bj = 0;
                size_t kb = 0, tb = 0;
                for (size_t q = 0; q < nq; q++) {
                    if (is_traced[q]) {
                        if (t & (1ULL << tb)) {
                            bi |= (1ULL << q);
                            bj |= (1ULL << q);
                        }
                        tb++;
                    } else {
                        if (ki & (1ULL << kb)) bi |= (1ULL << q);
                        if (kj & (1ULL << kb)) bj |= (1ULL << q);
                        kb++;
                    }
                }
                sum += conj(state->amplitudes[bi]) * state->amplitudes[bj];
            }
            rho[ki * dim_kept + kj] = sum;
        }
    }
}

/* ============================================================================
 * TEST 1: SINGLE-QUBIT GATES
 * ============================================================================ */

static void test_single_qubit_gates(void) {
    const size_t qubit_counts[] = {1, 2, 3, 4, 5, 8, 10};
    for (size_t qi = 0; qi < sizeof(qubit_counts) / sizeof(qubit_counts[0]); qi++) {
        size_t nq = qubit_counts[qi];
        quantum_state_t base = {0}, work = {0};
        quantum_state_init(&base, nq);
        quantum_state_init(&work, nq);
        complex_t *ref = malloc(base.state_dim * sizeof(complex_t));

        fill_random_normalized_state(&base);

        for (int q = 0; q < (int)nq; q++) {
            /* Pauli X */
            memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
            memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
            gate_pauli_x(&work, q);
            ref_single_qubit_2x2(ref, base.state_dim, q, 0.0, 1.0, 1.0, 0.0);
            check_complex_array("gate_pauli_x", work.amplitudes, ref, base.state_dim, TOL);

            /* Pauli Y */
            memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
            memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
            gate_pauli_y(&work, q);
            ref_single_qubit_2x2(ref, base.state_dim, q, 0.0, -I, I, 0.0);
            check_complex_array("gate_pauli_y", work.amplitudes, ref, base.state_dim, TOL);

            /* Pauli Z */
            memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
            memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
            gate_pauli_z(&work, q);
            ref_single_qubit_2x2(ref, base.state_dim, q, 1.0, 0.0, 0.0, -1.0);
            check_complex_array("gate_pauli_z", work.amplitudes, ref, base.state_dim, TOL);

            /* Hadamard */
            memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
            memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
            gate_hadamard(&work, q);
            ref_single_qubit_2x2(ref, base.state_dim, q, QC_SQRT2_INV, QC_SQRT2_INV, QC_SQRT2_INV, -QC_SQRT2_INV);
            check_complex_array("gate_hadamard", work.amplitudes, ref, base.state_dim, TOL);

            /* S and S† */
            memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
            memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
            gate_s(&work, q);
            ref_single_qubit_2x2(ref, base.state_dim, q, 1.0, 0.0, 0.0, I);
            check_complex_array("gate_s", work.amplitudes, ref, base.state_dim, TOL);
            gate_s_dagger(&work, q);
            check_complex_array("gate_s_dagger_inv", work.amplitudes, base.amplitudes, base.state_dim, TOL);

            /* T and T† */
            memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
            memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
            gate_t(&work, q);
            ref_single_qubit_2x2(ref, base.state_dim, q, 1.0, 0.0, 0.0, cexp(I * QC_PI_4));
            check_complex_array("gate_t", work.amplitudes, ref, base.state_dim, TOL);
            gate_t_dagger(&work, q);
            check_complex_array("gate_t_dagger_inv", work.amplitudes, base.amplitudes, base.state_dim, TOL);

            /* Phase */
            double theta = 0.731 * (q + 1);
            memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
            memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
            gate_phase(&work, q, theta);
            ref_single_qubit_2x2(ref, base.state_dim, q, 1.0, 0.0, 0.0, cexp(I * theta));
            check_complex_array("gate_phase", work.amplitudes, ref, base.state_dim, TOL);

            /* RX */
            memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
            memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
            gate_rx(&work, q, theta);
            ref_single_qubit_2x2(ref, base.state_dim, q,
                                 cos(theta / 2.0), -I * sin(theta / 2.0),
                                 -I * sin(theta / 2.0), cos(theta / 2.0));
            check_complex_array("gate_rx", work.amplitudes, ref, base.state_dim, TOL);

            /* RY */
            memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
            memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
            gate_ry(&work, q, theta);
            ref_single_qubit_2x2(ref, base.state_dim, q,
                                 cos(theta / 2.0), -sin(theta / 2.0),
                                 sin(theta / 2.0), cos(theta / 2.0));
            check_complex_array("gate_ry", work.amplitudes, ref, base.state_dim, TOL);
            gate_ry(&work, q, -theta);
            check_complex_array("gate_ry_inv", work.amplitudes, base.amplitudes, base.state_dim, TOL);

            /* RZ */
            memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
            memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
            gate_rz(&work, q, theta);
            ref_single_qubit_2x2(ref, base.state_dim, q, cexp(-I * theta / 2.0), 0.0, 0.0, cexp(I * theta / 2.0));
            check_complex_array("gate_rz", work.amplitudes, ref, base.state_dim, TOL);

            /* U3 */
            double phi = 1.13, lam = -0.47;
            memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
            memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
            gate_u3(&work, q, theta, phi, lam);
            ref_single_qubit_2x2(ref, base.state_dim, q,
                                 cos(theta / 2.0), -cexp(I * lam) * sin(theta / 2.0),
                                 cexp(I * phi) * sin(theta / 2.0), cexp(I * (phi + lam)) * cos(theta / 2.0));
            check_complex_array("gate_u3", work.amplitudes, ref, base.state_dim, TOL);

            /* apply_single_qubit_gate */
            const complex_t m[2][2] = {
                {cos(theta / 2.0), -cexp(I * lam) * sin(theta / 2.0)},
                {cexp(I * phi) * sin(theta / 2.0), cexp(I * (phi + lam)) * cos(theta / 2.0)}
            };
            memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
            apply_single_qubit_gate(&work, q, m);
            check_complex_array("apply_single_qubit_gate", work.amplitudes, ref, base.state_dim, TOL);
        }

        free(ref);
        quantum_state_free(&base);
        quantum_state_free(&work);
    }
}

/* ============================================================================
 * TEST 2: TWO-QUBIT GATES (ALL CONTROL/TARGET ORDERINGS)
 * ============================================================================ */

static void test_two_qubit_gates(void) {
    const size_t qubit_counts[] = {2, 3, 4, 6, 9};
    for (size_t qi = 0; qi < sizeof(qubit_counts) / sizeof(qubit_counts[0]); qi++) {
        size_t nq = qubit_counts[qi];
        quantum_state_t base = {0}, work = {0};
        quantum_state_init(&base, nq);
        quantum_state_init(&work, nq);
        complex_t *ref = malloc(base.state_dim * sizeof(complex_t));

        fill_random_normalized_state(&base);

        /* Error checks on equal control/target */
        tests_run++;
        if (gate_cnot(&work, 0, 0) != QS_ERROR_INVALID_QUBIT ||
            gate_cz(&work, 0, 0) != QS_ERROR_INVALID_QUBIT ||
            gate_cy(&work, 0, 0) != QS_ERROR_INVALID_QUBIT) {
            printf("FAIL [two_qubit_same_idx]: expected QS_ERROR_INVALID_QUBIT\n");
            tests_failed++;
        }

        for (int c = 0; c < (int)nq; c++) {
            for (int t = 0; t < (int)nq; t++) {
                if (c == t) continue;
                /* For nq==9, sample representative pairs covering low=0,1,2,3 and both orders */
                if (nq == 9 && !((c <= 3 && t <= 4) || (c == 8 && t <= 3) || (t == 8 && c <= 3) || (c == 5 && t == 7) || (c == 7 && t == 5))) {
                    continue;
                }

                double theta = 0.41 * (c + 1) - 0.19 * (t + 1);

                /* CNOT */
                memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
                memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
                gate_cnot(&work, c, t);
                ref_controlled_2x2(ref, base.state_dim, c, t, 0.0, 1.0, 1.0, 0.0);
                check_complex_array("gate_cnot", work.amplitudes, ref, base.state_dim, TOL);

                /* CZ */
                memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
                memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
                gate_cz(&work, c, t);
                ref_controlled_2x2(ref, base.state_dim, c, t, 1.0, 0.0, 0.0, -1.0);
                check_complex_array("gate_cz", work.amplitudes, ref, base.state_dim, TOL);

                /* CY */
                memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
                memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
                gate_cy(&work, c, t);
                ref_controlled_2x2(ref, base.state_dim, c, t, 0.0, -I, I, 0.0);
                check_complex_array("gate_cy", work.amplitudes, ref, base.state_dim, TOL);

                /* SWAP */
                memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
                memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
                gate_swap(&work, c, t);
                ref_swap(ref, base.state_dim, c, t);
                check_complex_array("gate_swap", work.amplitudes, ref, base.state_dim, TOL);

                /* CPHASE */
                memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
                memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
                gate_cphase(&work, c, t, theta);
                ref_controlled_2x2(ref, base.state_dim, c, t, 1.0, 0.0, 0.0, cexp(I * theta));
                check_complex_array("gate_cphase", work.amplitudes, ref, base.state_dim, TOL);

                /* CRX */
                memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
                memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
                gate_crx(&work, c, t, theta);
                ref_controlled_2x2(ref, base.state_dim, c, t,
                                   cos(theta / 2.0), -I * sin(theta / 2.0),
                                   -I * sin(theta / 2.0), cos(theta / 2.0));
                check_complex_array("gate_crx", work.amplitudes, ref, base.state_dim, TOL);

                /* CRY */
                memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
                memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
                gate_cry(&work, c, t, theta);
                ref_controlled_2x2(ref, base.state_dim, c, t,
                                   cos(theta / 2.0), -sin(theta / 2.0),
                                   sin(theta / 2.0), cos(theta / 2.0));
                check_complex_array("gate_cry", work.amplitudes, ref, base.state_dim, TOL);

                /* CRZ */
                memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
                memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
                gate_crz(&work, c, t, theta);
                ref_controlled_2x2(ref, base.state_dim, c, t,
                                   cexp(-I * theta / 2.0), 0.0,
                                   0.0, cexp(I * theta / 2.0));
                check_complex_array("gate_crz", work.amplitudes, ref, base.state_dim, TOL);

                /* apply_two_qubit_gate (arbitrary non-diagonal unitary: iSWAP-like + phase) */
                const complex_t m4[4][4] = {
                    {1.0, 0.0, 0.0, 0.0},
                    {0.0, cos(theta), I * sin(theta), 0.0},
                    {0.0, I * sin(theta), cos(theta), 0.0},
                    {0.0, 0.0, 0.0, cexp(I * theta)}
                };
                memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
                memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
                apply_two_qubit_gate(&work, c, t, m4);
                ref_two_qubit_4x4(ref, base.state_dim, c, t, m4);
                check_complex_array("apply_two_qubit_gate", work.amplitudes, ref, base.state_dim, TOL);
            }
        }

        free(ref);
        quantum_state_free(&base);
        quantum_state_free(&work);
    }
}

/* ============================================================================
 * TEST 3: THREE-QUBIT, MULTI-QUBIT, AND QFT/IQFT GATES
 * ============================================================================ */

static void test_multi_qubit_gates(void) {
    const size_t qubit_counts[] = {3, 4, 6, 8};
    for (size_t qi = 0; qi < sizeof(qubit_counts) / sizeof(qubit_counts[0]); qi++) {
        size_t nq = qubit_counts[qi];
        quantum_state_t base = {0}, work = {0};
        quantum_state_init(&base, nq);
        quantum_state_init(&work, nq);
        complex_t *ref = malloc(base.state_dim * sizeof(complex_t));

        fill_random_normalized_state(&base);

        /* Toffoli */
        int c1 = 0, c2 = (int)nq - 1, t = (int)nq / 2;
        memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
        memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
        gate_toffoli(&work, c1, c2, t);
        for (uint64_t i = 0; i < base.state_dim; i++) {
            if (((i >> c1) & 1ULL) && ((i >> c2) & 1ULL) && !((i >> t) & 1ULL)) {
                uint64_t j = i ^ (1ULL << t);
                complex_t tmp = ref[i]; ref[i] = ref[j]; ref[j] = tmp;
            }
        }
        check_complex_array("gate_toffoli", work.amplitudes, ref, base.state_dim, TOL);

        /* Fredkin */
        memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
        memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
        gate_fredkin(&work, t, c1, c2);
        for (uint64_t i = 0; i < base.state_dim; i++) {
            if (((i >> t) & 1ULL) && !((i >> c1) & 1ULL) && ((i >> c2) & 1ULL)) {
                uint64_t j = i ^ (1ULL << c1) ^ (1ULL << c2);
                complex_t tmp = ref[i]; ref[i] = ref[j]; ref[j] = tmp;
            }
        }
        check_complex_array("gate_fredkin", work.amplitudes, ref, base.state_dim, TOL);

        /* MCX with nq-1 controls (edge case: free_mask == 0!) */
        int controls[MAX_QUBITS];
        for (size_t k = 0; k < nq - 1; k++) controls[k] = (int)k;
        int mcx_target = (int)(nq - 1);
        memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
        memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
        gate_mcx(&work, controls, nq - 1, mcx_target);
        uint64_t all_c = (1ULL << (nq - 1)) - 1ULL;
        complex_t tmp = ref[all_c];
        ref[all_c] = ref[all_c | (1ULL << mcx_target)];
        ref[all_c | (1ULL << mcx_target)] = tmp;
        check_complex_array("gate_mcx_all_controls", work.amplitudes, ref, base.state_dim, TOL);

        /* MCZ with 2 controls */
        int mcz_c[2] = {0, (int)nq - 1};
        memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
        memcpy(ref, base.amplitudes, base.state_dim * sizeof(complex_t));
        gate_mcz(&work, mcz_c, 2, t);
        for (uint64_t i = 0; i < base.state_dim; i++) {
            if (((i >> mcz_c[0]) & 1ULL) && ((i >> mcz_c[1]) & 1ULL) && ((i >> t) & 1ULL)) {
                ref[i] = -ref[i];
            }
        }
        check_complex_array("gate_mcz", work.amplitudes, ref, base.state_dim, TOL);

        /* QFT followed by IQFT must recover exact original state */
        int qft_qubits[MAX_QUBITS];
        for (size_t k = 0; k < nq; k++) qft_qubits[k] = (int)k;
        memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
        gate_qft(&work, qft_qubits, nq);
        gate_iqft(&work, qft_qubits, nq);
        check_complex_array("gate_qft_iqft_roundtrip", work.amplitudes, base.amplitudes, base.state_dim, 1e-11);

        free(ref);
        quantum_state_free(&base);
        quantum_state_free(&work);
    }
}

/* ============================================================================
 * TEST 4: SIMD_OPS PRIMITIVES ACROSS ODD, SMALL, AND LARGE LENGTHS
 * ============================================================================ */

static void test_simd_ops(void) {
    const size_t lengths[] = {0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65, 255, 256, 257, 1024};

    for (size_t li = 0; li < sizeof(lengths) / sizeof(lengths[0]); li++) {
        size_t n = lengths[li];
        size_t alloc_n = (n == 0) ? 1 : n;

        complex_t *a = calloc(alloc_n, sizeof(complex_t));
        complex_t *b = calloc(alloc_n, sizeof(complex_t));
        complex_t *a_ref = calloc(alloc_n, sizeof(complex_t));
        complex_t *b_ref = calloc(alloc_n, sizeof(complex_t));
        double *probs = calloc(alloc_n, sizeof(double));
        double *probs_ref = calloc(alloc_n, sizeof(double));

        double ref_sum = 0.0;
        for (size_t i = 0; i < n; i++) {
            double r0 = next_signed(), i0 = next_signed();
            double r1 = next_signed(), i1 = next_signed();
            a[i] = a_ref[i] = r0 + i0 * I;
            b[i] = b_ref[i] = r1 + i1 * I;
            probs_ref[i] = r0 * r0 + i0 * i0;
            ref_sum += probs_ref[i];
        }

        /* simd_sum_squared_magnitudes */
        double got_sum = simd_sum_squared_magnitudes(a, n);
        check_double("simd_sum_squared_magnitudes", got_sum, ref_sum, 1e-11 * (1.0 + ref_sum));

        /* simd_compute_probabilities */
        simd_compute_probabilities(a, probs, n);
        for (size_t i = 0; i < n; i++) {
            check_double("simd_compute_probabilities", probs[i], probs_ref[i], TOL);
        }

        /* simd_normalize_amplitudes (including norm==0 no-op) */
        if (n > 0) {
            complex_t *norm_buf = malloc(n * sizeof(complex_t));
            complex_t *norm_ref = malloc(n * sizeof(complex_t));
            memcpy(norm_buf, a, n * sizeof(complex_t));
            memcpy(norm_ref, a, n * sizeof(complex_t));
            simd_normalize_amplitudes(norm_buf, n, 0.0);
            check_complex_array("simd_normalize_zero_noop", norm_buf, norm_ref, n, 0.0);

            double norm = sqrt(ref_sum > 0.0 ? ref_sum : 1.0);
            simd_normalize_amplitudes(norm_buf, n, norm);
            for (size_t i = 0; i < n; i++) norm_ref[i] /= norm;
            check_complex_array("simd_normalize_amplitudes", norm_buf, norm_ref, n, TOL);

            /* simd_cumulative_probability_search on normalized vector */
            const double thresholds[] = {0.0, 0.01, 0.25, 0.5, 0.75, 0.99, 0.999999999, 1.0};
            for (size_t ti = 0; ti < sizeof(thresholds) / sizeof(thresholds[0]); ti++) {
                double thr = thresholds[ti];
                uint64_t ref_idx = n - 1;
                double cum = 0.0;
                for (size_t i = 0; i < n; i++) {
                    double re = creal(norm_buf[i]), im = cimag(norm_buf[i]);
                    cum += re * re + im * im;
                    if (thr < cum) { ref_idx = i; break; }
                }
                uint64_t got_idx = simd_cumulative_probability_search(norm_buf, n, thr);
                check_u64("simd_cumulative_probability_search", got_idx, ref_idx);
            }

            /* Sparse state with zero-probability prefix and suffix */
            if (n >= 5) {
                memset(norm_buf, 0, n * sizeof(complex_t));
                norm_buf[n - 2] = 0.6 + 0.0 * I;
                norm_buf[n - 1] = 0.0 + 0.8 * I;
                check_u64("simd_cum_sparse_lo", simd_cumulative_probability_search(norm_buf, n, 0.1), n - 2);
                check_u64("simd_cum_sparse_hi", simd_cumulative_probability_search(norm_buf, n, 0.5), n - 1);
            }

            free(norm_buf);
            free(norm_ref);
        }

        /* simd_complex_swap */
        simd_complex_swap(a, b, n);
        check_complex_array("simd_complex_swap_a", a, b_ref, n, 0.0);
        check_complex_array("simd_complex_swap_b", b, a_ref, n, 0.0);

        /* simd_negate */
        simd_negate(a, n);
        for (size_t i = 0; i < n; i++) b_ref[i] = -b_ref[i];
        check_complex_array("simd_negate", a, b_ref, n, 0.0);

        /* simd_multiply_by_i (+i and -i) */
        simd_multiply_by_i(a, n, 0);
        for (size_t i = 0; i < n; i++) b_ref[i] *= I;
        check_complex_array("simd_multiply_by_i_pos", a, b_ref, n, 0.0);

        simd_multiply_by_i(a, n, 1);
        for (size_t i = 0; i < n; i++) b_ref[i] *= (-I);
        check_complex_array("simd_multiply_by_i_neg", a, b_ref, n, 0.0);

        /* simd_apply_phase */
        complex_t phase = cexp(I * 1.234567);
        simd_apply_phase(b, phase, n);
        for (size_t i = 0; i < n; i++) a_ref[i] *= phase;
        check_complex_array("simd_apply_phase", b, a_ref, n, TOL);

        /* simd_xor_bytes and simd_mix_entropy */
        uint8_t *x0 = malloc(alloc_n);
        uint8_t *x1 = malloc(alloc_n);
        uint8_t *x_got = malloc(alloc_n);
        uint8_t *x_ref = malloc(alloc_n);
        for (size_t i = 0; i < n; i++) {
            x0[i] = (uint8_t)(next_u64() & 0xFFu);
            x1[i] = (uint8_t)(next_u64() & 0xFFu);
            x_got[i] = x0[i];
            x_ref[i] = (uint8_t)(x0[i] ^ x1[i]);
        }
        simd_xor_bytes(x_got, x1, n);
        tests_run++;
        if (n > 0 && memcmp(x_got, x_ref, n) != 0) {
            printf("FAIL [simd_xor_bytes]: mismatch at n=%zu\n", n);
            tests_failed++;
        }

        /* simd_mix_entropy: verify exact match with 16-byte 32-bit-lane rotate + scalar tail */
        simd_mix_entropy(x0, x1, x_got, n);
        size_t i = 0;
#if defined(__x86_64__) && defined(__SSE2__)
        for (; i + 15 < n; i += 16) {
            for (size_t w = 0; w < 4; w++) {
                uint32_t v;
                memcpy(&v, x_ref + i + 4 * w, 4);
                uint32_t rot = (v << 3) | (v >> 29);
                v ^= rot;
                memcpy(x_ref + i + 4 * w, &v, 4);
            }
        }
#endif
        for (; i < n; i++) {
            x_ref[i] ^= (uint8_t)((x_ref[i] << 3) | (x_ref[i] >> 5));
        }
        tests_run++;
        if (n > 0 && memcmp(x_got, x_ref, n) != 0) {
            printf("FAIL [simd_mix_entropy]: mismatch at n=%zu\n", n);
            tests_failed++;
        }

        free(x0); free(x1); free(x_got); free(x_ref);
        free(a); free(b); free(a_ref); free(b_ref);
        free(probs); free(probs_ref);
    }
}

/* ============================================================================
 * TEST 5: MEASUREMENTS AND PARTIAL TRACE
 * ============================================================================ */

static int fixed_entropy_cb(void *user_data, uint8_t *buffer, size_t size) {
    uint64_t val = *(const uint64_t *)user_data;
    for (size_t i = 0; i < size; i++) {
        buffer[i] = (uint8_t)((val >> ((i % 8) * 8)) & 0xFFu);
    }
    return 0;
}

static void test_measurement_and_partial_trace(void) {
    quantum_state_t base, work;
    quantum_state_init(&base, 6);
    quantum_state_init(&work, 6);
    fill_random_normalized_state(&base);

    /* quantum_peek_probability */
    for (int q = 0; q < 6; q++) {
        double p0_ref = 0.0, p1_ref = 0.0;
        for (uint64_t i = 0; i < base.state_dim; i++) {
            double re = creal(base.amplitudes[i]), im = cimag(base.amplitudes[i]);
            double p = re * re + im * im;
            if ((i >> q) & 1ULL) p1_ref += p; else p0_ref += p;
        }
        check_double("peek_prob_0", quantum_peek_probability(&base, q, 0), p0_ref, TOL);
        check_double("peek_prob_1", quantum_peek_probability(&base, q, 1), p1_ref, TOL);
        check_double("peek_prob_invalid", quantum_peek_probability(&base, q, 2), 0.0, 0.0);
    }

    /* quantum_measure determinism and normalization preservation */
    uint64_t seed_lo = 0x0000000000000001ULL;
    uint64_t seed_hi = 0xfffffffffffffffeULL;
    quantum_entropy_ctx_t ent_lo, ent_hi;
    quantum_entropy_init(&ent_lo, fixed_entropy_cb, &seed_lo);
    quantum_entropy_init(&ent_hi, fixed_entropy_cb, &seed_hi);

    for (int q = 0; q < 6; q++) {
        memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
        measurement_result_t r0 = quantum_measure(&work, q, MEASURE_COMPUTATIONAL, &ent_lo);
        check_u64("measure_lo_outcome", (uint64_t)r0.outcome, 0);
        check_double("measure_lo_norm", simd_sum_squared_magnitudes(work.amplitudes, work.state_dim), 1.0, TOL);

        memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
        measurement_result_t r1 = quantum_measure(&work, q, MEASURE_COMPUTATIONAL, &ent_hi);
        check_u64("measure_hi_outcome", (uint64_t)r1.outcome, 1);
        check_double("measure_hi_norm", simd_sum_squared_magnitudes(work.amplitudes, work.state_dim), 1.0, TOL);
    }

    /* quantum_measure_all_fast */
    memcpy(work.amplitudes, base.amplitudes, base.state_dim * sizeof(complex_t));
    uint64_t measured = quantum_measure_all_fast(&work, &ent_hi);
    check_u64("measure_all_fast_hi", measured, base.state_dim - 1);
    check_double("measure_all_fast_collapsed", creal(work.amplitudes[measured]), 1.0, 0.0);

    /* quantum_state_partial_trace across non-contiguous subsets */
    const int traced_a[] = {0, 2, 5};
    const int traced_b[] = {1, 4};
    size_t dim_kept_a = 1ULL << (6 - 3);
    size_t dim_kept_b = 1ULL << (6 - 2);
    complex_t *rho_got = calloc(dim_kept_b * dim_kept_b, sizeof(complex_t));
    complex_t *rho_ref = calloc(dim_kept_b * dim_kept_b, sizeof(complex_t));

    quantum_state_partial_trace(&base, traced_a, 3, rho_got);
    ref_partial_trace(&base, traced_a, 3, rho_ref);
    check_complex_array("partial_trace_0_2_5", rho_got, rho_ref, dim_kept_a * dim_kept_a, TOL);

    quantum_state_partial_trace(&base, traced_b, 2, rho_got);
    ref_partial_trace(&base, traced_b, 2, rho_ref);
    check_complex_array("partial_trace_1_4", rho_got, rho_ref, dim_kept_b * dim_kept_b, TOL);

    /* quantum_state_entropy, purity, get_probability */
    double ref_ent = 0.0, ref_pur = 0.0;
    for (size_t i = 0; i < base.state_dim; i++) {
        double p = quantum_state_get_probability(&base, i);
        double re = creal(base.amplitudes[i]), im = cimag(base.amplitudes[i]);
        check_double("get_probability", p, re * re + im * im, TOL);
        if (p > 1e-15) ref_ent -= p * log2(p);
        ref_pur += p * p;
    }
    check_double("state_entropy", quantum_state_entropy(&base), ref_ent, TOL);
    check_double("state_purity", quantum_state_purity(&base), ref_pur, TOL);

    free(rho_got);
    free(rho_ref);
    quantum_state_free(&base);
    quantum_state_free(&work);
}

int main(void) {
    printf("Running quantum_gates / simd_ops / quantum_state parity tests...\n");
    test_single_qubit_gates();
    test_two_qubit_gates();
    test_multi_qubit_gates();
    test_simd_ops();
    test_measurement_and_partial_trace();

    printf("Checks run: %d, failed: %d\n", tests_run, tests_failed);
    if (tests_failed == 0) {
        printf("PASS: all %d parity checks succeeded.\n", tests_run);
        return 0;
    }
    printf("FAIL: %d parity checks failed.\n", tests_failed);
    return 1;
}
