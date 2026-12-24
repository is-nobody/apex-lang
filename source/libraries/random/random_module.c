// source/libraries/random/random_module.c
// Implementation of Random Module for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#include "random_module.h"
#include "vm_value.h"
#include "vm_table.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846  // pi constant if not defined
#endif

// generator core: xoshiro256++ with splitmix64 seeding
static __thread uint64_t rng_state[4];                            // per-thread generator state
static __thread int rng_seeded = 0;                               // per-thread seeded flag

static inline uint64_t rng_rotl64(uint64_t x, int k) {            // 64-bit rotate left
    return (x << k) | (x >> (64 - k));
}

static inline uint64_t rng_splitmix64(uint64_t* sm) {             // splitmix64 mixer
    uint64_t z = (*sm += 0x9E3779B97F4A7C15ULL);                  // golden gamma step
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;                 // mix stage 1
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;                 // mix stage 2
    return z ^ (z >> 31);                                         // final avalanche
}

static void rng_seed(uint64_t seed) {                             // seed this thread's stream
    uint64_t sm = seed;                                           // splitmix cursor
    for (int i = 0; i < 4; i++) {                                 // fill the state
        rng_state[i] = rng_splitmix64(&sm);                       // one word per step
    }
    if ((rng_state[0] | rng_state[1] | rng_state[2] | rng_state[3]) == 0) {
        rng_state[0] = 0x9E3779B97F4A7C15ULL;                   // all-zero is a fixed point; unreachable via splitmix64 but kept for safety
    }
    rng_seeded = 1;                                               // mark seeded
}

static inline uint64_t rng_next(void) {                           // xoshiro256++ step
    const uint64_t result = rng_rotl64(rng_state[0] + rng_state[3], 23) + rng_state[0];
    const uint64_t t = rng_state[1] << 17;                       // scratch for the scramble
    rng_state[2] ^= rng_state[0];                                 // scramble state
    rng_state[3] ^= rng_state[1];
    rng_state[1] ^= rng_state[2];
    rng_state[0] ^= rng_state[3];
    rng_state[2] ^= t;
    rng_state[3] = rng_rotl64(rng_state[3], 45);
    return result;                                                // uniform 64-bit word
}

static void rng_ensure(void) {                                    // lazy per-thread seeding
    if (rng_seeded) {                                             // already seeded
        return;                                                   // nothing to do
    }
    // time alone would make two threads started in the same second replay the same stream
    uint64_t seed = (uint64_t)time(NULL) ^ ((uint64_t)(uintptr_t)&rng_state * 0x9E3779B97F4A7C15ULL);
    rng_seed(seed);                                               // seed from mixed source
}

static inline double rng_unit(void) {                             // uniform in [0, 1)
    return (double)(rng_next() >> 11) * 0x1.0p-53;                // 53-bit mantissa fill
}

// unbiased bounded integer in [0, bound) using Lemire's multiply-shift method
static inline uint64_t rng_below(uint64_t bound) {
    if (bound < 2) {                                              // degenerate range
        return 0;                                                 // only one possible value
    }
#if defined(__SIZEOF_INT128__)
    uint64_t x = rng_next();                                      // raw draw
    __uint128_t m = (__uint128_t)x * (__uint128_t)bound;          // full 128-bit product
    uint64_t l = (uint64_t)m;                                     // low half
    if (l < bound) {                                             // rare rejection case
        uint64_t t = (0 - bound) % bound;                         // 2^64 mod bound
        while (l < t) {                                          // reject a partial block
            x = rng_next();                                       // redraw
            m = (__uint128_t)x * (__uint128_t)bound;               // recompute product
            l = (uint64_t)m;                                     // low half
        }
    }
    return (uint64_t)(m >> 64);                                  // high half is the answer
#else
    uint64_t cutoff = (0 - bound) % bound;                       // 2^64 mod bound
    uint64_t x;                                                   // raw draw
    do {                                                          // reject the short block
        x = rng_next();                                           // redraw
    } while (x < cutoff);                                         // partial block test
    return x % bound;                                             // unbiased modulo
#endif
}

// safely extracts a number from a value, returns false on type mismatch
static double get_number_safe(Value v, bool* ok) {
    if (IS_NUMBER(v)) {                                       // is number
        *ok = true;                                           // valid
        return AS_NUMBER(v);                                  // return value
    }
    *ok = false;                                              // invalid
    return 0.0;                                               // fallback
}

// returns a random integer in in, max] inclusive
static long long randint_range(long long min, long long max) {
    if (min > max) {                                          // out of order
        long long temp = min;                                 // swap
        min = max;
        max = temp;
    }
    // compute the range as unsigned so max - min + 1 cannot overflow
    unsigned long long range = (unsigned long long)max - (unsigned long long)min + 1ULL;
    return min + (long long)rng_below(range);                 // unbiased bounded draw
}

// generates a gamma-distributed random number (Marsaglia-Tsang method)
static double random_gamma(double shape) {
    if (shape < 1.0) {
        double u = rng_unit();                                       // uniform random
        if (u < 1e-10) u = 1e-10;                                   // avoid zero
        return random_gamma(shape + 1.0) * pow(u, 1.0 / shape);     // gamma + 1 method
    }
    double d = shape - 1.0 / 3.0;                                   // Marsaglia-Tsang d
    double c = 1.0 / sqrt(9.0 * d);                                 // Marsaglia-Tsang c
    while (1) {                                                     // acceptance-rejection loop
        double x, v;
        do {
            double u1 = rng_unit();                                 // uniform 1
            double u2 = rng_unit();                                 // uniform 2
            if (u1 < 1e-10) u1 = 1e-10;                             // avoid zero
            x = sqrt(-2.0 * log(u1)) * cos(2.0 * M_PI * u2);        // normal sample
            v = 1.0 + c * x;                                        // transformed value
        } while (v <= 0.0);                                         // ensure positive
        v = v * v * v;                                              // cube
        double u = rng_unit();                                      // acceptance check
        if (u < 1e-10) u = 1e-10;                                   // avoid zero
        if (u < 1.0 - 0.0331 * x * x * x * x)                       // quick accept
            return d * v;
        if (log(u) < 0.5 * x * x + d * (1.0 - v + log(v)))         // slow accept
            return d * v;
    }
}

// dispatcher for random number generation built-in functions
bool random_call_builtin(VM* vm, const char* name, int arg_count, Value* args, Value* result) {
    (void)vm;                                                              // suppress unused parameter warning
    rng_ensure();                                                          // lazy seed this thread's stream, no lock

    if (strcmp(name, "random.float") == 0) {                              // uniform [0,1)
        if (arg_count != 0) { *result = MAKE_NONE(); return true; }        // no args expected
        *result = MAKE_NUMBER(rng_unit());                                // random in [0,1)
        return true;                                                       // builtin handled
    }

    if (strcmp(name, "random.integer") == 0) {                            // random integer in range
        if (arg_count != 2) { *result = MAKE_NONE(); return true; }       // need 2 args
        bool ok1, ok2;                                                    // validity flags
        double a = get_number_safe(args[0], &ok1);                        // get min
        double b = get_number_safe(args[1], &ok2);                        // get max
        if (!ok1 || !ok2) { *result = MAKE_NONE(); return true; }        // invalid numbers
        // reject nan/inf (short-circuits) and out-of-range or non-whole values before the cast
        if (!(a >= -9007199254740992.0 && a <= 9007199254740992.0) ||
            !(b >= -9007199254740992.0 && b <= 9007199254740992.0) ||
            a != (double)(long long)a ||
            b != (double)(long long)b) {
            *result = MAKE_NONE();                                        // invalid argument range
            return true;
        }
        *result = MAKE_NUMBER((double)randint_range((long long)a, (long long)b));
        return true;                                                      // builtin handled
    }

    if (strcmp(name, "random.choice") == 0) {                             // pick random element
        if (arg_count != 1 || !IS_TABLE(args[0])) { *result = MAKE_NONE(); return true; }  // validate table
        Table* t = AS_TABLE(args[0]);                                     // unwrap table
        int size = table_size(t);                                         // table size
        if (size == 0) { *result = MAKE_NONE(); return true; }           // empty table
        int count;                                                        // key count
        Value* keys = table_keys(t, &count);                              // get all keys
        if (!keys || count == 0) { *result = MAKE_NONE(); return true; } // no keys
        int idx = (int)rng_below((uint64_t)count);                        // random index
        Value val;                                                        // value storage
        if (table_get(t, keys[idx], &val)) {                              // get random value
            *result = val;                                                // return value
        } else {
            *result = MAKE_NONE();                                        // not found
        }
        for(int i=0; i<count; i++) value_decref(keys[i]);                 // release keys
        free(keys);                                                       // free key array
        return true;                                                      // builtin handled
    }

    if (strcmp(name, "random.shuffle") == 0) {                            // shuffle table in place
        if (arg_count != 1 || !IS_TABLE(args[0])) { *result = MAKE_NONE(); return true; } // validate table
        Table* t = AS_TABLE(args[0]);                           // unwrap table
        int size = table_size(t);                               // table size
        if (size <= 1) { *result = MAKE_NONE(); return true; }  // nothing to shuffle
        Value vi, vj;                                           // value buffers
        for (int i = size; i > 1; i--) {                        // Fisher-Yates shuffle
            int j = (int)rng_below((uint64_t)i) + 1;             // random index
            Value ki = MAKE_NUMBER((double)i);                  // key i
            Value kj = MAKE_NUMBER((double)j);                  // key j
            bool got_i = table_get(t, ki, &vi);                 // get value at i
            bool got_j = table_get(t, kj, &vj);                 // get value at j
            if (got_i && got_j) {                               // both exist
                table_set(t, ki, vj);                           // swap
                table_set(t, kj, vi);                           // swap
                value_decref(vi);                               // release old i
                value_decref(vj);                               // release old j
            } else if (got_i) {                                 // only i exists
                table_set(t, kj, vi);                           // move i to j
                table_remove(t, ki);                            // remove i
                value_decref(vi);                               // release value
            } else if (got_j) {                                 // only j exists
                table_set(t, ki, vj);                           // move j to i
                table_remove(t, kj);                            // remove j
                value_decref(vj);                               // release value
            }
            value_decref(ki);                                   // release key i
            value_decref(kj);                                   // release key j
        }
        *result = MAKE_NONE();                                  // return none
        return true;                                            // builtin handled
    }

    if (strcmp(name, "random.sample") == 0) {                                   // sample without replacement
        if (arg_count != 2 || !IS_TABLE(args[0]) || !IS_NUMBER(args[1])) {       // validate args
            *result = MAKE_NONE(); return true;
        }
        double k_d = AS_NUMBER(args[1]);                                        // raw sample size
        if (!(k_d >= 0 && k_d <= 2147483647.0) || k_d != (double)(long long)k_d) {  // reject nan/inf/out-of-range/non-whole
            *result = MAKE_NONE();
            return true;
        }
        Table* src = AS_TABLE(args[0]);                                         // source table
        int k = (int)k_d;                                                       // sample size
        int size = table_size(src);                                             // table size
        if (k > size) { *result = MAKE_NONE(); return true; }                   // invalid sample size
        if (k == 0) { *result = MAKE_TABLE(table_create(8)); return true; }     // empty sample
        int count;                                                              // key count
        Value* keys = table_keys(src, &count);                                 // get all keys
        if (!keys) { *result = MAKE_NONE(); return true; }                     // no keys
        Table* res_table = table_create(k);                                    // result table
        int* indices = (int*)malloc(sizeof(int) * count);                       // index array
        for (int i = 0; i < count; i++) indices[i] = i;                         // initialize indices
        for (int i = 0; i < k; i++) {                                           // select k random
            int j = i + (int)rng_below((uint64_t)(count - i));                  // random index
            int temp = indices[i]; indices[i] = indices[j]; indices[j] = temp;  // swap
            Value val;                                                          // value storage
            if (table_get(src, keys[indices[i]], &val)) {                       // get value
                Value res_key = MAKE_NUMBER((double)(i + 1));                   // result key
                table_set(res_table, res_key, val);                             // store value
                value_decref(res_key);                                          // release key
                value_decref(val);                                              // release value
            }
        }
        free(indices);                                               // free index array
        for(int i=0; i<count; i++) value_decref(keys[i]);            // free key array
        free(keys);                                                  // free key array
        *result = MAKE_TABLE(res_table);                             // return result
        return true;                                                 // builtin handled
    }

    if (strcmp(name, "random.normal") == 0) {                         // normal distribution
        if (arg_count != 2) { *result = MAKE_NONE(); return true; }   // need 2 args
        bool ok1, ok2;                                               // validity flags
        double mu = get_number_safe(args[0], &ok1);                  // mean
        double sigma = get_number_safe(args[1], &ok2);               // standard deviation
        if (!ok1 || !ok2) { *result = MAKE_NONE(); return true; }    // invalid numbers
        double u1 = rng_unit();                                      // uniform 1
        double u2 = rng_unit();                                      // uniform 2
        if (u1 < 1e-10) u1 = 1e-10;                                  // avoid zero
        double z0 = sqrt(-2.0 * log(u1)) * cos(2.0 * M_PI * u2);     // box-muller
        *result = MAKE_NUMBER(mu + sigma * z0);                      // return normal
        return true;                                                 // builtin handled
    }

    if (strcmp(name, "random.seed") == 0) {                          // seed generator
        if (arg_count == 1 && IS_NUMBER(args[0])) {                  // seed provided
            double seed_d = AS_NUMBER(args[0]);                      // raw seed value
            if (!(seed_d == seed_d)) seed_d = 0;                     // NaN -> 0
            if (seed_d < 0) seed_d = -seed_d;                        // use magnitude
            if (seed_d > 9007199254740992.0) seed_d = 9007199254740992.0;  // clamp to 2^53
            rng_seed((uint64_t)seed_d);                              // seed this thread's stream
        } else {                                                     // no seed
            rng_seed((uint64_t)time(NULL));                          // seed from time
        }
        *result = MAKE_NONE();                                       // return none
        return true;                                                // builtin handled
    }

    if (strcmp(name, "random.triangular") == 0) {                                // triangular distribution
        double low = 0.0, high = 1.0, mode = 0.5;                                // defaults
        if (arg_count >= 1) {                                                    // low provided
            if (!IS_NUMBER(args[0])) { *result = MAKE_NONE(); return true; }    // validate
            low = AS_NUMBER(args[0]);                                            // set low
        }
        if (arg_count >= 2) {                                                    // high provided
            if (!IS_NUMBER(args[1])) { *result = MAKE_NONE(); return true; }   // validate
            high = AS_NUMBER(args[1]);                                           // set high
        }
        if (arg_count >= 3) {                                                    // mode provided
            if (!IS_NUMBER(args[2])) { *result = MAKE_NONE(); return true; }    // validate
            mode = AS_NUMBER(args[2]);                                           // set mode
        }
        if (high == low) { *result = MAKE_NUMBER(low); return true; }          // degenerate case
        double u = rng_unit();                                                  // uniform
        double cdf_mode = (mode - low) / (high - low);                          // mode cdf
        double result_val;                                                      // result
        if (u < cdf_mode) {                                                     // left side
            result_val = low + sqrt(u * (high - low) * (mode - low));            // inverse cdf left
        } else {                                                                // right side
            result_val = high - sqrt((1.0 - u) * (high - low) * (high - mode));  // inverse cdf right
        }
        *result = MAKE_NUMBER(result_val);                        // return value
        return true;                                               // builtin handled
    }

    if (strcmp(name, "random.expovariate") == 0) {                   // exponential distribution
        if (arg_count != 1 || !IS_NUMBER(args[0])) { *result = MAKE_NONE(); return true; } // validate
        double lambd = AS_NUMBER(args[0]);                           // rate parameter
        if (lambd == 0.0) { *result = MAKE_NONE(); return true; }   // invalid rate
        double u = rng_unit();                                      // uniform
        if (u < 1e-10) u = 1e-10;                                   // avoid zero
        *result = MAKE_NUMBER(-log(u) / lambd);                    // inverse cdf
        return true;                                                // builtin handled
    }

    if (strcmp(name, "random.betavariate") == 0) {                   // beta distribution
        if (arg_count != 2) { *result = MAKE_NONE(); return true; } // need 2 args
        bool ok1, ok2;                                              // validity flags
        double alpha = get_number_safe(args[0], &ok1);              // alpha parameter
        double beta = get_number_safe(args[1], &ok2);               // beta parameter
        if (!ok1 || !ok2 || alpha <= 0.0 || beta <= 0.0) {          // invalid parameters
            *result = MAKE_NONE();
            return true;
        }
        double x = random_gamma(alpha);                             // gamma alpha
        double y = random_gamma(beta);                              // gamma beta
        if (x + y == 0.0) {                                         // both zero
            *result = MAKE_NONE();
            return true;
        }
        *result = MAKE_NUMBER(x / (x + y));                         // beta = gamma ratio
        return true;                                                // builtin handled
    }

    return false;                       // not a recognized builtin
}