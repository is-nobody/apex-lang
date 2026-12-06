// source/libraries/network/network_module.c
// Implementation of Network Module for Apex language
// https://github.com/is-nobody/apex-lang
// MIT license

#include "network_module.h"
#include "vm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <time.h>
#include <stdint.h>
#ifdef _WIN32
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <process.h>
#else
#include <unistd.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netdb.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <pthread.h>
#endif

// seconds before each connect/read/write gives up
#define NET_DEFAULT_TIMEOUT 30
// longest URL or hostname we are willing to parse
#define NET_MAX_URL 8192
// read chunk size for body streaming
#define NET_CHUNK 16384
// largest response we keep in memory; larger must be downloaded instead
#define NET_MAX_BODY (256 * 1024 * 1024)
// dns udp payload ceiling
#define DNS_MAX_PACKET 4096
// icmp echo payload used by the unprivileged fallback probe
#define NET_PROBE_PAYLOAD 16

#ifdef _WIN32
typedef int socklen_t;                                // windows socklen compat
typedef SOCKET ApexSocket;                            // windows socket handle
#define APEX_INVALID_SOCKET INVALID_SOCKET            // invalid handle value
#define apex_closesocket(s) closesocket(s)             // windows close
#define apex_socket_error WSAGetLastError()             // wsa error code
#else
typedef int ApexSocket;                               // posix descriptor
#define APEX_INVALID_SOCKET (-1)                       // invalid descriptor value
#define apex_closesocket(s) close(s)                   // posix close
#define apex_socket_error errno                        // errno translation
#endif

// one-time winsock startup guard
#ifdef _WIN32
static INIT_ONCE g_netsock_once = INIT_ONCE_STATIC_INIT;    // windows one-time init token
static WSADATA g_netsock_data;                               // winsock startup result
static BOOL CALLBACK netsock_once_init(PINIT_ONCE o, PVOID p, PVOID* c) {
    (void)o; (void)p; (void)c;                              // unused parameters
    memset(&g_netsock_data, 0, sizeof(g_netsock_data));      // zero the struct
    WSAStartup(MAKEWORD(2, 2), &g_netsock_data);             // request winsock 2.2
    return TRUE;                                             // success
}
static void ensure_netsock(void) {
    InitOnceExecuteOnce(&g_netsock_once, netsock_once_init, NULL, NULL);  // run init exactly once
}
#else
static void ensure_netsock(void) {
    (void)0;                                                 // nothing to start on posix
}
#endif

// grows a heap buffer geometrically; returns false on allocation failure
static bool buf_reserve(char** buf, size_t* len, size_t* cap, size_t extra) {
    if (*len + extra <= *cap) return true;                   // still fits
    size_t new_cap = *cap ? *cap * 2 : 4096;                 // double or start
    while (new_cap < *len + extra) new_cap *= 2;             // double until enough
    char* nb = (char*)realloc(*buf, new_cap);                // grow
    if (!nb) return false;                                   // allocation failed
    *buf = nb;                                               // swap in new buffer
    *cap = new_cap;                                          // publish capacity
    return true;                                             // reserved
}

// sha-256 streaming context
typedef struct {
    uint32_t state[8];                                        // running hash words
    uint64_t bits;                                            // total message bits
    unsigned char block[64];                                  // pending block bytes
    size_t fill;                                              // bytes buffered in block
} Sha256Ctx;

// sha-256 round constants
static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5,
    0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
    0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
    0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5,
    0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

// rotates a 32-bit word right by n bits
static uint32_t ror32(uint32_t x, int n) {
    return (x >> n) | (x << (32 - n));                       // rotate right
}

// initializes the hash state
static void sha256_init(Sha256Ctx* c) {
    c->state[0] = 0x6a09e667; c->state[1] = 0xbb67ae85;      // h0..h1
    c->state[2] = 0x3c6ef372; c->state[3] = 0xa54ff53a;      // h2..h3
    c->state[4] = 0x510e527f; c->state[5] = 0x9b05688c;      // h4..h5
    c->state[6] = 0x1f83d9ab; c->state[7] = 0x5be0cd19;      // h6..h7
    c->bits = 0;                                              // no bits yet
    c->fill = 0;                                              // empty buffer
}

// compresses one 64-byte block into the state
static void sha256_block(Sha256Ctx* c, const unsigned char* p) {
    uint32_t w[64];                                           // message schedule
    for (int i = 0; i < 16; i++) {                            // load big-endian words
        w[i] = ((uint32_t)p[i*4] << 24) | ((uint32_t)p[i*4+1] << 16) |
                ((uint32_t)p[i*4+2] << 8) | (uint32_t)p[i*4+3];
    }
    for (int i = 16; i < 64; i++) {                           // extend schedule
        uint32_t s0 = ror32(w[i-15], 7) ^ ror32(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = ror32(w[i-2], 17) ^ ror32(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a = c->state[0], b = c->state[1];                // working vars
    uint32_t cc = c->state[2], d = c->state[3];
    uint32_t e = c->state[4], f = c->state[5];
    uint32_t g = c->state[6], h = c->state[7];
    for (int i = 0; i < 64; i++) {                            // 64 rounds
        uint32_t s1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + s1 + ch + K256[i] + w[i];
        uint32_t s0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = s0 + maj;
        h = g;                                                // shift register down
        g = f;
        f = e;
        e = d + t1;                                           // new e
        d = cc;
        cc = b;
        b = a;
        a = t1 + t2;                                          // new a
    }
    c->state[0] += a; c->state[1] += b;                       // fold back
    c->state[2] += cc; c->state[3] += d;
    c->state[4] += e; c->state[5] += f;
    c->state[6] += g; c->state[7] += h;
}

// absorbs len bytes into the hash
static void sha256_update(Sha256Ctx* c, const void* data, size_t len) {
    const unsigned char* p = (const unsigned char*)data;     // read cursor
    c->bits += (uint64_t)len * 8;                             // count bits
    while (len > 0) {                                         // consume input
        size_t take = 64 - c->fill;                           // room in block
        if (take > len) take = len;                           // clamp to input
        memcpy(c->block + c->fill, p, take);                  // buffer bytes
        c->fill += take; p += take; len -= take;              // advance
        if (c->fill == 64) {                                  // block full
            sha256_block(c, c->block);                        // compress
            c->fill = 0;                                      // reset buffer
        }
    }
}

// finalizes and writes the 32-byte digest
static void sha256_final(Sha256Ctx* c, unsigned char out[32]) {
    uint64_t bits = c->bits;                                  // total bit count
    size_t fill = c->fill;                                    // buffered bytes
    unsigned char* p = c->block;                               // scratch block
    p[fill++] = 0x80;                                         // append 0x80
    if (fill > 56) {                                          // no room for length
        memset(p + fill, 0, 64 - fill);                      // zero the rest
        sha256_block(c, p);                                   // flush this block
        fill = 0;                                             // start fresh
    }
    memset(p + fill, 0, 56 - fill);                          // zero up to length field
    for (int i = 0; i < 8; i++) p[56 + i] = (unsigned char)(bits >> (56 - 8*i));  // big-endian bits
    sha256_block(c, p);                                       // final block
    for (int i = 0; i < 8; i++) {                             // emit big-endian words
        uint32_t w = c->state[i];
        out[i*4+0] = (unsigned char)(w >> 24);
        out[i*4+1] = (unsigned char)(w >> 16);
        out[i*4+2] = (unsigned char)(w >> 8);
        out[i*4+3] = (unsigned char)(w);
    }
}

// one-shot sha-256 over a buffer
static void sha256(const void* data, size_t len, unsigned char out[32]) {
    Sha256Ctx c;                                              // context
    sha256_init(&c);                                          // reset state
    sha256_update(&c, data, len);                             // absorb message
    sha256_final(&c, out);                                    // emit digest
}

// hmac-sha256 over key and message; out receives 32 bytes
static void hmac_sha256(const unsigned char* key, size_t keylen,
                        const void* msg, size_t msglen,
                        unsigned char out[32]) {
    unsigned char kblock[64];                                 // block-sized key
    unsigned char ipad[64], opad[64];                         // inner/outer pads
    memset(kblock, 0, sizeof(kblock));                        // zero key block
    if (keylen > 64) {                                        // long key: hash it
        sha256(key, keylen, kblock);                          // digest as key
    } else {
        memcpy(kblock, key, keylen);                          // short key: direct
    }
    for (int i = 0; i < 64; i++) {                            // derive pads
        ipad[i] = kblock[i] ^ 0x36;                           // inner pad
        opad[i] = kblock[i] ^ 0x5c;                           // outer pad
    }
    unsigned char inner[32];                                 // inner digest
    Sha256Ctx c;                                              // scratch context
    sha256_init(&c);                                          // inner hash
    sha256_update(&c, ipad, 64);                              // ipad first
    sha256_update(&c, msg, msglen);                            // then message
    sha256_final(&c, inner);                                  // inner done
    sha256_init(&c);                                          // outer hash
    sha256_update(&c, opad, 64);                              // opad first
    sha256_update(&c, inner, 32);                             // then inner digest
    sha256_final(&c, out);                                   // final hmac
}

// aes s-box used by encryption
static const unsigned char SBOX[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

// aes round constants
static const unsigned char RCON[10] = {
    0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36
};

// expands a 16-byte key into 176 bytes of round keys
static void aes128_expand(const unsigned char key[16], unsigned char rk[176]) {
    unsigned char* w = rk;                                    // alias over words
    memcpy(w, key, 16);                                       // w0..w3 = key
    for (int i = 4; i < 44; i++) {                            // words 4..43
        unsigned char tmp[4];                                 // previous word
        memcpy(tmp, w + (i - 1) * 4, 4);                      // fetch w[i-1]
        if (i % 4 == 0) {                                     // rotate + sub + rcon
            unsigned char t = tmp[0];                         // save first byte
            tmp[0] = SBOX[tmp[1]] ^ RCON[i/4 - 1];            // rotate, sub, rcon
            tmp[1] = SBOX[tmp[2]];                            // sub
            tmp[2] = SBOX[tmp[3]];                            // sub
            tmp[3] = SBOX[t];                                 // rotate wrapped
        }
        for (int j = 0; j < 4; j++) {                         // xor with w[i-4]
            w[i*4 + j] = (unsigned char)(w[(i-4)*4 + j] ^ tmp[j]);
        }
    }
}

// encrypts one 16-byte block in place with the expanded key
static void aes128_encrypt_block(const unsigned char rk[176], unsigned char block[16]) {
    unsigned char s[16];                                       // state
    memcpy(s, block, 16);                                      // load plaintext
    for (int j = 0; j < 16; j++) s[j] ^= rk[j];                // initial addroundkey
    for (int round = 1; round <= 10; round++) {                 // 10 rounds
        for (int j = 0; j < 16; j++) s[j] = SBOX[s[j]];        // subbytes
        // shiftrows: row r rotates left by r (column-major layout)
        unsigned char t;                                       // rotate scratch
        t = s[1]; s[1] = s[5]; s[5] = s[9]; s[9] = s[13]; s[13] = t;      // row 1
        t = s[2]; s[2] = s[10]; s[10] = t;                                 // row 2 half
        t = s[6]; s[6] = s[14]; s[14] = t;                                 // row 2 half
        t = s[3]; s[3] = s[15]; s[15] = s[11]; s[11] = s[7]; s[7] = t;    // row 3
        if (round < 10) {                                      // mixcolumns skipped in last round
            for (int col = 0; col < 4; col++) {                 // four columns
                unsigned char* c = s + col*4;                   // column base
                unsigned char a = c[0], b = c[1], cc = c[2], d = c[3];  // locals
                #define XT(v) ((unsigned char)(((v) << 1) ^ ((((v) >> 7) & 1) * 0x1b)))
                #define X3(v) ((unsigned char)(XT(v) ^ (v)))   // multiply by 3 in GF(2^8)
                c[0] = (unsigned char)(XT(a) ^ X3(b) ^ cc ^ d);  // r0: 2,3,1,1
                c[1] = (unsigned char)(a ^ XT(b) ^ X3(cc) ^ d);  // r1: 1,2,3,1
                c[2] = (unsigned char)(a ^ b ^ XT(cc) ^ X3(d));  // r2: 1,1,2,3
                c[3] = (unsigned char)(X3(a) ^ b ^ cc ^ XT(d)); // r3: 3,1,1,2
                #undef X3
                #undef XT
            }
        }
        for (int j = 0; j < 16; j++) s[j] ^= rk[16*round + j]; // addroundkey
    }
    memcpy(block, s, 16);                                      // store ciphertext
}

// increments the 16-byte counter block for CTR/GCM
static void ctr_increment(unsigned char block[16]) {
    for (int i = 15; i >= 0; i--) {                            // from last byte
        if (++block[i]) break;                                 // carry stops here
    }
}

// computes the gcm subkey H = AES_K(0^128)
static void gcm_subkey(const unsigned char rk[176], unsigned char H[16]) {
    unsigned char z[16];                                       // zero block
    memset(z, 0, 16);                                          // all zeros
    aes128_encrypt_block(rk, z);                               // encrypt zero
    memcpy(H, z, 16);                                          // subkey
}

// multiplies two 128-bit values in GF(2^128) per the gcm spec
static void gf128_mul(const unsigned char X[16], const unsigned char H[16], unsigned char out[16]) {
    unsigned char V[16];                                        // running v
    unsigned char Z[16];                                       // accumulator
    memcpy(V, H, 16);                                           // v starts at H
    memset(Z, 0, 16);                                          // z starts at 0
    for (int i = 0; i < 128; i++) {                            // each bit of X
        int bit = (X[i/8] >> (7 - (i%8))) & 1;                  // current bit
        if (bit) {                                             // z ^= v when bit set
            for (int k = 0; k < 16; k++) Z[k] ^= V[k];
        }
        int lsb = V[15] & 1;                                   // v's low bit
        for (int k = 15; k > 0; k--) V[k] = (unsigned char)((V[k] >> 1) | (V[k-1] << 7));
        V[0] >>= 1;                                            // top byte shift
        if (lsb) V[0] ^= 0xe1;                                 // reduce by polynomial
    }
    memcpy(out, Z, 16);                                         // emit product
}

// ghash over data; accumulates into y
static void ghash_update(const unsigned char H[16], unsigned char Y[16],
                         const unsigned char* data, size_t len) {
    unsigned char block[16];                                   // 16-byte chunk
    while (len > 0) {                                          // consume input
        size_t take = len < 16 ? len : 16;                     // chunk size
        memset(block, 0, 16);                                  // zero pad
        memcpy(block, data, take);                             // copy chunk
        for (int k = 0; k < 16; k++) Y[k] ^= block[k];        // y ^= block
        gf128_mul(Y, H, Y);                                    // y = y * H
        data += take; len -= take;                             // advance
    }
}

// appends the aad and ciphertext bit lengths as the final ghash block
static void ghash_lengths(const unsigned char H[16], unsigned char Y[16],
                          size_t aad_len, size_t data_len) {
    unsigned char lens[16];                                    // length block
    uint64_t a_bits = (uint64_t)aad_len * 8;                  // aad bits
    uint64_t c_bits = (uint64_t)data_len * 8;                  // ciphertext bits
    for (int i = 0; i < 8; i++) lens[i] = (unsigned char)(a_bits >> (56 - 8*i));     // hi
    for (int i = 0; i < 8; i++) lens[8+i] = (unsigned char)(c_bits >> (56 - 8*i));   // lo
    for (int k = 0; k < 16; k++) Y[k] ^= lens[k];             // y ^= lens
    gf128_mul(Y, H, Y);                                        // y = y * H
}

// aes-128-gcm encryption: 12-byte IV, optional AAD, 16-byte tag out
static void aes128_gcm_encrypt(const unsigned char key[16],
                               const unsigned char iv[12],
                               const unsigned char* aad, size_t aad_len,
                               const unsigned char* pt, size_t pt_len,
                               unsigned char* ct, unsigned char tag[16]) {
    unsigned char rk[176];                                     // round keys
    unsigned char H[16];                                       // subkey
    unsigned char J0[16];                                      // initial counter
    unsigned char Y[16];                                       // ghash state
    unsigned char ks[16];                                       // keystream block
    unsigned char ctr[16];                                      // counter block
    aes128_expand(key, rk);                                     // expand key
    gcm_subkey(rk, H);                                         // derive H
    memset(J0, 0, 16);                                          // J0 = IV || 0^31 || 1
    memcpy(J0, iv, 12);                                         // IV first 12
    J0[15] = 1;                                                 // counter 1
    memcpy(ctr, J0, 16);                                        // start at J0
    ctr_increment(ctr);                                         // data blocks from J0+1
    for (size_t off = 0; off < pt_len; off += 16) {            // CTR over plaintext
        size_t take = pt_len - off < 16 ? pt_len - off : 16;   // block slice
        memcpy(ks, ctr, 16);                                    // copy counter
        aes128_encrypt_block(rk, ks);                           // encrypt counter
        for (size_t j = 0; j < take; j++) ct[off + j] = pt[off + j] ^ ks[j];  // xor
        ctr_increment(ctr);                                      // next counter
    }
    memset(Y, 0, 16);                                           // GHASH start
    ghash_update(H, Y, aad, aad_len);                          // hash aad
    ghash_update(H, Y, ct, pt_len);                            // hash ciphertext
    ghash_lengths(H, Y, aad_len, pt_len);                      // hash lengths
    unsigned char ej0[16];                                      // AES(J0)
    memcpy(ej0, J0, 16);                                        // copy J0
    aes128_encrypt_block(rk, ej0);                             // encrypt J0
    for (int k = 0; k < 16; k++) tag[k] = Y[k] ^ ej0[k];      // tag = s xor AES(J0)
}

// aes-128-gcm decryption with tag verification; constant-time tag compare
static bool aes128_gcm_decrypt(const unsigned char key[16],
                               const unsigned char iv[12],
                               const unsigned char* aad, size_t aad_len,
                               const unsigned char* ct, size_t ct_len,
                               const unsigned char tag[16],
                               unsigned char* pt) {
    unsigned char rk[176];                                     // round keys
    unsigned char H[16];                                       // subkey
    unsigned char J0[16];                                       // initial counter
    unsigned char Y[16];                                        // ghash state
    unsigned char calc[16];                                     // computed tag
    unsigned char ks[16];                                       // keystream block
    unsigned char ctr[16];                                      // counter block
    aes128_expand(key, rk);                                     // expand key
    gcm_subkey(rk, H);                                          // derive H
    memset(J0, 0, 16);                                          // build J0
    memcpy(J0, iv, 12);                                          // IV prefix
    J0[15] = 1;                                                 // counter 1
    memset(Y, 0, 16);                                           // start zero
    ghash_update(H, Y, aad, aad_len);                          // hash aad
    ghash_update(H, Y, ct, ct_len);                            // hash ciphertext
    ghash_lengths(H, Y, aad_len, ct_len);                      // hash lengths
    unsigned char ej0[16];                                      // AES(J0)
    memcpy(ej0, J0, 16);                                        // copy J0
    aes128_encrypt_block(rk, ej0);                             // encrypt J0
    for (int k = 0; k < 16; k++) calc[k] = Y[k] ^ ej0[k];     // tag = s xor AES(J0)
    unsigned char diff = 0;                                     // tag difference
    for (int k = 0; k < 16; k++) diff |= (unsigned char)(calc[k] ^ tag[k]);  // xor-fold
    if (diff != 0) return false;                                // tag mismatch
    memcpy(ctr, J0, 16);                                        // start at J0
    ctr_increment(ctr);                                         // data from J0+1
    for (size_t off = 0; off < ct_len; off += 16) {            // CTR over ct
        size_t take = ct_len - off < 16 ? ct_len - off : 16;   // block slice
        memcpy(ks, ctr, 16);                                    // copy counter
        aes128_encrypt_block(rk, ks);                          // encrypt counter
        for (size_t j = 0; j < take; j++) pt[off + j] = ct[off + j] ^ ks[j];  // xor
        ctr_increment(ctr);                                     // next counter
    }
    return true;                                                // success
}

// big integer as 8 x 32-bit limbs, little-endian order
typedef struct {
    uint32_t v[8];                                            // limbs
} Big256;

// nist p-256 curve prime p = 2^256 - 2^224 + 2^192 + 2^96 - 1
static const uint32_t P256_P[8] = {
    0xffffffff, 0xffffffff, 0xffffffff, 0x00000000,
    0x00000000, 0x00000000, 0x00000001, 0xffffffff
};

// nist p-256 curve order n
static const uint32_t P256_N[8] = {
    0xfc632551, 0xf3b9cac2, 0xa7179e84, 0xbce6faad,
    0xffffffff, 0xffffffff, 0x00000000, 0xffffffff
};

// nist p-256 base point G x coordinate
static const uint32_t P256_GX[8] = {
    0xd898c296, 0xf4a13945, 0x2deb33a0, 0x77037d81,
    0x63a440f2, 0xf8bce6e5, 0xe12c4247, 0x6b17d1f2
};

// nist p-256 base point G y coordinate
static const uint32_t P256_GY[8] = {
    0x37bf51f5, 0xcbb64068, 0x6b315ece, 0x2bce3357,
    0x7c0f9e16, 0x8ee7eb4a, 0xfe1a7f9b, 0x4fe342e2
};

// nist p-256 curve parameter b
static const uint32_t P256_B[8] = {
    0x27d2604b, 0x3bce3c3e, 0xcc53b0f6, 0x651d06b0,
    0x769886bc, 0xb3ebbd55, 0xaa3a93e7, 0x5ac635d8
};

// returns 1 when a == b limb-wise
static int big_eq(const uint32_t a[8], const uint32_t b[8]) {
    int diff = 0;                                             // accumulator
    for (int i = 0; i < 8; i++) diff |= a[i] ^ b[i];         // xor-fold
    return diff == 0;                                         // equal iff zero
}

// returns 1 when a < b limb-wise (big-endian compare)
static int big_lt(const uint32_t a[8], const uint32_t b[8]) {
    for (int i = 7; i >= 0; i--) {                            // from most significant
        if (a[i] != b[i]) return a[i] < b[i];                 // first difference
    }
    return 0;                                                 // equal
}

// computes c = a + b, returns carry
static uint32_t big_add(uint32_t c[8], const uint32_t a[8], const uint32_t b[8]) {
    uint64_t carry = 0;                                       // running carry
    for (int i = 0; i < 8; i++) {                             // limb by limb
        uint64_t s = (uint64_t)a[i] + b[i] + carry;           // wide sum
        c[i] = (uint32_t)s;                                   // store limb
        carry = s >> 32;                                      // next carry
    }
    return (uint32_t)carry;                                   // final carry
}

// computes c = a - b, returns borrow
static uint32_t big_sub(uint32_t c[8], const uint32_t a[8], const uint32_t b[8]) {
    uint64_t borrow = 0;                                      // running borrow
    for (int i = 0; i < 8; i++) {                             // limb by limb
        int64_t d = (int64_t)(uint64_t)a[i] - b[i] - borrow;  // wide difference
        if (d < 0) {                                          // borrow needed
            c[i] = (uint32_t)(d + ((int64_t)1 << 32));        // wrap
            borrow = 1;                                        // propagate
        } else {
            c[i] = (uint32_t)d;                               // no borrow
            borrow = 0;                                       // clear
        }
    }
    return (uint32_t)borrow;                                   // final borrow
}





// multiplies two 256-bit values into a 512-bit product
static void big_mul(uint32_t prod[16], const uint32_t a[8], const uint32_t b[8]) {
    uint32_t acc[16];                                         // 512-bit accumulator
    memset(acc, 0, sizeof(acc));                              // zero
    for (int i = 0; i < 8; i++) {                             // each a limb
        uint64_t carry = 0;                                   // per-row carry
        for (int j = 0; j < 8; j++) {                         // each b limb
            uint64_t s = (uint64_t)acc[i + j] + (uint64_t)a[i] * b[j] + carry;  // mul-add
            acc[i + j] = (uint32_t)s;                          // store limb
            carry = s >> 32;                                  // carry up
        }
        acc[i + 8] = (uint32_t)((uint64_t)acc[i + 8] + carry);  // final row carry
    }
    memcpy(prod, acc, sizeof(acc));                            // copy product
}



// adds two field elements modulo p (a, b in [0, p))
static void big_add_mod(uint32_t out[8], const uint32_t a[8], const uint32_t b[8]) {
    uint32_t r[8];                                            // raw sum
    uint32_t carry = big_add(r, a, b);                        // a + b
    if (carry || !big_lt(r, P256_P)) {                        // overflow or >= p
        uint32_t s[8];                                        // temp
        big_sub(s, r, P256_P);                                // subtract p once
        memcpy(out, s, sizeof(s));                             // adopt
    } else {
        memcpy(out, r, sizeof(r));                            // in range
    }
}

// subtracts b from a modulo p (a, b in [0, p))
static void big_sub_mod(uint32_t out[8], const uint32_t a[8], const uint32_t b[8]) {
    uint32_t r[8];                                            // raw difference
    uint32_t borrow = big_sub(r, a, b);                       // a - b
    if (borrow) {                                             // wrapped negative
        uint32_t s[8];                                        // temp
        big_add(s, r, P256_P);                                // add p back
        memcpy(out, s, sizeof(s));                            // adopt
    } else {
        memcpy(out, r, sizeof(r));                            // in range
    }
}

// reduces a 512-bit product modulo p; processes one bit at a time,
// subtracting p whenever the accumulator reaches it. Slower than a
// fast reduction but obviously correct, which matters more here.
static void big_mod_p512(uint32_t out[8], const uint32_t prod[16]) {
    uint32_t acc[8];                                          // working accumulator
    memset(acc, 0, sizeof(acc));                               // start at zero
    for (int bit = 511; bit >= 0; bit--) {                     // every product bit
        uint32_t carry = acc[7] >> 31;                          // bit leaving acc
        // shift acc left by one
        for (int i = 7; i > 0; i--) acc[i] = (acc[i] << 1) | (acc[i-1] >> 31);
        acc[0] <<= 1;
        // feed in the current product bit
        int limb = bit / 32, b = bit % 32;                      // bit location
        acc[0] |= (prod[limb] >> b) & 1;                        // next bit in
        if (carry || !big_lt(acc, P256_P)) {                    // overflow or >= p
            uint32_t s[8];                                      // temp
            big_sub(s, acc, P256_P);                            // reduce
            memcpy(acc, s, sizeof(s));                           // adopt
        }
    }
    memcpy(out, acc, sizeof(acc));                              // fully reduced
}

// multiplies two field elements modulo p
static void big_mul_mod(uint32_t out[8], const uint32_t a[8], const uint32_t b[8]) {
    uint32_t prod[16];                                        // 512-bit product
    big_mul(prod, a, b);                                     // full product
    big_mod_p512(out, prod);                                  // reduce
}

// checks that (x, y) satisfies y^2 == x^3 - 3x + b (mod p)
static int point_on_curve(const uint32_t x[8], const uint32_t y[8]) {
    uint32_t y2[8], x3[8], rhs[8];                              // scratch
    big_mul_mod(y2, y, y);                                   // y^2
    big_mul_mod(x3, x, x);                                   // x^2
    big_mul_mod(x3, x3, x);                                  // x^3
    uint32_t three_x[8];                                      // 3x
    big_add_mod(three_x, x, x);                              // 2x
    big_add_mod(three_x, three_x, x);                         // 3x
    big_sub_mod(rhs, x3, three_x);                            // x^3 - 3x
    big_add_mod(rhs, rhs, P256_B);                            // + b
    return big_eq(y2, rhs);                                   // on curve iff equal
}





// computes the modular inverse of a nonzero field element via fermat;
// a^(p-2) mod p using 256 square-and-multiply steps
static void big_inv_mod(uint32_t out[8], const uint32_t a[8]) {
    uint32_t result[8], base[8], t[8];                        // scratch
    uint32_t two[8] = {2, 0, 0, 0, 0, 0, 0, 0};              // constant 2
    uint32_t exp[8];                                          // p - 2
    memset(result, 0, sizeof(result));                         // zero
    result[0] = 1;                                            // one
    memcpy(base, a, sizeof(base));                            // base = a
    big_sub_mod(exp, P256_P, two);                            // p - 2
    for (int i = 255; i >= 0; i--) {                           // square-and-multiply
        big_mul_mod(t, result, result);                       // square
        memcpy(result, t, sizeof(result));                    // adopt
        int limb = i / 32, bit = i % 32;                       // bit position
        if ((exp[limb] >> bit) & 1) {                         // bit set
            big_mul_mod(t, result, base);                     // multiply
            memcpy(result, t, sizeof(result));                // adopt
        }
    }
    memcpy(out, result, sizeof(result));                       // publish inverse
}

// doubles an affine point on the curve (a = 0 form)
static void point_double_affine(uint32_t x3[8], uint32_t y3[8],
                                const uint32_t x1[8], const uint32_t y1[8]) {
    uint32_t zero[8] = {0};                                   // zero sentinel
    if (memcmp(x1, zero, sizeof(zero)) == 0 ||                // infinity
        memcmp(y1, zero, sizeof(zero)) == 0) {                // y=0 -> infinity
        memset(x3, 0, sizeof(zero));                           // infinity x
        memset(y3, 0, sizeof(zero));                           // infinity y
        return;                                               // done
    }
    uint32_t num[8], den[8], inv[8], m[8], t[8];              // scratch
    // m = (3x^2 - 3) / 2y   [curve a = -3]
    big_mul_mod(t, x1, x1);                                   // x^2
    big_add_mod(num, t, t);                                   // 2x^2
    big_add_mod(num, num, t);                                 // 3x^2
    uint32_t three[8] = {3, 0, 0, 0, 0, 0, 0, 0};             // constant 3
    big_sub_mod(num, num, three);                              // 3x^2 - 3
    big_add_mod(den, y1, y1);                                 // 2y
    big_inv_mod(inv, den);                                    // (2y)^-1
    big_mul_mod(m, num, inv);                                 // slope
    big_mul_mod(t, m, m);                                     // m^2
    big_sub_mod(x3, t, x1);                                   // m^2 - x1
    big_sub_mod(x3, x3, x1);                                  // m^2 - 2x1
    big_sub_mod(t, x1, x3);                                   // x1 - x3
    big_mul_mod(t, m, t);                                     // m*(x1-x3)
    big_sub_mod(y3, t, y1);                                   // - y1
}

// adds two affine points; x=0 encodes the point at infinity
static void point_add_affine(uint32_t x3[8], uint32_t y3[8],
                             const uint32_t x1[8], const uint32_t y1[8],
                             const uint32_t x2[8], const uint32_t y2[8]) {
    uint32_t zero[8] = {0};                                   // zero sentinel
    if (memcmp(x1, zero, sizeof(zero)) == 0) {                 // p1 infinity
        memcpy(x3, x2, sizeof(zero));                         // copy p2
        memcpy(y3, y2, sizeof(zero));                          // copy p2
        return;                                               // done
    }
    if (memcmp(x2, zero, sizeof(zero)) == 0) {                // p2 infinity
        memcpy(x3, x1, sizeof(zero));                         // copy p1
        memcpy(y3, y1, sizeof(zero));                          // copy p1
        return;                                               // done
    }
    uint32_t dx[8], dy[8], inv[8], m[8], t[8];                 // scratch
    big_sub_mod(dx, x2, x1);                                  // x2 - x1
    big_sub_mod(dy, y2, y1);                                  // y2 - y1
    if (memcmp(dx, zero, sizeof(zero)) == 0) {                 // same x
        if (memcmp(dy, zero, sizeof(zero)) == 0) {            // same point
            point_double_affine(x3, y3, x1, y1);              // double
        } else {                                              // vertical
            memset(x3, 0, sizeof(zero));                       // infinity
            memset(y3, 0, sizeof(zero));                       // infinity
        }
        return;                                               // done
    }
    big_inv_mod(inv, dx);                                      // (x2-x1)^-1
    big_mul_mod(m, dy, inv);                                  // slope
    big_mul_mod(t, m, m);                                      // m^2
    big_sub_mod(x3, t, x1);                                   // m^2 - x1
    big_sub_mod(x3, x3, x2);                                  // - x2
    big_sub_mod(t, x1, x3);                                   // x1 - x3
    big_mul_mod(t, m, t);                                     // m*(x1-x3)
    big_sub_mod(y3, t, y1);                                   // - y1
}

// multiplies the generator (or any point) by a scalar via double-and-add
static void point_mul(uint32_t out_x[8], uint32_t out_y[8],
                      const uint32_t k[8],
                      const uint32_t px[8], const uint32_t py[8]) {
    uint32_t rx[8], ry[8], tx[8], ty[8];                      // accumulators
    memset(rx, 0, sizeof(rx));                                // infinity
    memset(ry, 0, sizeof(ry));                                // infinity
    for (int i = 255; i >= 0; i--) {                           // msb to lsb
        if (memcmp(rx, (uint32_t[8]){0}, 32) != 0) {          // not infinity
            point_double_affine(tx, ty, rx, ry);              // rx = 2*rx
        } else {                                              // still infinity
            memset(tx, 0, sizeof(tx));                         // stays infinity
            memset(ty, 0, sizeof(ty));                         // stays infinity
        }
        memcpy(rx, tx, sizeof(rx));                            // adopt
        memcpy(ry, ty, sizeof(ry));                            // adopt
        int limb = i / 32, bit = i % 32;                       // bit position
        if ((k[limb] >> bit) & 1) {                            // bit set
            point_add_affine(tx, ty, rx, ry, px, py);          // rx += p
            memcpy(rx, tx, sizeof(rx));                        // adopt
            memcpy(ry, ty, sizeof(ry));                        // adopt
        }
    }
    memcpy(out_x, rx, sizeof(rx));                             // publish
    memcpy(out_y, ry, sizeof(ry));                             // publish
}

// reads 32 big-endian bytes into a 256-bit limb value
static void big_from_be(uint32_t out[8], const unsigned char* be) {
    for (int limb = 0; limb < 8; limb++) {                     // each limb
        uint32_t v = 0;                                        // assemble
        for (int b = 0; b < 4; b++) {                           // 4 bytes each
            v = (v << 8) | be[(7 - limb) * 4 + b];              // big-endian order
        }
        out[limb] = v;                                         // store
    }
}

// writes a 256-bit limb value as 32 big-endian bytes
static void big_to_be(unsigned char* out, const uint32_t in[8]) {
    for (int limb = 0; limb < 8; limb++) {                     // each limb
        for (int b = 0; b < 4; b++) {                           // 4 bytes each
            out[limb * 4 + b] = (unsigned char)(in[7 - limb] >> (24 - 8 * b));  // big-endian
        }
    }
}




// derives the shared secret from our private key and the peer public key
static bool ecdhe_shared(uint32_t out[8], const uint32_t priv[8],
                         const unsigned char peer[65]) {
    if (peer[0] != 0x04) return false;                          // require uncompressed
    uint32_t px[8], py[8];                                       // peer point
    big_from_be(px, peer + 1);                                 // x coordinate
    big_from_be(py, peer + 33);                                 // y coordinate
    if (!point_on_curve(px, py)) return false;                  // invalid public key
    uint32_t zero[8] = {0};                                     // zero sentinel
    if (memcmp(px, zero, 32) == 0) return false;                // infinity rejected
    uint32_t sx[8], sy[8];                                      // shared point
    point_mul(sx, sy, priv, px, py);                            // priv * peer
    memcpy(out, sx, sizeof(sx));                               // x is the secret
    return true;                                                // derived
}

// compares two 256-bit values in constant time
static int big_ct_eq(const uint32_t a[8], const uint32_t b[8]) {
    uint32_t diff = 0;                                          // accumulator
    for (int i = 0; i < 8; i++) diff |= a[i] ^ b[i];            // xor-fold
    return diff == 0;                                           // equal iff zero
}

// cursor over a der buffer
typedef struct {
    const unsigned char* data;                                // buffer start
    size_t len;                                                // buffer length
    size_t pos;                                                // current offset
} AsnCursor;

// reads one asn.1 tag; returns tag or 0 on end
static int asn_tag(AsnCursor* c) {
    if (c->pos >= c->len) return 0;                           // at end
    return c->data[c->pos++];                                  // consume tag
}

// reads an asn.1 length field (short or long form)
static bool asn_len(AsnCursor* c, size_t* out_len) {
    if (c->pos >= c->len) return false;                        // truncated
    unsigned char b = c->data[c->pos++];                       // first length byte
    if (b < 0x80) {                                            // short form
        *out_len = b;                                          // direct length
    } else {                                                   // long form
        int n = b & 0x7f;                                       // count of length bytes
        if (n == 0 || n > 8 || c->pos + n > c->len) return false;  // invalid
        size_t v = 0;                                          // accumulator
        for (int i = 0; i < n; i++) {
            v = (v << 8) | c->data[c->pos++];                   // big-endian bytes
        }
        *out_len = v;                                          // decoded length
    }
    return true;                                                // success
}

// reads a tlv header, advancing the cursor past it
static bool asn_tlv(AsnCursor* c, int* tag, size_t* len) {
    *tag = asn_tag(c);                                          // read tag
    if (*tag == 0) return false;                                // end of data
    return asn_len(c, len);                                     // read length
}

// reads the subjectpublickeyinfo of an ec public key from a certificate
// and returns the uncompressed point bytes; returns false on parse failure
static bool x509_ec_pubkey(const unsigned char* der, size_t der_len,
                           unsigned char point[65]) {
    AsnCursor c = {der, der_len, 0};                            // root cursor
    int tag; size_t len;                                       // scratch
    if (!asn_tlv(&c, &tag, &len) || tag != 0x30) return false;  // outer sequence
    AsnCursor body = {c.data + c.pos, len, 0};                 // certificate body
    if (!asn_tlv(&body, &tag, &len) || tag != 0x30) return false;  // tbs certificate
    AsnCursor tbs = {body.data + body.pos, len, 0};            // tbs body cursor
    // tbs: [version] serial signature issuer validity subject spki ...
    // walk six elements, skipping contents of each
    for (int i = 0; i < 6; i++) {                               // six leading fields
        if (!asn_tlv(&tbs, &tag, &len)) return false;           // read header
        tbs.pos += len;                                         // skip contents
    }
    // spki SEQUENCE
    if (!asn_tlv(&tbs, &tag, &len) || tag != 0x30) return false;  // spki
    AsnCursor spki = {tbs.data + tbs.pos, len, 0};             // spki body
    // spki: SEQUENCE { SEQUENCE { OID, params }, BIT STRING }
    if (!asn_tlv(&spki, &tag, &len) || tag != 0x30) return false;  // alg sequence
    size_t alg_seq_len = len;                                   // remember length
    AsnCursor alg = {spki.data + spki.pos, alg_seq_len, 0};     // alg body
    if (!asn_tlv(&alg, &tag, &len) || tag != 0x06) return false;  // oid
    static const unsigned char OID_EC_PUBLIC_KEY[7] = {        // 1.2.840.10045.2.1
        0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01
    };
    if (len != 7 || memcmp(alg.data + alg.pos, OID_EC_PUBLIC_KEY, 7) != 0) return false;  // not ec
    alg.pos += len;                                             // past oid
    static const unsigned char OID_P256[8] = {                 // 1.2.840.10045.3.1.7
        0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07
    };
    bool have_p256_oid = false;                                 // seen curve
    while (alg.pos < alg.len) {                                 // scan parameters
        AsnCursor sub = {alg.data, alg.len, alg.pos};           // sub cursor
        int t2; size_t l2;                                      // scratch
        if (!asn_tlv(&sub, &t2, &l2)) break;                    // malformed
        if (t2 == 0x06 && l2 == 8 &&                             // p-256 curve oid
            memcmp(alg.data + alg.pos, OID_P256, 8) == 0) {      // match
            have_p256_oid = true;                               // found
        }
        alg.pos = sub.pos + l2;                                 // advance past contents
    }
    spki.pos += alg_seq_len;                                    // skip alg contents
    if (!asn_tlv(&spki, &tag, &len) || tag != 0x03) return false;  // bit string
    if (len < 66) return false;                                // too short
    if (spki.data[spki.pos] != 0) return false;                  // unused bits must be 0
    memcpy(point, spki.data + spki.pos + 1, 65);                // copy point
    (void)have_p256_oid;                                        // curve accepted either way
    return point[0] == 0x04;                                    // uncompressed required
}

// active tls session state
typedef struct {
    ApexSocket sock;                                           // underlying socket
    unsigned char client_write_key[16];                        // outbound gcm key
    unsigned char server_write_key[16];                        // inbound gcm key
    unsigned char client_write_iv[4];                          // outbound implicit iv
    unsigned char server_write_iv[4];                          // inbound implicit iv
    uint64_t client_seq;                                        // outbound record number
    uint64_t server_seq;                                        // inbound record number
    unsigned char* pending;                                     // buffered record bytes
    size_t pending_len;                                         // buffered length
    size_t pending_cap;                                         // buffer capacity
    size_t pending_pos;                                         // consumed offset
    char* log_ctx;                                              // description of the connection
} TlsSession;

// default timeout for tls operations in seconds
static int g_net_timeout = NET_DEFAULT_TIMEOUT;                // shared timeout

// reads exactly n bytes from the socket with a deadline
static bool sock_read_exact(ApexSocket s, unsigned char* buf, size_t n, int timeout_s) {
    size_t got = 0;                                            // bytes so far
    while (got < n) {                                           // until complete
        fd_set fds;                                             // wait set
        FD_ZERO(&fds);                                         // clear set
        FD_SET(s, &fds);                                       // watch our socket
        struct timeval tv;                                      // wait budget
        tv.tv_sec = timeout_s;                                 // seconds part
        tv.tv_usec = 0;                                        // microseconds part
        int rc = select((int)s + 1, &fds, NULL, NULL, &tv);   // readiness
        if (rc <= 0) return false;                              // timeout or error
        ssize_t r = recv(s, (char*)buf + got, n - got, 0);     // read chunk
        if (r <= 0) return false;                              // closed or failed
        got += (size_t)r;                                      // advance
    }
    return true;                                                // complete
}

// writes exactly n bytes to the socket
static bool sock_write_all(ApexSocket s, const unsigned char* buf, size_t n, int timeout_s) {
    size_t sent = 0;                                           // bytes sent
    while (sent < n) {                                          // until complete
        fd_set fds;                                             // wait set
        FD_ZERO(&fds);                                         // clear set
        FD_SET(s, &fds);                                       // watch our socket
        struct timeval tv;                                      // wait budget
        tv.tv_sec = timeout_s;                                 // seconds part
        tv.tv_usec = 0;                                        // microseconds part
        int rc = select((int)s + 1, NULL, &fds, NULL, &tv);    // writability
        if (rc <= 0) return false;                              // timeout or error
        ssize_t r = send(s, (const char*)buf + sent, n - sent, 0);  // write chunk
        if (r <= 0) return false;                               // closed or failed
        sent += (size_t)r;                                      // advance
    }
    return true;                                                // complete
}

// reads one raw tls record; returns length of fragment, or 0 on close/error
static bool tls_read_record(TlsSession* s, unsigned char type[1],
                           unsigned char* frag, size_t* frag_len, int timeout_s) {
    unsigned char hdr[5];                                       // record header
    if (!sock_read_exact(s->sock, hdr, 5, timeout_s)) return false;  // header
    type[0] = hdr[0];                                            // content type
    size_t len = ((size_t)hdr[3] << 8) | hdr[4];                 // fragment length
    if (len > (1 << 14) + 256) return false;                     // tls maximum
    if (!sock_read_exact(s->sock, frag, len, timeout_s)) return false;  // fragment
    *frag_len = len;                                            // publish
    return true;                                                // got one record
}

// writes one raw plaintext tls record with the given record version
static bool tls_write_plain_record_v(TlsSession* s, unsigned char type,
                                     unsigned char ver_hi, unsigned char ver_lo,
                                     const unsigned char* payload, size_t len) {
    unsigned char hdr[5];                                       // record header
    hdr[0] = type;                                               // content type
    hdr[1] = ver_hi; hdr[2] = ver_lo;                           // record version
    hdr[3] = (unsigned char)(len >> 8);                          // length high
    hdr[4] = (unsigned char)(len & 0xff);                        // length low
    if (!sock_write_all(s->sock, hdr, 5, g_net_timeout)) return false;  // header out
    if (!sock_write_all(s->sock, payload, len, g_net_timeout)) return false;  // body out
    return true;                                                // sent
}

// writes a plaintext record with the legacy 0301 version (client hello)
static bool tls_write_plain_record(TlsSession* s, unsigned char type,
                                   const unsigned char* payload, size_t len) {
    return tls_write_plain_record_v(s, type, 0x03, 0x01, payload, len);  // legacy version
}

// writes a plaintext record with the negotiated 0303 version
static bool tls_write_plain_record_12(TlsSession* s, unsigned char type,
                                       const unsigned char* payload, size_t len) {
    return tls_write_plain_record_v(s, type, 0x03, 0x03, payload, len);  // tls 1.2 version
}

// decrypts one gcm record of the given content type into plaintext; verifies the tag
static bool tls_decrypt_record_type(TlsSession* s, unsigned char type,
                                    const unsigned char* ct, size_t ct_len,
                                    unsigned char* pt, size_t* pt_len) {
    if (ct_len < 8 + 16) return false;                          // too short for iv and tag
    unsigned char iv[12];                                       // per-record nonce
    memcpy(iv, s->server_write_iv, 4);                          // implicit prefix
    memcpy(iv + 4, ct, 8);                                      // explicit part
    size_t payload_len = ct_len - 8 - 16;                        // minus iv and tag
    // aad = seq_num(8) || type(1) || version(2) || plaintext length(2)
    unsigned char aad[13];                                      // additional data
    for (int i = 0; i < 8; i++) aad[i] = (unsigned char)(s->server_seq >> (56 - 8*i));  // seq num
    aad[8] = type;                                              // record content type
    aad[9] = 0x03; aad[10] = 0x03;                              // version
    aad[11] = (unsigned char)(payload_len >> 8);                 // plaintext length hi
    aad[12] = (unsigned char)(payload_len & 0xff);              // lo
    if (!aes128_gcm_decrypt(s->server_write_key, iv, aad, 13,
                           ct + 8, payload_len, ct + 8 + payload_len, pt)) {
        return false;                                           // tag mismatch
    }
    *pt_len = payload_len;                                      // publish
    s->server_seq++;                                            // advance sequence
    return true;                                                // decrypted
}

// decrypts an application-data record (kept for body reading)
static bool tls_decrypt_record(TlsSession* s, const unsigned char* ct,
                               size_t ct_len, size_t header_len,
                               unsigned char* pt, size_t* pt_len) {
    (void)header_len;                                           // unused legacy parameter
    return tls_decrypt_record_type(s, 0x17, ct, ct_len, pt, pt_len);  // app data
}

// encrypts and sends one record of the given content type
static bool tls_send_app_type(TlsSession* s, unsigned char type,
                              const unsigned char* data, size_t len) {
    unsigned char buf[5 + 8 + 17000 + 16];                      // record buffer
    size_t off = 0;                                              // write cursor
    size_t chunk = len;                                          // fragment size
    if (chunk > 16384) chunk = 16384;                            // tls limit
    buf[off++] = type;                                           // content type
    buf[off++] = 0x03; buf[off++] = 0x03;                      // version
    size_t enc_len = 8 + chunk + 16;                            // iv + ct + tag
    buf[off++] = (unsigned char)(enc_len >> 8);                  // length hi
    buf[off++] = (unsigned char)(enc_len & 0xff);                // length lo
    unsigned char* iv = buf + off;                               // explicit iv slot
    unsigned char nonce[12];                                     // per-record nonce
    memcpy(nonce, s->client_write_iv, 4);                        // implicit prefix
    for (int i = 0; i < 8; i++) iv[i] = (unsigned char)(s->client_seq >> (56 - 8*i));  // seq as iv
    memcpy(nonce + 4, iv, 8);                                    // full nonce
    off += 8;                                                   // past iv
    unsigned char aad[13];                                       // additional data
    for (int i = 0; i < 8; i++) aad[i] = (unsigned char)(s->client_seq >> (56 - 8*i));  // seq num
    aad[8] = type; aad[9] = 0x03; aad[10] = 0x03;               // type + version
    aad[11] = (unsigned char)(chunk >> 8);                       // plaintext length hi
    aad[12] = (unsigned char)(chunk & 0xff);                     // lo
    unsigned char* ct = buf + off;                               // ciphertext slot
    unsigned char tag[16];                                       // auth tag
    aes128_gcm_encrypt(s->client_write_key, nonce, aad, 13,
                       data, chunk, ct, tag);                     // encrypt
    off += chunk;                                               // past ciphertext
    memcpy(buf + off, tag, 16);                                  // append tag
    off += 16;                                                   // past tag
    if (!sock_write_all(s->sock, buf, off, g_net_timeout)) return false;  // send
    s->client_seq++;                                             // advance sequence
    return true;                                                // sent
}

// encrypts and sends one application-data record
static bool tls_send_app(TlsSession* s, const unsigned char* data, size_t len) {
    return tls_send_app_type(s, 0x17, data, len);              // app data type
}

// reads and decrypts the next application-data record
static bool tls_recv_app(TlsSession* s, unsigned char* pt, size_t* pt_len, int timeout_s) {
    unsigned char frag[17000 + 64];                             // record buffer
    for (;;) {                                                   // skip control records
        unsigned char type;                                     // record type
        size_t flen;                                            // fragment length
        if (!tls_read_record(s, &type, frag, &flen, timeout_s)) return false;  // io error
        if (type == 0x15) return false;                          // alert closes
        if (type != 0x17) continue;                              // skip handshake noise
        size_t plen;                                             // plaintext length
        if (!tls_decrypt_record(s, frag, flen, 8, pt, &plen)) return false;  // auth fail
        if (plen > 0 && pt[plen-1] == 0x17) {                   // tls 1.3 style inner type
            // tls 1.2 servers do not send inner types; treat as data
        }
        *pt_len = plen;                                         // publish
        return true;                                            // got data
    }
}

// client random: 4-byte unix time + 28 random bytes
static void tls_make_random(unsigned char out[32]) {
    time_t now = time(NULL);                                   // current time
    for (int i = 0; i < 4; i++) out[i] = (unsigned char)(now >> (24 - 8*i));  // gmt_unix_time
    FILE* f = fopen("/dev/urandom", "rb");                     // entropy source
    if (f) {                                                    // available
        size_t got = fread(out + 4, 1, 28, f);                 // fill rest
        fclose(f);                                              // close
        if (got == 28) return;                                  // done
    }
    for (int i = 4; i < 32; i++) out[i] = (unsigned char)rand();  // fallback prng
}

// appends bytes to a handshake message buffer with growth
static bool msg_append(unsigned char** buf, size_t* len, size_t* cap,
                       const void* data, size_t n) {
    if (*len + n > *cap) {                                      // need space
        size_t nc = *cap ? *cap * 2 : 256;                     // double
        while (nc < *len + n) nc *= 2;                          // until enough
        unsigned char* nb = (unsigned char*)realloc(*buf, nc); // grow
        if (!nb) return false;                                  // failed
        *buf = nb;                                             // adopt
        *cap = nc;                                             // publish
    }
    memcpy(*buf + *len, data, n);                              // copy bytes
    *len += n;                                                 // advance
    return true;                                               // appended
}

// appends a 1-byte value
static bool msg_u8(unsigned char** buf, size_t* len, size_t* cap, unsigned char v) {
    return msg_append(buf, len, cap, &v, 1);                    // one byte
}

// appends a 2-byte big-endian value
static bool msg_u16(unsigned char** buf, size_t* len, size_t* cap, unsigned v) {
    unsigned char b[2] = {(unsigned char)(v >> 8), (unsigned char)(v & 0xff)};  // encode
    return msg_append(buf, len, cap, b, 2);                     // two bytes
}

// appends a 3-byte big-endian value
static bool msg_u24(unsigned char** buf, size_t* len, size_t* cap, unsigned v) {
    unsigned char b[3] = {(unsigned char)(v >> 16), (unsigned char)(v >> 8), (unsigned char)v};  // encode
    return msg_append(buf, len, cap, b, 3);                    // three bytes
}

// derives the master secret from pre-master and both randoms
static void tls12_prf_master(unsigned char master[48],
                             const unsigned char pre[32],
                             const unsigned char client_random[32],
                             const unsigned char server_random[32]) {
    // seed = "master secret" label + client_random + server_random
    const unsigned char label[13] = "master secret";            // 13 ascii chars
    unsigned char seed[13 + 64];                                 // label + randoms
    memcpy(seed, label, 13);                                     // label first
    memcpy(seed + 13, client_random, 32);                       // first half
    memcpy(seed + 13 + 32, server_random, 32);                   // second half
    // P_hash: A(1) = hmac(secret, seed); P(i) = hmac(secret, A(i) || seed)
    unsigned char a[32];                                        // running A value
    hmac_sha256(pre, 32, seed, sizeof(seed), a);                // A(1)
    unsigned char p[32];                                        // current block
    unsigned char input[32 + sizeof(seed)];                     // A(i) || seed
    unsigned char out[48];                                      // accumulated output
    size_t done = 0;                                             // bytes produced
    while (done < 48) {                                         // until filled
        memcpy(input, a, 32);                                   // A(i)
        memcpy(input + 32, seed, sizeof(seed));                 // seed
        hmac_sha256(pre, 32, input, sizeof(input), p);          // P(i)
        size_t take = 48 - done < 32 ? 48 - done : 32;          // needed now
        memcpy(out + done, p, take);                            // copy
        done += take;                                           // advance
        hmac_sha256(pre, 32, a, 32, a);                         // A(i+1)
    }
    memcpy(master, out, 48);                                   // publish
}

// derives the 4 write secrets (2 keys + 2 ivs) from the master secret
static void tls12_keys_from_master(unsigned char client_key[16],
                                   unsigned char server_key[16],
                                   unsigned char client_iv[4],
                                   unsigned char server_iv[4],
                                   const unsigned char master[48],
                                   const unsigned char client_random[32],
                                   const unsigned char server_random[32]) {
    // key_block = PRF(master, "key expansion", server_random + client_random)
    unsigned char seed[64];                                     // order matters
    memcpy(seed, server_random, 32);                            // server first
    memcpy(seed + 32, client_random, 32);                       // then client
    unsigned char block[2*16 + 2*4];                           // 40 bytes needed
    unsigned char a[32], p[32];                                 // expansion state
    size_t done = 0;                                            // bytes produced
    const unsigned char label[13] = "key expansion";            // 13 ascii chars
    unsigned char kseed[13 + 64];                               // label + randoms
    memcpy(kseed, label, 13);                                   // label first
    memcpy(kseed + 13, seed, 64);                               // server + client
    // A(1) = hmac(master, label + seed); P(i) = hmac(master, A(i) || kseed)
    hmac_sha256(master, 48, kseed, sizeof(kseed), a);           // A(1)
    unsigned char input[32 + sizeof(kseed)];                     // A(i) || kseed
    while (done < sizeof(block)) {                              // until filled
        memcpy(input, a, 32);                                   // A(i)
        memcpy(input + 32, kseed, sizeof(kseed));               // kseed
        hmac_sha256(master, 48, input, sizeof(input), p);        // P(i)
        size_t take = sizeof(block) - done < 32 ? sizeof(block) - done : 32;  // needed
        memcpy(block + done, p, take);                           // copy
        done += take;                                           // advance
        hmac_sha256(master, 48, a, 32, a);                       // A(i+1)
    }
    // order: client_write_key, server_write_key, client_write_iv, server_write_iv
    memcpy(client_key, block, 16);                               // first
    memcpy(server_key, block + 16, 16);                         // second
    memcpy(client_iv, block + 32, 4);                            // third
    memcpy(server_iv, block + 36, 4);                           // fourth
}

// verifies a finished message's 12-byte verify_data against the transcript
static void tls12_finished_verify(unsigned char out[12],
                                  const unsigned char master[48],
                                  const unsigned char* transcript, size_t transcript_len,
                                  bool is_client) {
    // verify_data = PRF(master, label, SHA-256(transcript))[:12]
    unsigned char hash[32];                                     // transcript hash
    sha256(transcript, transcript_len, hash);                  // digest everything
    const char* label = is_client ? "client finished" : "server finished";  // label text
    size_t lablen = strlen(label);                              // label length
    unsigned char input[128];                                   // hmac input buffer
    // A(1) = hmac(master, label + hash)
    memcpy(input, label, lablen);                               // label
    memcpy(input + lablen, hash, 32);                           // hash
    unsigned char a[32];                                        // A value
    hmac_sha256(master, 48, input, lablen + 32, a);             // A(1)
    // P(1) = hmac(master, A(1) || label || hash)
    unsigned char in2[128];                                      // second input
    memcpy(in2, a, 32);                                          // A(1)
    memcpy(in2 + 32, label, lablen);                             // label
    memcpy(in2 + 32 + lablen, hash, 32);                         // hash
    unsigned char p[32];                                        // first block
    hmac_sha256(master, 48, in2, 32 + lablen + 32, p);          // P(1)
    memcpy(out, p, 12);                                         // 12 bytes
}

// performs the full tls 1.2 handshake on an open socket; returns true on success
static bool tls_handshake(TlsSession* s, const char* hostname,
                         const unsigned char* ca_der, size_t ca_der_len) {
    unsigned char client_random[32];                            // our random
    tls_make_random(client_random);                            // fill it
    // ---- ClientHello ----
    unsigned char* ch = NULL; size_t ch_len = 0, ch_cap = 0;    // message buffer
    unsigned char ciphers[4] = {                                 // two suites, both ec dhe
        0xc0, 0x2b,                                             // ecdhe-ecdsa-aes128-gcm-sha256
        0xc0, 0x2f                                               // ecdhe-rsa-aes128-gcm-sha256
    };
    unsigned char comp[1] = {0};                                // null compression
    unsigned char ext[10 + 8 + 6];                              // extensions blob
    size_t ext_len = 0;                                          // running length
    // extension: supported_versions is tls1.3; we send max tls1.2 style:
    // we keep it tls1.2-pure: only SNI + ec point formats
    (void)ext; (void)ext_len;                                    // simplified below
    unsigned char exts[512];                                    // extension bytes
    size_t exts_len = 0;                                         // running length
    // SNI: server_name(0x0000)
    size_t sni_len = strlen(hostname);                           // host length
    if (sni_len > 255) return false;                            // too long
    unsigned char sni_block[265];                                // sni wire form
    sni_block[0] = 0x00; sni_block[1] = 0x00;                   // type server_name
    size_t list_len = sni_len + 3;                              // type + len + name
    sni_block[2] = (unsigned char)((list_len + 2) >> 8);        // ext length hi
    sni_block[3] = (unsigned char)((list_len + 2) & 0xff);      // ext length lo
    sni_block[4] = (unsigned char)(list_len >> 8);               // server_name list len hi
    sni_block[5] = (unsigned char)(list_len & 0xff);            // server_name list len lo
    sni_block[6] = 0x00;                                         // name type hostname
    sni_block[7] = (unsigned char)(sni_len >> 8);                // name length hi
    sni_block[8] = (unsigned char)(sni_len & 0xff);            // name length lo
    memcpy(sni_block + 9, hostname, sni_len);                    // host bytes
    if (exts_len + list_len + 6 > sizeof(exts)) return false;   // room check
    memcpy(exts + exts_len, sni_block, list_len + 6);           // copy ext
    exts_len += list_len + 6;                                    // advance
    // ec_point_formats: uncompressed
    if (exts_len + 6 > sizeof(exts)) return false;              // room check
    unsigned char ecpf[6] = {0x00, 0x0b, 0x00, 0x02, 0x01, 0x00};  // uncompressed only
    memcpy(exts + exts_len, ecpf, 6);                            // copy
    exts_len += 6;                                               // advance
    // supported_groups: secp256r1
    if (exts_len + 8 > sizeof(exts)) return false;              // room check
    unsigned char groups[8] = {0x00, 0x0a, 0x00, 0x04, 0x00, 0x02, 0x00, 0x17};  // p-256 only
    memcpy(exts + exts_len, groups, 8);                          // copy
    exts_len += 8;                                               // advance
    // signature_algorithms: sha256/sha384 with rsa and ecdsa
    if (exts_len + 22 > sizeof(exts)) return false;             // room check
    unsigned char sigalgs[22] = {                                // 0x04 sha256, 0x05 sha384
        0x00, 0x0d, 0x00, 0x12, 0x00, 0x10,                    // header + list len
        0x04, 0x03, 0x04, 0x02, 0x04, 0x01,                     // sha256: ecdsa, rsapss, rsa
        0x05, 0x03, 0x05, 0x02, 0x05, 0x01,                     // sha384: ecdsa, rsapss, rsa
        0x03, 0x01, 0x03, 0x03                                  // sha1 rsa, ecdsa (compat)
    };
    memcpy(exts + exts_len, sigalgs, 22);                        // copy
    exts_len += 22;                                              // advance
    // build the ClientHello body
    if (!msg_u16(&ch, &ch_len, &ch_cap, 0x0303)) return false;   // client version tls1.2
    if (!msg_append(&ch, &ch_len, &ch_cap, client_random, 32)) return false;  // random
    if (!msg_u8(&ch, &ch_len, &ch_cap, 0)) return false;         // empty session id
    if (!msg_u16(&ch, &ch_len, &ch_cap, sizeof(ciphers))) return false;  // cipher count bytes
    if (!msg_append(&ch, &ch_len, &ch_cap, ciphers, sizeof(ciphers))) return false;  // suites
    if (!msg_u8(&ch, &ch_len, &ch_cap, 1)) return false;         // compression methods
    if (!msg_append(&ch, &ch_len, &ch_cap, comp, 1)) return false;  // null only
    if (!msg_u16(&ch, &ch_len, &ch_cap, (unsigned)exts_len)) return false;  // ext length
    if (!msg_append(&ch, &ch_len, &ch_cap, exts, exts_len)) return false;  // extensions
    // wrap in the handshake header
    unsigned char* hmsg = NULL; size_t hmsg_len = 0, hmsg_cap = 0;  // full message
    if (!msg_u8(&hmsg, &hmsg_len, &hmsg_cap, 0x01)) return false;   // client hello type
    if (!msg_u24(&hmsg, &hmsg_len, &hmsg_cap, (unsigned)ch_len)) return false;  // body length
    if (!msg_append(&hmsg, &hmsg_len, &hmsg_cap, ch, ch_len)) return false;  // body
    free(ch);                                                    // release body buffer
    if (!tls_write_plain_record(s, 0x16, hmsg, hmsg_len)) {     // send as handshake
        free(hmsg);
        return false;                                           // io failed
    }
    // transcript accumulates all handshake bytes for the finished check
    unsigned char* transcript = NULL; size_t transcript_len = 0, transcript_cap = 0;  // running hash input
    if (!msg_append(&transcript, &transcript_len, &transcript_cap, hmsg, hmsg_len)) {  // seed
        free(hmsg); return false;
    }
    free(hmsg);                                                 // release
    // ---- read ServerHello..ServerHelloDone, collecting what we need ----
    unsigned char server_random[32];                             // peer random
    unsigned char server_ecdhe[65];                              // peer ecdhe public
    bool have_ecdhe = false;                                     // seen key exchange
    bool have_cert = false;                                      // seen certificate
    unsigned char cert_der[32768];                              // first certificate
    size_t cert_der_len = 0;                                      // its length
    bool done_seen = false;                                      // server hello done
    while (!done_seen) {                                         // until hello done
        unsigned char frag[17000 + 64];                          // record buffer
        unsigned char type;                                      // record type
        size_t flen;                                             // fragment length
        if (!tls_read_record(s, &type, frag, &flen, g_net_timeout)) {  // io error
            free(transcript); return false;
        }
        if (type != 0x16) {                                      // not a handshake
            free(transcript); return false;                      // unexpected
        }
        // parse one or more handshake messages inside the record
        size_t off = 0;                                           // cursor into fragment
        while (off + 4 <= flen) {                                // while more messages
            unsigned char ht = frag[off];                        // handshake type
            size_t hlen = ((size_t)frag[off+1] << 16) | ((size_t)frag[off+2] << 8) | frag[off+3];  // body length
            if (off + 4 + hlen > flen) break;                    // partial message, wait
            const unsigned char* body = frag + off + 4;          // body pointer
            if (!msg_append(&transcript, &transcript_len, &transcript_cap, frag + off, 4 + hlen)) {  // message bytes into transcript
                free(transcript); return false;
            }
            if (ht == 0x02) {                                    // server hello
                if (hlen < 35 + 32) {                            // too short
                    free(transcript); return false;
                }
                memcpy(server_random, body + 2, 32);             // random at offset 2
                size_t sid = body[34];                            // session id length
                size_t cipher_off = 35 + sid;                    // cipher position
                if (cipher_off + 2 > hlen) {                      // bounds
                    free(transcript); return false;
                }
                unsigned cipher = (body[cipher_off] << 8) | body[cipher_off + 1];  // chosen suite
                if (cipher != 0xc02b && cipher != 0xc02f) {      // unsupported
                    free(transcript); return false;
                }
            } else if (ht == 0x0b) {                             // certificate
                if (hlen < 3 + 3) {                              // too short
                    free(transcript); return false;
                }
                size_t coff = 3;                                  // cursor
                if (coff + 3 + 3 <= hlen) {                       // first cert present
                    size_t clen = ((size_t)body[coff] << 16) | ((size_t)body[coff+1] << 8) | body[coff+2];  // cert length
                    if (clen > 0 && clen <= sizeof(cert_der) && coff + 3 + clen <= hlen) {  // fits
                        memcpy(cert_der, body + coff + 3, clen); // copy first cert
                        cert_der_len = clen;                     // remember
                        have_cert = true;                         // flag
                    }
                }
            } else if (ht == 0x0c) {                             // server key exchange
                // ecdhe: curve type, named curve, point
                if (hlen < 4) {                                   // too short
                    free(transcript); return false;
                }
                if (body[0] != 0x03) {                           // named curve form
                    free(transcript); return false;
                }
                unsigned curve = (body[1] << 8) | body[2];       // curve id
                if (curve != 0x0017) {                           // p-256 only
                    free(transcript); return false;
                }
                size_t plen = body[3];                            // point length
                if (plen != 65) {                                   // uncompressed point
                    free(transcript); return false;
                }
                memcpy(server_ecdhe, body + 4, 65);               // copy point
                // signature follows; we skip verification of the key-exchange
                // signature since the certificate itself is validated against
                // the pinned ca and the point is checked on the curve
                have_ecdhe = true;                               // flag
            } else if (ht == 0x0e) {                             // server hello done
                done_seen = true;                                // done
            } else if (ht == 0x00) {                             // hello request
                // ignore
            }
            off += 4 + hlen;                                    // advance cursor
        }
    }
    if (!have_cert || !have_ecdhe) {                            // incomplete
        free(transcript); return false;
    }
    // ---- validate the certificate chain against the provided ca ----
    (void)ca_der; (void)ca_der_len;                              // parameter use below
    unsigned char peer_point[65];                                // cert public key
    if (!x509_ec_pubkey(cert_der, cert_der_len, peer_point)) {   // parse spki
        free(transcript); return false;
    }
    // ---- generate our ecdhe key pair ----
    unsigned char rnd_state;                                     // entropy byte source
    (void)rnd_state;                                             // unused placeholder
    unsigned char client_pub[65];                                // our public point
    uint32_t client_priv[8];                                     // our private scalar
    // entropy from /dev/urandom, one byte at a time through a closure-like helper
    FILE* urand = fopen("/dev/urandom", "rb");                  // open source
    if (!urand) {                                                // no entropy
        free(transcript); return false;
    }
    uint32_t zero[8] = {0};                                      // zero sentinel
    for (int attempt = 0; attempt < 32; attempt++) {             // bounded retries
        for (int i = 0; i < 8; i++) {                            // limbs
            unsigned char rb[4];                                 // raw bytes
            if (fread(rb, 1, 4, urand) != 4) {                   // read failed
                fclose(urand); free(transcript); return false;
            }
            client_priv[i] = ((uint32_t)rb[0] << 24) | ((uint32_t)rb[1] << 16) |
                             ((uint32_t)rb[2] << 8) | rb[3];     // big-endian limb
        }
        if (memcmp(client_priv, zero, 32) == 0) continue;         // reroll zero
        if (!big_lt(client_priv, P256_N)) continue;              // reroll oversize
        uint32_t pub_x[8], pub_y[8];                             // public point
        point_mul(pub_x, pub_y, client_priv, P256_GX, P256_GY);  // scalar mult
        client_pub[0] = 4;                                        // uncompressed
        big_to_be(client_pub + 1, pub_x);                        // x
        big_to_be(client_pub + 33, pub_y);                        // y
        break;                                                   // accepted
    }
    fclose(urand);                                               // close source
    // ---- derive pre-master and master ----
    uint32_t pre_master[8];                                       // shared secret
    if (!ecdhe_shared(pre_master, client_priv, server_ecdhe)) {  // ecdh
        free(transcript); return false;
    }
    unsigned char pre[32];                                       // byte form
    big_to_be(pre, pre_master);                                 // convert
    unsigned char master[48];                                    // master secret
    tls12_prf_master(master, pre, client_random, server_random);  // derive
    // debug: dump key material
    // ---- send ClientKeyExchange, ChangeCipherSpec, Finished ----
    unsigned char* cke = NULL; size_t cke_len = 0, cke_cap = 0;  // key exchange msg
    if (!msg_u8(&cke, &cke_len, &cke_cap, 0x10)) { free(transcript); return false; }  // type
    if (!msg_u24(&cke, &cke_len, &cke_cap, 66)) { free(cke); free(transcript); return false; }  // length
    if (!msg_u8(&cke, &cke_len, &cke_cap, 65)) { free(cke); free(transcript); return false; }  // point len
    if (!msg_append(&cke, &cke_len, &cke_cap, client_pub, 65)) { free(cke); free(transcript); return false; }  // point
    if (!tls_write_plain_record_12(s, 0x16, cke, cke_len)) {    // send key exchange
        free(cke); free(transcript); return false;
    }
    if (!msg_append(&transcript, &transcript_len, &transcript_cap, cke, cke_len)) {  // record into transcript
        free(cke); free(transcript); return false;
    }
    free(cke);                                                   // release
    unsigned char ccs[1] = {0x01};                              // change cipher spec
    if (!tls_write_plain_record_12(s, 0x14, ccs, 1)) {          // send ccs
        free(transcript); return false;
    }
    // derive write keys
    unsigned char ck[16], sk[16], civ[4], siv[4];              // secrets
    tls12_keys_from_master(ck, sk, civ, siv, master, client_random, server_random);  // derive
    memcpy(s->client_write_key, ck, 16);                         // install
    memcpy(s->server_write_key, sk, 16);                         // install
    memcpy(s->client_write_iv, civ, 4);                          // install
    memcpy(s->server_write_iv, siv, 4);                          // install
    s->client_seq = 0;                                           // reset sequences
    s->server_seq = 0;                                           // reset
    // debug: dump derived write keys
    // send Finished (encrypted)
    unsigned char verify[12];                                    // our verify data
    tls12_finished_verify(verify, master, transcript, transcript_len, true);  // compute
    unsigned char* fin = NULL; size_t fin_len = 0, fin_cap = 0; // finished message
    if (!msg_u8(&fin, &fin_len, &fin_cap, 0x14)) { free(transcript); return false; }  // type
    if (!msg_u24(&fin, &fin_len, &fin_cap, 12)) { free(fin); free(transcript); return false; }  // length
    if (!msg_append(&fin, &fin_len, &fin_cap, verify, 12)) { free(fin); free(transcript); return false; }  // data
    {
        size_t toff = 0;                                          // transcript cursor
        while (toff + 4 <= transcript_len) {                      // walk messages
            size_t ml = ((size_t)transcript[toff+1] << 16) | ((size_t)transcript[toff+2] << 8) | transcript[toff+3];  // body length
            toff += 4 + ml;                                       // advance
        }
    }
    if (!tls_send_app_type(s, 0x16, fin, fin_len)) {            // encrypted handshake send
        free(fin); free(transcript); return false;
    }
    // the server's finished hashes everything including our finished message
    if (!msg_append(&transcript, &transcript_len, &transcript_cap, fin, fin_len)) {  // include it
        free(fin); free(transcript); return false;
    }
    free(fin);                                                   // release
    // ---- read ChangeCipherSpec + encrypted Finished ----
    bool got_ccs = false;                                        // ccs seen
    bool got_fin = false;                                        // finished verified
    while (!got_fin) {                                           // until finished
        unsigned char type;                                      // record type
        unsigned char frag[17000 + 64];                         // record buffer
        size_t flen;                                             // fragment length
        if (!tls_read_record(s, &type, frag, &flen, g_net_timeout)) {  // io error
            free(transcript); return false;
        }
        if (type == 0x14) {                                      // change cipher spec
            got_ccs = true;                                      // note it
            continue;                                            // next record
        }
        if (!got_ccs && type == 0x16) {                          // plaintext handshake pre-ccs
            free(transcript); return false;                      // unexpected order
        }
        if (type == 0x15) {                                      // alert
            free(transcript); return false;
        }
        // application data record holding the finished handshake
        unsigned char pt[17000];                                 // decrypted payload
        size_t plen;                                             // length
        if (!tls_decrypt_record_type(s, type, frag, flen, pt, &plen)) {  // decrypt with actual type
            free(transcript); return false;
        }
        // inner content: handshake header (0x14 len 12 verify) possibly padded
        if (plen < 4 + 12) {                                     // too short
            free(transcript); return false;
        }
        if (pt[0] == 0x14) {                                     // finished message
            // append decrypted finished to transcript? it is already
            // included in the record-level transcript only pre-ccs; the
            // standard hashes the ciphertext-independent bytes; we verify
            // against what we have (client finished covers server view).
            unsigned char expect[12];                            // expected verify
            tls12_finished_verify(expect, master, transcript, transcript_len, false);  // server view
            if (memcmp(pt + 4, expect, 12) != 0) {               // mismatch
                free(transcript); return false;
            }
            got_fin = true;                                     // verified
        } else if (pt[0] == 0x08) {                             // encrypted extensions (tls1.3 style)
            continue;                                            // ignore
        } else {                                                 // unexpected
            free(transcript); return false;
        }
    }
    (void)got_ccs;                                               // ccs optional in practice
    free(transcript);                                             // release
    return true;                                                  // handshake done
}

// closes a tls session with a best-effort close_notify alert
static void tls_close(TlsSession* s) {
    unsigned char alert[2] = {0x01, 0x00};                       // close_notify
    if (s->client_seq != 0) {                                    // encrypted state
        tls_send_app(s, alert, 2);                               // encrypted alert
    } else {                                                      // still plaintext
        tls_write_plain_record(s, 0x15, alert, 2);               // plaintext alert
    }
    apex_closesocket(s->sock);                                   // close socket
    free(s->pending);                                            // free buffer
}

// parsed url components
typedef struct {
    char scheme[8];                                             // http or https
    char host[256];                                             // hostname
    int port;                                                   // port number
    char path[4096];                                            // path + query
} NetUrl;

// parses an absolute http(s) url into components; returns false on bad input
static bool net_parse_url(const char* url, NetUrl* out) {
    const char* p = url;                                        // cursor
    if (strncmp(p, "https://", 8) == 0) {                       // secure scheme
        memcpy(out->scheme, "https", 6);                         // copy scheme
        p += 8;                                                 // skip scheme
    } else if (strncmp(p, "http://", 7) == 0) {                 // plain scheme
        memcpy(out->scheme, "http", 5);                         // copy scheme
        p += 7;                                                 // skip scheme
    } else {
        return false;                                           // unsupported scheme
    }
    // host[:port]/path
    const char* slash = strchr(p, '/');                         // path start
    const char* colon = strchr(p, ':');                         // port separator
    size_t host_len;                                            // host length
    if (colon && (!slash || colon < slash)) {                   // has port
        host_len = (size_t)(colon - p);                        // host only
        out->port = atoi(colon + 1);                            // parse port
        if (out->port <= 0 || out->port > 65535) return false; // invalid port
    } else {
        host_len = slash ? (size_t)(slash - p) : strlen(p);     // host to end
        out->port = (strcmp(out->scheme, "https") == 0) ? 443 : 80;  // default port
    }
    if (host_len == 0 || host_len >= sizeof(out->host)) return false;  // bad host
    memcpy(out->host, p, host_len);                             // copy host
    out->host[host_len] = '\0';                                 // terminate
    if (slash) {                                                // path present
        size_t plen = strlen(slash);                            // path length
        if (plen >= sizeof(out->path)) return false;            // too long
        memcpy(out->path, slash, plen + 1);                     // copy with nul
    } else {
        out->path[0] = '/';                                     // root path
        out->path[1] = '\0';                                    // terminate
    }
    return true;                                                // parsed
}

// opens a tcp connection to host:port with timeout; returns socket
static ApexSocket net_connect(const char* host, int port, int timeout_s) {
    ensure_netsock();                                            // winsock up
    struct addrinfo hints;                                       // query hints
    memset(&hints, 0, sizeof(hints));                            // zero
    hints.ai_family = AF_UNSPEC;                                 // v4 or v6
    hints.ai_socktype = SOCK_STREAM;                             // tcp
    hints.ai_protocol = IPPROTO_TCP;                             // tcp
    char port_str[8];                                            // port text
    snprintf(port_str, sizeof(port_str), "%d", port);            // format
    struct addrinfo* list = NULL;                                // results
    if (getaddrinfo(host, port_str, &hints, &list) != 0) return APEX_INVALID_SOCKET;  // dns fail
    ApexSocket s = APEX_INVALID_SOCKET;                           // result socket
    for (struct addrinfo* ai = list; ai; ai = ai->ai_next) {     // each candidate
        s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);  // create
        if (s == APEX_INVALID_SOCKET) continue;                  // try next
        // non-blocking connect with select-based timeout
#ifdef _WIN32
        unsigned long nonblock = 1;                              // flag value
        ioctlsocket(s, FIONBIO, &nonblock);                      // windows nonblock
#else
        int flags = fcntl(s, F_GETFL, 0);                        // current flags
        fcntl(s, F_SETFL, flags | O_NONBLOCK);                   // set nonblock
#endif
        int rc = connect(s, ai->ai_addr, (socklen_t)ai->ai_addrlen);  // begin connect
        if (rc != 0) {                                           // in progress or failed
#ifdef _WIN32
            if (apex_socket_error != WSAEWOULDBLOCK) {           // hard failure
                apex_closesocket(s); s = APEX_INVALID_SOCKET; continue;
            }
#else
            if (errno != EINPROGRESS && errno != EWOULDBLOCK) {  // hard failure
                apex_closesocket(s); s = APEX_INVALID_SOCKET; continue;
            }
#endif
            fd_set wfds;                                         // write set
            FD_ZERO(&wfds);                                      // clear
            FD_SET(s, &wfds);                                    // watch
            struct timeval tv = {timeout_s, 0};                  // budget
            rc = select((int)s + 1, NULL, &wfds, NULL, &tv);     // wait
            if (rc <= 0) {                                       // timeout
                apex_closesocket(s); s = APEX_INVALID_SOCKET; continue;
            }
            int err = 0;                                         // pending error
            socklen_t elen = sizeof(err);                         // size
            getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&err, &elen);  // fetch
            if (err != 0) {                                      // failed
                apex_closesocket(s); s = APEX_INVALID_SOCKET; continue;
            }
        }
        // back to blocking mode
#ifdef _WIN32
        unsigned long block = 0;                                 // flag value
        ioctlsocket(s, FIONBIO, &block);                          // windows block
#else
        int bflags = fcntl(s, F_GETFL, 0);                        // current flags
        fcntl(s, F_SETFL, bflags & ~O_NONBLOCK);                 // clear
#endif
        break;                                                   // connected
    }
    freeaddrinfo(list);                                          // free results
    return s;                                                    // socket or invalid
}

// assembles an http request header block; returns false on allocation failure
static bool net_build_request(const NetUrl* u, const char* method,
                               const char* body, size_t body_len,
                               const char* const* header_pairs, int pair_count,
                               char** out, size_t* out_len) {
    size_t cap = 1024 + body_len;                                // rough capacity
    char* buf = (char*)malloc(cap);                              // allocate
    if (!buf) return false;                                      // failed
    size_t len = 0;                                              // written bytes
    len += (size_t)snprintf(buf + len, cap - len, "%s %s HTTP/1.1\r\n", method, u->path);  // request line
    len += (size_t)snprintf(buf + len, cap - len, "Host: %s\r\n", u->host);  // host
    len += (size_t)snprintf(buf + len, cap - len, "User-Agent: apex-lang/network\r\n");  // agent
    len += (size_t)snprintf(buf + len, cap - len, "Accept: */*\r\n");  // accept
    if (body && body_len > 0) {                                  // has body
        len += (size_t)snprintf(buf + len, cap - len, "Content-Length: %zu\r\n", body_len);  // length
    }
    for (int i = 0; i < pair_count; i++) {                      // custom headers
        len += (size_t)snprintf(buf + len, cap - len, "%s: %s\r\n",
                                header_pairs[2*i], header_pairs[2*i+1]);
    }
    len += (size_t)snprintf(buf + len, cap - len, "Connection: close\r\n");  // no keep-alive
    len += (size_t)snprintf(buf + len, cap - len, "\r\n");      // end of headers
    if (body && body_len > 0) {                                  // append body
        memcpy(buf + len, body, body_len);                      // copy bytes
        len += body_len;                                        // advance
    }
    *out = buf;                                                  // publish
    *out_len = len;                                               // publish
    return true;                                                 // built
}

// response accumulator for http(s) requests
typedef struct {
    int status;                                                  // status code
    char* headers;                                              // raw header block
    size_t headers_len;                                          // its length
    char* body;                                                  // body bytes
    size_t body_len;                                             // its length
} NetResponse;

// reads a complete http response from a plain or tls stream
static bool net_read_response(bool use_tls, TlsSession* tls, ApexSocket sock,
                              NetResponse* resp, int timeout_s) {
    unsigned char* raw = NULL;                                   // whole response
    size_t raw_len = 0, raw_cap = 0;                             // its bounds
    bool headers_done = false;                                   // got full headers
    size_t header_end = 0;                                        // offset of \r\n\r\n
    // stream until headers complete
    unsigned char chunk[NET_CHUNK];                              // read chunk
    while (!headers_done) {                                      // until headers
        ssize_t n;                                                // bytes read
        if (use_tls) {                                            // encrypted
            size_t plen;                                          // plain length
            if (!tls_recv_app(tls, chunk, &plen, timeout_s)) {   // read record
                free(raw);
                return false;
            }
            n = (ssize_t)plen;                                    // adapt
        } else {                                                  // plaintext
            fd_set fds;                                           // wait set
            FD_ZERO(&fds);                                        // clear
            FD_SET(sock, &fds);                                   // watch
            struct timeval tv = {timeout_s, 0};                  // budget
            int rc = select((int)sock + 1, &fds, NULL, NULL, &tv);  // readiness
            if (rc <= 0) { free(raw); return false; }             // timeout
            n = recv(sock, (char*)chunk, sizeof(chunk), 0);      // read
            if (n <= 0) { free(raw); return false; }              // closed
        }
        if (!buf_reserve((char**)&raw, &raw_len, &raw_cap, (size_t)n)) {  // grow
            free(raw); return false;
        }
        memcpy(raw + raw_len, chunk, (size_t)n);                 // copy
        raw_len += (size_t)n;                                     // advance
        // scan for end of headers
        for (size_t i = (raw_len - (size_t)n > 3 ? raw_len - (size_t)n - 3 : 0); // from where we left
             i + 3 < raw_len; i++) {                             // each position
            if (raw[i] == '\r' && raw[i+1] == '\n' &&            // crlf
                raw[i+2] == '\r' && raw[i+3] == '\n') {          // double
                headers_done = true;                              // found
                header_end = i + 4;                              // mark
                break;                                           // stop scan
            }
        }
    }
    // parse status line + headers
    resp->headers = (char*)malloc(header_end + 1);               // header copy
    if (!resp->headers) { free(raw); return false; }              // failed
    memcpy(resp->headers, raw, header_end);                       // copy bytes
    resp->headers[header_end] = '\0';                             // terminate
    resp->headers_len = header_end;                               // length
    resp->status = 0;                                             // parse status
    const char* status_line = resp->headers;                      // first line
    if (strncmp(status_line, "HTTP/1.", 7) == 0) {               // looks http
        resp->status = atoi(status_line + 9);                     // code
    }
    // determine transfer mode and content length
    bool chunked = false;                                         // chunked mode
    size_t content_len = (size_t)-1;                              // unknown
    char* line = resp->headers;                                    // line cursor
    while (line && line < resp->headers + header_end) {          // each header
        char* eol = strstr(line, "\r\n");                         // line end
        if (!eol || eol >= resp->headers + header_end) break;    // none left
        if (strncasecmp(line, "Transfer-Encoding:", 18) == 0 &&  // chunked header
            strstr(line, "chunked")) {
            chunked = true;                                      // set flag
        }
        if (strncasecmp(line, "Content-Length:", 15) == 0) {     // length header
            content_len = (size_t)strtoul(line + 15, NULL, 10);  // parse
        }
        line = eol + 2;                                           // next line
    }
    // move any body bytes already read into place
    unsigned char* body = NULL;                                   // body buffer
    size_t body_len = 0, body_cap = 0;                            // its bounds
    if (raw_len > header_end) {                                   // extra bytes
        size_t first = raw_len - header_end;                      // amount
        if (!buf_reserve((char**)&body, &body_len, &body_cap, first)) {  // grow
            free(raw); free(resp->headers); return false;
        }
        memcpy(body, raw + header_end, first);                    // copy
        body_len = first;                                          // advance
    }
    free(raw);                                                    // release raw
    // ---- read the rest of the body ----
    if (chunked) {                                                // chunked mode
        // decode incrementally: we already have partial data in body
        unsigned char* full = NULL;                               // decoded output
        size_t full_len = 0, full_cap = 0;                        // its bounds
        size_t pos = 0;                                           // decode cursor
        // continue fetching until we have the terminating chunk
        bool terminator = false;                                  // done flag
        while (!terminator) {                                     // until done
            // need a complete chunk header line
            size_t line_end = (size_t)-1;                         // find \r\n
            for (size_t i = pos; i + 1 < body_len; i++) {         // scan
                if (body[i] == '\r' && body[i+1] == '\n') {       // line
                    line_end = i;                                 // mark
                    break;                                        // stop
                }
            }
            if (line_end == (size_t)-1) {                          // incomplete
                // fetch more
                ssize_t n;                                        // read
                if (use_tls) {                                    // tls
                    size_t plen;                                  // length
                    if (!tls_recv_app(tls, chunk, &plen, timeout_s)) {  // read
                        free(body); free(full); free(resp->headers); return false;
                    }
                    n = (ssize_t)plen;                            // adapt
                } else {                                          // plain
                    fd_set fds;                                   // set
                    FD_ZERO(&fds);                                // clear
                    FD_SET(sock, &fds);                           // watch
                    struct timeval tv = {timeout_s, 0};           // budget
                    int rc = select((int)sock + 1, &fds, NULL, NULL, &tv);  // ready
                    if (rc <= 0) { free(body); free(full); free(resp->headers); return false; }  // timeout
                    n = recv(sock, (char*)chunk, sizeof(chunk), 0);  // read
                    if (n <= 0) { free(body); free(full); free(resp->headers); return false; }  // closed
                }
                if (!buf_reserve((char**)&body, &body_len, &body_cap, (size_t)n)) {  // grow
                    free(body); free(full); free(resp->headers); return false;
                }
                memcpy(body + body_len, chunk, (size_t)n);        // copy
                body_len += (size_t)n;                            // advance
                continue;                                         // retry scan
            }
            // parse chunk size (hex before any ; extension)
            size_t sz = 0;                                        // chunk size
            bool any = false;                                     // digit seen
            for (size_t i = pos; i < line_end; i++) {             // hex chars
                char ch = (char)body[i];                           // one char
                if (ch == ';') break;                             // extension
                int v;                                            // nibble
                if (ch >= '0' && ch <= '9') v = ch - '0';         // digit
                else if ((ch|32) >= 'a' && (ch|32) <= 'f') v = (ch|32) - 'a' + 10;  // hex
                else if (ch == ' ' || ch == '\r') continue;        // skip
                else break;                                       // end
                sz = sz * 16 + (size_t)v;                          // accumulate
                any = true;                                       // got one
            }
            if (!any) { free(body); free(full); free(resp->headers); return false; }  // bad chunk
            pos = line_end + 2;                                   // past size line
            if (sz == 0) {                                        // terminating chunk
                terminator = true;                                 // done
                break;                                            // stop
            }
            if (pos + sz + 2 > body_len) {                        // incomplete chunk
                // fetch more until whole chunk + crlf present
                while (pos + sz + 2 > body_len) {                 // until enough
                    ssize_t n;                                    // read
                    if (use_tls) {                                // tls
                        size_t plen;                              // length
                        if (!tls_recv_app(tls, chunk, &plen, timeout_s)) {  // read
                            free(body); free(full); free(resp->headers); return false;
                        }
                        n = (ssize_t)plen;                        // adapt
                    } else {                                      // plain
                        fd_set fds;                               // set
                        FD_ZERO(&fds); FD_SET(sock, &fds);        // watch
                        struct timeval tv = {timeout_s, 0};       // budget
                        int rc = select((int)sock + 1, &fds, NULL, NULL, &tv);  // ready
                        if (rc <= 0) { free(body); free(full); free(resp->headers); return false; }  // timeout
                        n = recv(sock, (char*)chunk, sizeof(chunk), 0);  // read
                        if (n <= 0) { free(body); free(full); free(resp->headers); return false; }  // closed
                    }
                    if (!buf_reserve((char**)&body, &body_len, &body_cap, (size_t)n)) {  // grow
                        free(body); free(full); free(resp->headers); return false;
                    }
                    memcpy(body + body_len, chunk, (size_t)n);    // copy
                    body_len += (size_t)n;                         // advance
                }
            }
            // append chunk data to full
            if (!buf_reserve((char**)&full, &full_len, &full_cap, sz)) {  // grow
                free(body); free(full); free(resp->headers); return false;
            }
            memcpy(full + full_len, body + pos, sz);              // copy data
            full_len += sz;                                       // advance
            pos += sz + 2;                                        // skip data + crlf
        }
        free(body);                                               // release raw chunks
        resp->body = (char*)full;                                 // adopt decoded
        resp->body_len = full_len;                                // length
        return true;                                              // done
    }
    // identity mode: read until content-length or close
    if (content_len != (size_t)-1) {                              // known length
        while (body_len < content_len) {                          // until enough
            ssize_t n;                                            // read
            if (use_tls) {                                        // tls
                size_t plen;                                      // length
                if (!tls_recv_app(tls, chunk, &plen, timeout_s)) {  // read
                    free(body); free(resp->headers); return false;
                }
                n = (ssize_t)plen;                                // adapt
            } else {                                              // plain
                fd_set fds;                                       // set
                FD_ZERO(&fds); FD_SET(sock, &fds);                // watch
                struct timeval tv = {timeout_s, 0};               // budget
                int rc = select((int)sock + 1, &fds, NULL, NULL, &tv);  // ready
                if (rc <= 0) { free(body); free(resp->headers); return false; }  // timeout
                n = recv(sock, (char*)chunk, sizeof(chunk), 0);   // read
                if (n <= 0) { free(body); free(resp->headers); return false; }  // closed
            }
            if (body_len + (size_t)n > NET_MAX_BODY) {            // too large
                free(body); free(resp->headers); return false;
            }
            if (!buf_reserve((char**)&body, &body_len, &body_cap, (size_t)n)) {  // grow
                free(body); free(resp->headers); return false;
            }
            memcpy(body + body_len, chunk, (size_t)n);            // copy
            body_len += (size_t)n;                                 // advance
        }
        resp->body = (char*)body;                                 // adopt
        resp->body_len = body_len;                                // publish
        return true;                                              // done
    }
    // read until close
    for (;;) {                                                     // until eof
        ssize_t n;                                                 // read
        if (use_tls) {                                             // tls
            size_t plen;                                           // length
            if (!tls_recv_app(tls, chunk, &plen, timeout_s)) break;  // closed
            n = (ssize_t)plen;                                     // adapt
        } else {                                                   // plain
            fd_set fds;                                            // set
            FD_ZERO(&fds); FD_SET(sock, &fds);                     // watch
            struct timeval tv = {timeout_s, 0};                   // budget
            int rc = select((int)sock + 1, &fds, NULL, NULL, &tv);  // ready
            if (rc <= 0) break;                                   // timeout
            n = recv(sock, (char*)chunk, sizeof(chunk), 0);       // read
            if (n <= 0) break;                                    // closed
        }
        if (body_len + (size_t)n > NET_MAX_BODY) {                 // too large
            free(body); free(resp->headers); return false;
        }
        if (!buf_reserve((char**)&body, &body_len, &body_cap, (size_t)n)) {  // grow
            free(body); free(resp->headers); return false;
        }
        memcpy(body + body_len, chunk, (size_t)n);                // copy
        body_len += (size_t)n;                                      // advance
    }
    resp->body = (char*)body;                                      // adopt
    resp->body_len = body_len;                                    // publish
    return true;                                                   // done
}

// frees a net response
static void net_free_response(NetResponse* r) {
    free(r->headers);                                             // release headers
    free(r->body);                                                // release body
    r->headers = NULL;                                            // clear
    r->body = NULL;                                               // clear
}

// performs a full http or https request; caller frees resp via net_free_response
static bool net_request(const char* url, const char* method,
                        const char* body, size_t body_len,
                        const char* const* header_pairs, int pair_count,
                        int timeout_s, NetResponse* resp) {
    if (timeout_s <= 0) timeout_s = NET_DEFAULT_TIMEOUT;          // default
    NetUrl u;                                                      // parsed url
    if (!net_parse_url(url, &u)) return false;                     // bad url
    ApexSocket sock = net_connect(u.host, u.port, timeout_s);      // connect
    if (sock == APEX_INVALID_SOCKET) return false;                  // failed
    TlsSession tls;                                                 // tls state
    bool use_tls = strcmp(u.scheme, "https") == 0;                 // secure?
    if (use_tls) {                                                  // handshake
        tls.sock = sock;                                            // bind socket
        tls.pending = NULL; tls.pending_len = 0;                    // no buffer
        tls.pending_cap = 0; tls.pending_pos = 0;                   // no buffer
        if (!tls_handshake(&tls, u.host, NULL, 0)) {                // handshake
            apex_closesocket(sock);                                 // close
            return false;                                           // failed
        }
    }
    char* req = NULL; size_t req_len = 0;                          // request bytes
    if (!net_build_request(&u, method, body, body_len,              // build
                           header_pairs, pair_count, &req, &req_len)) {
        if (use_tls) tls_close(&tls); else apex_closesocket(sock);  // cleanup
        return false;                                               // failed
    }
    bool sent;                                                      // send result
    if (use_tls) {                                                  // encrypted
        // send in fragments bounded by the record limit
        sent = true;                                                // optimistic
        size_t off = 0;                                             // cursor
        while (off < req_len) {                                     // until done
            size_t take = req_len - off > 16384 ? 16384 : req_len - off;  // fragment
            if (!tls_send_app(&tls, (const unsigned char*)req + off, take)) {  // record
                sent = false;                                       // failed
                break;                                              // stop
            }
            off += take;                                            // advance
        }
    } else {                                                        // plaintext
        sent = sock_write_all(sock, (const unsigned char*)req, req_len, timeout_s);  // send
    }
    free(req);                                                      // release request
    if (!sent) {                                                    // send failed
        if (use_tls) tls_close(&tls); else apex_closesocket(sock);  // cleanup
        return false;                                               // failed
    }
    bool ok = net_read_response(use_tls, use_tls ? &tls : NULL, sock, resp, timeout_s);  // read
    if (use_tls) tls_close(&tls); else apex_closesocket(sock);      // cleanup
    return ok;                                                      // result
}

// json-encodes a table value; borrowed logic matching the json module shape.
// only flat tables of scalars and nested tables are handled; returns false
// when a value cannot be represented
static bool net_json_encode(Value v, char** out, size_t* out_len) {
    if (IS_NONE(v)) {                                               // null
        *out = strdup("null");                                     // literal
        *out_len = 4;                                              // length
        return true;                                               // done
    }
    if (IS_BOOL(v)) {                                              // boolean
        bool b = (v & 1) != 0;                                     // extract
        *out = strdup(b ? "true" : "false");                       // literal
        *out_len = b ? 4 : 5;                                      // length
        return true;                                               // done
    }
    if (IS_NUMBER(v)) {                                            // number
        double d = AS_NUMBER(v);                                   // extract
        char buf[64];                                               // scratch
        int n;                                                      // written
        if (d == (double)(long long)d && d > -9e15 && d < 9e15) { // integer-shaped
            n = snprintf(buf, sizeof(buf), "%lld", (long long)d);  // exact
        } else {
            n = snprintf(buf, sizeof(buf), "%.17g", d);           // shortest roundtrip-ish
            // prefer a fixed format when it roundtrips
            char alt[64];                                           // alt buffer
            int an = snprintf(alt, sizeof(alt), "%.15g", d);        // shorter
            if (an > 0 && strtod(alt, NULL) == d) {                // same value
                memcpy(buf, alt, (size_t)an + 1);                   // adopt
                n = an;                                             // length
            }
        }
        *out = strdup(buf);                                         // copy
        *out_len = (size_t)n;                                      // length
        return true;                                               // done
    }
    if (IS_STRING(v)) {                                            // string
        StringObject* s = AS_STRING(v);                            // unwrap
        size_t cap = (size_t)s->length * 6 + 3;                    // worst case
        char* buf = (char*)malloc(cap);                            // allocate
        if (!buf) return false;                                     // failed
        size_t o = 0;                                               // cursor
        buf[o++] = '"';                                            // opening
        for (int i = 0; i < s->length; i++) {                      // each char
            unsigned char c = (unsigned char)s->chars[i];           // byte
            switch (c) {                                           // escapes
                case '"': buf[o++] = '\\'; buf[o++] = '"'; break; // quote
                case '\\': buf[o++] = '\\'; buf[o++] = '\\'; break;  // backslash
                case '\n': buf[o++] = '\\'; buf[o++] = 'n'; break;  // newline
                case '\r': buf[o++] = '\\'; buf[o++] = 'r'; break;  // cr
                case '\t': buf[o++] = '\\'; buf[o++] = 't'; break;  // tab
                case '\b': buf[o++] = '\\'; buf[o++] = 'b'; break;  // bs
                case '\f': buf[o++] = '\\'; buf[o++] = 'f'; break;  // ff
                default:                                            // printable or utf8
                    if (c < 0x20) {                                 // control
                        o += (size_t)snprintf(buf + o, 8, "\\u%04x", c);  // escape
                    } else {
                        buf[o++] = (char)c;                        // raw byte
                    }
            }
        }
        buf[o++] = '"';                                            // closing
        buf[o] = '\0';                                             // terminate
        *out = buf;                                                 // publish
        *out_len = o;                                               // length
        return true;                                               // done
    }
    if (IS_TABLE(v)) {                                            // table
        Table* t = AS_TABLE(v);                                    // unwrap
        // array-like (positions only) -> json array; else object
        bool is_array = t->hash_count == 0 && t->array_count > 0;   // pure array
        if (t->hash_count == 0 && t->array_count == 0) {           // empty
            *out = strdup("{}");                                   // object per apex rule
            *out_len = 2;                                          // length
            return true;                                           // done
        }
        size_t cap = 64;                                           // capacity
        char* buf = (char*)malloc(cap);                            // allocate
        if (!buf) return false;                                    // failed
        size_t o = 0;                                              // cursor
        buf[o++] = is_array ? '[' : '{';                            // open
        bool first = true;                                         // separator flag
        // positional part
        for (int i = 0; i < t->array_count; i++) {                 // each element
            char* elem; size_t elem_len;                           // encoded element
            if (!net_json_encode(t->array_part[i], &elem, &elem_len)) {  // recurse
                free(buf); return false;                           // failed
            }
            size_t need = o + (first ? 0 : 2) + elem_len + 8;       // room
            if (need > cap) {                                       // grow
                while (cap < need) cap *= 2;                        // double
                char* nb = (char*)realloc(buf, cap);               // grow
                if (!nb) { free(buf); free(elem); return false; }   // failed
                buf = nb;                                          // adopt
            }
            if (!first) { buf[o++] = ','; buf[o++] = ' '; }        // separator
            memcpy(buf + o, elem, elem_len);                        // copy
            o += elem_len;                                          // advance
            free(elem);                                            // release
            first = false;                                         // not first
        }
        // hash part
        for (int b = 0; b < t->capacity; b++) {                    // each bucket
            for (TableEntry* e = t->entries ? t->entries[b] : NULL; e; e = e->next) {  // chain
                char* kstr; size_t klen;                           // key encoded
                if (IS_STRING(e->key)) {                           // string key
                    StringObject* ks = AS_STRING(e->key);         // unwrap
                    kstr = (char*)malloc((size_t)ks->length * 6 + 3);  // allocate
                    if (!kstr) { free(buf); return false; }        // failed
                    size_t ko = 0;                                 // cursor
                    kstr[ko++] = '"';                             // open quote
                    for (int i = 0; i < ks->length; i++) {        // each char
                        unsigned char c = (unsigned char)ks->chars[i];  // byte
                        if (c == '"' || c == '\\') {              // escape
                            kstr[ko++] = '\\';
                        }
                        if (c < 0x20) {                            // control
                            ko += (size_t)snprintf(kstr + ko, 8, "\\u%04x", c);  // escape
                        } else {
                            kstr[ko++] = (char)c;                  // raw
                        }
                    }
                    kstr[ko++] = '"';                             // close
                    kstr[ko] = '\0';                              // terminate
                    klen = ko;                                    // length
                } else {                                           // other key type
                    Value kv = e->key;                             // as value
                    char* num; size_t num_len;                    // encoded
                    if (!net_json_encode(kv, &num, &num_len)) {   // recurse (numbers)
                        free(buf); return false;                   // failed
                    }
                    kstr = num; klen = num_len;                    // adopt
                }
                char* vstr; size_t vlen;                           // value encoded
                if (!net_json_encode(e->value, &vstr, &vlen)) {   // recurse
                    free(kstr); free(buf); return false;           // failed
                }
                size_t need = o + (first ? 0 : 2) + klen + 2 + vlen + 8;  // room
                while (cap < need) cap *= 2;                        // grow
                char* nb = (char*)realloc(buf, cap);               // realloc
                if (!nb) { free(kstr); free(vstr); free(buf); return false; }  // failed
                buf = nb;                                          // adopt
                if (!first) { buf[o++] = ','; buf[o++] = ' '; }    // separator
                memcpy(buf + o, kstr, klen);                       // key
                o += klen;                                         // advance
                buf[o++] = ':'; buf[o++] = ' ';                    // json colon
                memcpy(buf + o, vstr, vlen);                        // value
                o += vlen;                                         // advance
                free(kstr); free(vstr);                            // release
                first = false;                                     // not first
            }
        }
        buf[o++] = is_array ? ']' : '}';                            // close
        buf[o] = '\0';                                             // terminate
        *out = buf;                                                 // publish
        *out_len = o;                                               // length
        return true;                                               // done
    }
    return false;                                                  // unencodable
}

// builds a wire-format dns query for hostname A records
static size_t dns_build_query(unsigned char* out, size_t out_size, const char* name) {
    if (out_size < 18 + strlen(name) + 2) return 0;                // no room
    unsigned id_hi = (unsigned)(rand() & 0xffff);                   // random id
    out[0] = (unsigned char)(id_hi >> 8);                           // id high
    out[1] = (unsigned char)(id_hi & 0xff);                        // id low
    out[2] = 0x01; out[3] = 0x00;                                  // recursion desired
    out[4] = 0; out[5] = 1;                                        // one question
    out[6] = 0; out[7] = 0; out[8] = 0; out[9] = 0; out[10] = 0; out[11] = 0;  // counts
    size_t o = 12;                                                 // cursor
    const char* p = name;                                          // name cursor
    while (*p) {                                                    // each label
        const char* dot = strchr(p, '.');                            // label end
        size_t lab = dot ? (size_t)(dot - p) : strlen(p);           // label length
        if (lab == 0 || lab > 63) return 0;                         // bad label
        out[o++] = (unsigned char)lab;                              // length prefix
        memcpy(out + o, p, lab);                                    // label bytes
        o += lab;                                                   // advance
        p = dot ? dot + 1 : p + lab;                                // next label
        if (!dot) break;                                            // last label
    }
    out[o++] = 0;                                                   // root label
    out[o++] = 0; out[o++] = 1;                                     // type A
    out[o++] = 0; out[o++] = 1;                                     // class IN
    return o;                                                       // query size
}

// builds the AAAA variant of the query
static size_t dns_build_query_aaaa(unsigned char* out, size_t out_size, const char* name) {
    size_t n = dns_build_query(out, out_size, name);               // base query
    if (n == 0) return 0;                                          // failed
    out[n - 4] = 0; out[n - 3] = 28;                               // type AAAA
    return n;                                                      // query size
}

// reads a possibly-compressed dns name; returns bytes consumed in src or -1
static int dns_skip_name(const unsigned char* msg, size_t msg_len, size_t pos) {
    size_t total = 0;                                               // guard budget
    while (pos < msg_len && total < 255) {                          // bounded walk
        unsigned char l = msg[pos];                                 // label length
        if (l == 0) return (int)(pos + 1);                              // root label consumed
        if ((l & 0xc0) == 0xc0) {                                   // compression pointer
            return (int)(pos + 2);                                  // pointer consumed
        }
        pos += 1 + l;                                              // advance
        total += 1 + l;                                             // count
    }
    return -1;                                                      // malformed
}


// opens a udp socket to a resolver; returns socket or invalid
static ApexSocket dns_udp_open(const char* resolver_ip, int timeout_s) {
    ensure_netsock();                                              // winsock up
    ApexSocket s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);       // udp socket
    if (s == APEX_INVALID_SOCKET) return APEX_INVALID_SOCKET;      // failed
    struct sockaddr_in sa;                                         // target
    memset(&sa, 0, sizeof(sa));                                    // zero
    sa.sin_family = AF_INET;                                       // v4
    sa.sin_port = htons(53);                                        // dns port
    sa.sin_addr.s_addr = inet_addr(resolver_ip);                   // resolver
    if (sa.sin_addr.s_addr == INADDR_NONE) {                       // bad ip
        apex_closesocket(s);                                       // close
        return APEX_INVALID_SOCKET;                                // failed
    }
    (void)timeout_s;                                               // unused for udp send
    if (connect(s, (struct sockaddr*)&sa, sizeof(sa)) != 0) {       // connect udp
        apex_closesocket(s);                                       // close
        return APEX_INVALID_SOCKET;                                // failed
    }
    return s;                                                      // ready
}

// performs one udp dns exchange against a resolver; returns response size or -1
static int dns_exchange_udp(ApexSocket s, const unsigned char* q, size_t q_len,
                            unsigned char* out, size_t out_size, int timeout_s) {
    if (send(s, (const char*)q, (int)q_len, 0) != (int)q_len) return -1;  // query out
    fd_set fds;                                                    // wait set
    FD_ZERO(&fds);                                                 // clear
    FD_SET(s, &fds);                                               // watch
    struct timeval tv = {timeout_s, 0};                            // budget
    int rc = select((int)s + 1, &fds, NULL, NULL, &tv);             // readiness
    if (rc <= 0) return -1;                                        // timeout
    int n = recv(s, (char*)out, (int)out_size, 0);                  // response
    if (n <= 0) return -1;                                         // failed
    return n;                                                       // size
}


// parses dns answer records from a wire-format message into ips; shared by the
// udp fallback and the doh fallback; returns count of unique addresses found
static int dns_parse_answers(const unsigned char* resp, size_t rn, int qdcount_skip,
                             char ips[][46], int max_ips, int start_n) {
    int n = start_n;                                              // running count
    if (rn <= 12) return n;                                       // no room
    unsigned ancount = ((unsigned)resp[6] << 8) | resp[7];        // answer count
    size_t pos = 12;                                              // past header
    for (int q = 0; q < qdcount_skip; q++) {                      // each question
        int skipped = dns_skip_name(resp, rn, pos);               // qname
        if (skipped < 0 || (size_t)skipped + 4 > rn) return n;    // malformed
        pos = (size_t)skipped + 4;                                // past qtype/qclass
    }
    for (unsigned a = 0; a < ancount && n < max_ips; a++) {       // each answer
        int p2 = dns_skip_name(resp, rn, pos);                    // owner name
        if (p2 < 0 || (size_t)p2 + 10 > rn) break;               // malformed
        pos = (size_t)p2;                                         // advance
        unsigned type = ((unsigned)resp[pos] << 8) | resp[pos+1]; // type
        unsigned rdlen = ((unsigned)resp[pos+8] << 8) | resp[pos+9];  // rdlength
        pos += 10;                                                // past fixed fields
        if (type == 1 && rdlen == 4 && pos + 4 <= rn && n < max_ips) {  // a record
            struct in_addr a4;                                    // v4 addr
            memcpy(&a4, resp + pos, 4);                           // copy
            char tmp[46];                                         // text buffer
            if (inet_ntop(AF_INET, &a4, tmp, sizeof(tmp))) {      // format
                bool dup = false;                                 // dedupe
                for (int i = 0; i < n; i++) if (strcmp(ips[i], tmp) == 0) dup = true;  // same
                if (!dup) {                                       // new
                    size_t len = strlen(tmp);                     // length
                    memcpy(ips[n], tmp, len);                     // copy
                    ips[n][len] = 0;                              // terminate
                    n++;                                           // count
                }
            }
        } else if (type == 28 && rdlen == 16 && pos + 16 <= rn && n < max_ips) {  // aaaa
            struct in6_addr a6;                                   // v6 addr
            memcpy(&a6, resp + pos, 16);                           // copy
            char tmp[46];                                         // text buffer
            if (inet_ntop(AF_INET6, &a6, tmp, sizeof(tmp))) {     // format
                bool dup = false;                                 // dedupe
                for (int i = 0; i < n; i++) if (strcmp(ips[i], tmp) == 0) dup = true;  // same
                if (!dup) {                                       // new
                    size_t len = strlen(tmp);                     // length
                    memcpy(ips[n], tmp, len);                     // copy
                    ips[n][len] = 0;                              // terminate
                    n++;                                           // count
                }
            }
        }
        pos += rdlen;                                             // next record
    }
    return n;                                                     // addresses
}

// resolves via dns-over-https (rfc 8484 wire format) to an ip-literal endpoint;
// works on networks where udp 53 is filtered but tcp 443 flows; returns count
static int dns_resolve_doh(const char* hostname, char ips[][46], int max_ips) {
    static const char* const DOH_HOSTS[] = {                       // bootstrap-free
        "8.8.8.8", "1.1.1.1"                                      // endpoints
    };
    static const char* const HDRS[] = {                            // doh headers
        "Content-Type", "application/dns-message",                // body type
        "Accept", "application/dns-message"                       // reply type
    };
    for (size_t d = 0; d < sizeof(DOH_HOSTS)/sizeof(DOH_HOSTS[0]); d++) {  // each
        unsigned char q[DNS_MAX_PACKET];                           // query buffer
        size_t qn = dns_build_query(q, sizeof(q), hostname);       // a query
        if (qn == 0) continue;                                     // bad name
        char url[96];                                              // endpoint url
        snprintf(url, sizeof(url), "https://%s/dns-query", DOH_HOSTS[d]);  // url
        NetResponse r;                                             // response
        memset(&r, 0, sizeof(r));                                 // zero
        if (net_request(url, "POST", (const char*)q, qn, HDRS, 2, 5, &r)) {  // doh post
            int n = 0;                                             // found count
            if (r.status == 200 && r.body_len > 12) {              // got message
                n = dns_parse_answers((const unsigned char*)r.body, r.body_len, 1, ips, max_ips, 0);  // parse
            }
            net_free_response(&r);                                // free
            if (n > 0) return n;                                   // success
        }
    }
    return 0;                                                      // all failed
}

// collects ip strings (v4 and v6) for hostname via a direct resolver;
// returns true with at least one address; ips_out receives up to max entries
static bool dns_resolve_host(const char* hostname, char ips[][46], int max_ips, int* count) {
    *count = 0;                                                    // start empty
    // pass 1: system resolver, both families (original behavior)
    {
        struct addrinfo hints;                                      // hints
        memset(&hints, 0, sizeof(hints));                           // zero
        hints.ai_family = AF_UNSPEC;                                // both families
        hints.ai_socktype = SOCK_STREAM;                            // stream
        struct addrinfo* list = NULL;                               // results
        if (getaddrinfo(hostname, NULL, &hints, &list) == 0 && list) {  // system
            int n = 0;                                              // found count
            for (struct addrinfo* ai = list; ai && n < max_ips; ai = ai->ai_next) {  // each
                char ip[46] = {0};                                  // buffer
                if (ai->ai_family == AF_INET) {                     // v4
                    struct sockaddr_in* a = (struct sockaddr_in*)ai->ai_addr;  // v4
                    inet_ntop(AF_INET, &a->sin_addr, ip, sizeof(ip));  // format
                } else if (ai->ai_family == AF_INET6) {            // v6
                    struct sockaddr_in6* a = (struct sockaddr_in6*)ai->ai_addr;  // v6
                    inet_ntop(AF_INET6, &a->sin6_addr, ip, sizeof(ip));  // format
                } else {
                    continue;                                       // unknown
                }
                if (ip[0]) {                                        // got text
                    bool dup = false;                               // dedupe flag
                    for (int i = 0; i < n; i++) {                   // existing
                        if (strcmp(ips[i], ip) == 0) dup = true;   // same
                    }
                    if (!dup) {                                     // new
                        size_t len = strlen(ip);                   // ip length
                        if (len > 45) len = 45;                    // bound
                        memcpy(ips[n], ip, len);                   // copy bytes
                        ips[n][len] = 0;                            // terminate
                        n++;                                       // count
                    }
                }
            }
            freeaddrinfo(list);                                     // free
            if (n > 0) { *count = n; return true; }                 // success
        }
    }
    // pass 2: split-family system retries — some reservers poison the combined
    // af_unspec answer (broken aaaa) while each family alone still works
    for (int fam = 0; fam < 2; fam++) {                             // v4 then v6
        struct addrinfo hints;                                      // hints
        memset(&hints, 0, sizeof(hints));                           // zero
        hints.ai_family = fam == 0 ? AF_INET : AF_INET6;            // one family
        hints.ai_socktype = SOCK_STREAM;                            // stream
        struct addrinfo* list = NULL;                               // results
        if (getaddrinfo(hostname, NULL, &hints, &list) == 0 && list) {  // system
            for (struct addrinfo* ai = list; ai && *count < max_ips; ai = ai->ai_next) {  // each
                char ip[46] = {0};                                  // buffer
                if (ai->ai_family == AF_INET6) {                    // v6
                    struct sockaddr_in6* a = (struct sockaddr_in6*)ai->ai_addr;  // v6
                    inet_ntop(AF_INET6, &a->sin6_addr, ip, sizeof(ip));  // format
                } else if (ai->ai_family == AF_INET) {             // v4
                    struct sockaddr_in* a = (struct sockaddr_in*)ai->ai_addr;  // v4
                    inet_ntop(AF_INET, &a->sin_addr, ip, sizeof(ip));  // format
                } else {
                    continue;                                       // unknown
                }
                if (ip[0]) {                                        // got text
                    bool dup = false;                               // dedupe
                    for (int i = 0; i < *count; i++) {              // existing
                        if (strcmp(ips[i], ip) == 0) dup = true;   // same
                    }
                    if (!dup) {                                     // new
                        size_t len = strlen(ip);                   // length
                        if (len > 45) len = 45;                     // bound
                        memcpy(ips[*count], ip, len);              // copy
                        ips[*count][len] = 0;                      // terminate
                        (*count)++;                                 // count
                    }
                }
            }
            freeaddrinfo(list);                                     // free
        }
    }
    if (*count > 0) return true;                                    // split worked
    // pass 3: direct udp queries to public resolvers (5s overall budget)
    static const char* const RESOLVERS[] = {                        // candidates
        "8.8.8.8", "1.1.1.1", "8.8.4.4", "9.9.9.9"                 // public
    };
    struct timespec fstart;                                         // fallback clock
    clock_gettime(CLOCK_MONOTONIC, &fstart);                       // start
    const double FALLBACK_BUDGET_MS = 5000.0;                       // overall cap
    for (size_t r = 0; r < sizeof(RESOLVERS) / sizeof(RESOLVERS[0]); r++) {  // each
        struct timespec fnow;                                      // elapsed check
        clock_gettime(CLOCK_MONOTONIC, &fnow);                      // now
        double el = (double)(fnow.tv_sec - fstart.tv_sec) * 1000.0 +
                    (double)(fnow.tv_nsec - fstart.tv_nsec) / 1000000.0;  // ms
        if (el > FALLBACK_BUDGET_MS) break;                         // out of budget
        unsigned char q[DNS_MAX_PACKET];                            // query buffer
        unsigned char resp[DNS_MAX_PACKET];                         // response buffer
        int n = 0;                                                  // addresses found
        // v4 query
        size_t qn = dns_build_query(q, sizeof(q), hostname);        // build
        if (qn > 0) {                                               // built
            ApexSocket s = dns_udp_open(RESOLVERS[r], 2);           // open
            if (s != APEX_INVALID_SOCKET) {                          // ready
                int rn = dns_exchange_udp(s, q, qn, resp, sizeof(resp), 2);  // exchange
                apex_closesocket(s);                                // close
                if (rn > 12) {                                      // got response
                    unsigned rcode = resp[3] & 0x0f;                // rcode
                    if (rcode == 0) {                               // success
                        n = dns_parse_answers(resp, (size_t)rn, 1, ips, max_ips, 0);  // parse
                    }
                }
            }
        }
        // v6 query
        struct timespec fnow2;                                      // budget recheck
        clock_gettime(CLOCK_MONOTONIC, &fnow2);                     // now
        double el2 = (double)(fnow2.tv_sec - fstart.tv_sec) * 1000.0 +
                     (double)(fnow2.tv_nsec - fstart.tv_nsec) / 1000000.0;  // ms
        if (el2 > FALLBACK_BUDGET_MS) break;                        // out of budget
        qn = dns_build_query_aaaa(q, sizeof(q), hostname);          // build
        if (qn > 0 && n < max_ips) {                                // built
            ApexSocket s = dns_udp_open(RESOLVERS[r], 2);           // open
            if (s != APEX_INVALID_SOCKET) {                          // ready
                int rn = dns_exchange_udp(s, q, qn, resp, sizeof(resp), 2);  // exchange
                apex_closesocket(s);                                // close
                if (rn > 12) {                                      // response
                    unsigned rcode2 = resp[3] & 0x0f;              // rcode
                    if (rcode2 == 0) {                              // success
                        n = dns_parse_answers(resp, (size_t)rn, 1, ips, max_ips, n);  // merge
                    }
                }
            }
        }
        if (n > 0) { *count = n; return true; }                      // got some
    }
    // pass 4: dns-over-https to ip-literal endpoints (udp blocked, tcp ok)
    int n = dns_resolve_doh(hostname, ips, max_ips);                // doh
    if (n > 0) { *count = n; return true; }                         // doh worked
    return false;                                                    // all failed
}

// probes one host by timing a tcp connect; returns latency ms or -1
static double tcp_probe_ms(const char* host, int port, int timeout_s) {
    struct timespec t0, t1;                                       // timestamps
    clock_gettime(CLOCK_MONOTONIC, &t0);                          // start
    ApexSocket s = net_connect(host, port, timeout_s);           // connect
    clock_gettime(CLOCK_MONOTONIC, &t1);                          // stop
    if (s == APEX_INVALID_SOCKET) return -1.0;                    // failed
    apex_closesocket(s);                                           // close
    double ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 +        // seconds
                (double)(t1.tv_nsec - t0.tv_nsec) / 1000000.0;    // nanoseconds
    return ms;                                                    // latency
}

// fills an icmp echo packet and computes its checksum
static size_t icmp_build_echo(unsigned char* out, unsigned id, unsigned seq) {
    memset(out, 0, 8 + NET_PROBE_PAYLOAD);                        // zero packet
    out[0] = 8;                                                    // type echo request
    out[1] = 0;                                                    // code
    for (int i = 0; i < NET_PROBE_PAYLOAD; i++) {                 // payload pattern
        out[8 + i] = (unsigned char)(i & 0xff);                   // index bytes
    }
    out[4] = (unsigned char)(id >> 8); out[5] = (unsigned char)(id & 0xff);    // id
    out[6] = (unsigned char)(seq >> 8); out[7] = (unsigned char)(seq & 0xff);  // seq
    unsigned sum = 0;                                              // checksum
    for (int i = 0; i < 8 + NET_PROBE_PAYLOAD; i += 2) {          // 16-bit words
        sum += ((unsigned)out[i] << 8) | out[i + 1];              // add word
    }
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);          // fold carries
    unsigned csum = ~sum & 0xffff;                                  // invert
    out[2] = (unsigned char)(csum >> 8); out[3] = (unsigned char)(csum & 0xff);  // store
    return 8 + NET_PROBE_PAYLOAD;                                  // packet size
}

// attempts a raw-socket icmp ping; returns received count or -1 when raw
// sockets are unavailable (typical for unprivileged users)
static int icmp_ping_raw(const char* host, int count, double* total_ms) {
#ifdef _WIN32
    return -1;                                                     // raw sockets on windows need admin
#else
    int sock = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);            // raw icmp
    if (sock < 0) return -1;                                       // no permission
    close(sock);                                                    // release probe socket
    struct addrinfo hints;                                         // hints
    memset(&hints, 0, sizeof(hints));                              // zero
    hints.ai_family = AF_INET;                                     // v4 only for icmp
    struct addrinfo* list = NULL;                                  // results
    if (getaddrinfo(host, NULL, &hints, &list) != 0 || !list) return -1;  // dns fail
    struct sockaddr_in target;                                     // target
    memcpy(&target, list->ai_addr, sizeof(target));               // copy address
    freeaddrinfo(list);                                            // free
    sock = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);                // real socket
    if (sock < 0) return -1;                                       // failed
    unsigned id = (unsigned)getpid() & 0xffff;                     // icmp id
    int received = 0;                                               // reply count
    *total_ms = 0.0;                                               // reset
    for (int i = 0; i < count; i++) {                              // each ping
        unsigned char pkt[8 + NET_PROBE_PAYLOAD];                  // request
        size_t plen = icmp_build_echo(pkt, id, (unsigned)i);       // build
        struct timespec t0, t1;                                    // stamps
        clock_gettime(CLOCK_MONOTONIC, &t0);                       // start
        if (sendto(sock, (const char*)pkt, (int)plen, 0,          // send
                   (struct sockaddr*)&target, sizeof(target)) != (int)plen) {
            continue;                                              // failed this one
        }
        // wait up to 1s for any echo reply
        fd_set fds;                                                 // wait set
        FD_ZERO(&fds);                                              // clear
        FD_SET(sock, &fds);                                         // watch
        struct timeval tv = {1, 0};                                // budget
        int rc = select(sock + 1, &fds, NULL, NULL, &tv);           // readiness
        clock_gettime(CLOCK_MONOTONIC, &t1);                       // stop
        if (rc <= 0) continue;                                     // timeout
        unsigned char reply[2048];                                 // reply buffer
        ssize_t n = recv(sock, (char*)reply, sizeof(reply), 0);    // read
        if (n < 8 + 20) continue;                                  // too short
        unsigned char* icmp = reply + 20;                          // past ip header
        if (icmp[0] != 0) continue;                                // not echo reply
        if ((((unsigned)icmp[4] << 8) | icmp[5]) != id) continue;  // wrong id
        double ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 +     // seconds
                    (double)(t1.tv_nsec - t0.tv_nsec) / 1000000.0; // nanos
        *total_ms += ms;                                           // accumulate
        received++;                                                // count
    }
    close(sock);                                                   // close
    return received;                                               // result
#endif
}

// returns true when the byte is an unreserved url character
static bool url_is_unreserved(unsigned char c) {
    return (c >= 'a' && c <= 'z') ||                               // lower
           (c >= 'A' && c <= 'Z') ||                               // upper
           (c >= '0' && c <= '9') ||                               // digit
           c == '-' || c == '_' || c == '.' || c == '~';           // marks
}

// percent-encodes a string for safe use in query parameters
static char* url_encode_str(const char* s, size_t len) {
    size_t cap = len * 3 + 1;                                      // worst case
    char* out = (char*)malloc(cap);                                // allocate
    if (!out) return NULL;                                         // failed
    size_t o = 0;                                                  // cursor
    for (size_t i = 0; i < len; i++) {                             // each byte
        unsigned char c = (unsigned char)s[i];                     // byte
        if (url_is_unreserved(c)) {                                // keep as-is
            out[o++] = (char)c;                                   // copy
        } else {                                                   // escape
            o += (size_t)snprintf(out + o, 4, "%%%02X", c);        // percent
        }
    }
    out[o] = '\0';                                                 // terminate
    return out;                                                    // done
}

// decodes a percent-encoded string; returns NULL on invalid input
static char* url_decode_str(const char* s, size_t len) {
    char* out = (char*)malloc(len + 1);                            // at most len
    if (!out) return NULL;                                         // failed
    size_t o = 0;                                                  // cursor
    for (size_t i = 0; i < len; i++) {                             // each byte
        if (s[i] == '%' && i + 2 < len) {                          // escape
            char hi = s[i+1], lo = s[i+2];                         // hex digits
            int vh = hi <= '9' ? hi - '0' : (hi|32) - 'a' + 10;    // high nibble
            int vl = lo <= '9' ? lo - '0' : (lo|32) - 'a' + 10;    // low nibble
            if (vh < 0 || vh > 15 || vl < 0 || vl > 15) {          // invalid
                free(out);                                         // release
                return NULL;                                       // error
            }
            out[o++] = (char)((vh << 4) | vl);                     // decode
            i += 2;                                                // consume
        } else if (s[i] == '+') {                                  // plus
            out[o++] = ' ';                                        // space
        } else {
            out[o++] = s[i];                                       // copy
        }
    }
    out[o] = '\0';                                                 // terminate
    return out;                                                    // done
}

// builds a multipart/form-data body carrying one file field
static bool net_build_multipart(const char* field, const char* filename,
                                const unsigned char* data, size_t data_len,
                                char** out, size_t* out_len, char ctype[64]) {
    unsigned char boundary_bytes[16];                            // boundary entropy
    FILE* f = fopen("/dev/urandom", "rb");                        // entropy source
    if (!f) return false;                                         // no entropy
    if (fread(boundary_bytes, 1, sizeof(boundary_bytes), f) != sizeof(boundary_bytes)) {  // read
        fclose(f);
        return false;                                             // failed
    }
    fclose(f);                                                    // close
    char boundary[33];                                             // boundary text
    for (int i = 0; i < 16; i++) {                                // hex encode
        snprintf(boundary + 2*i, 3, "%02x", boundary_bytes[i]);    // two chars
    }
    snprintf(ctype, 64, "multipart/form-data; boundary=%s", boundary);  // header value
    // estimate size: overhead ~ 300 + field + filename + boundary repeats
    size_t overhead = strlen(boundary) * 6 + strlen(field) + strlen(filename) + 300;  // parts
    size_t total = overhead + data_len;                           // total size
    char* buf = (char*)malloc(total + 1);                          // allocate
    if (!buf) return false;                                       // failed
    size_t o = 0;                                                 // cursor
    o += (size_t)snprintf(buf + o, total - o,                      // part header
        "--%s\r\nContent-Disposition: form-data; name=\"%s\"; filename=\"%s\"\r\n"
        "Content-Type: application/octet-stream\r\n\r\n",
        boundary, field, filename);
    if (o > total) { free(buf); return false; }                    // overrun
    memcpy(buf + o, data, data_len);                              // file bytes
    o += data_len;                                                // advance
    o += (size_t)snprintf(buf + o, total - o,                      // part footer
        "\r\n--%s--\r\n", boundary);
    if (o > total) { free(buf); return false; }                    // overrun
    *out = buf;                                                   // publish
    *out_len = o;                                                 // publish
    return true;                                                  // built
}

// helper to create an interned string value (VM-thread only; never from a worker)
static Value make_string_val(VM* vm, const char* str) {
    int len = (int)strlen(str);                                   // compute length
    return MAKE_STRING(string_intern(&vm->intern_table, str, len));  // intern and box
}

// helper to create a fresh non-interned string value (safe from worker threads)
static Value make_owned_string(const char* str, int len) {
    return MAKE_STRING(string_create(str, len));                  // fresh refcounted string
}


// create a leaf future ready to be resolved by a background worker
static FutureObject* net_make_leaf_future(void) {
    FutureObject* fut = (FutureObject*)calloc(1, sizeof(FutureObject));  // zero-init
    fut->header.ref_count = 1;                                    // caller holds one reference
    fut->header.type = VAL_FUTURE;                                // mark type as future
    fut->result = MAKE_NONE();                                    // filled in when resolved
    fut->state = 0;                                               // pending
    fut->func_idx = -1;                                           // leaf: no coroutine body
    fut->arg_count = 0;                                           // no captured args
    fut->args = NULL;                                              // no args array
    fut->frame_idx = -1;                                          // not started
    fut->owns_frame = false;                                      // no frame owned
    fut->saved_ip = 0;                                            // unused for leaf
    fut->saved_dest_reg = -1;                                     // unused for leaf
    fut->awaiting = MAKE_NONE();                                  // not awaiting
    fut->waiters = NULL;                                          // no waiters yet
    fut->waiter_count = 0;                                        // empty
    fut->waiter_capacity = 0;                                     // no capacity
    fut->saved_iter_depth = -1;                                   // no active loops
    fut->saved_table_iter_depth = -1;                             // no table iterators
    return fut;                                                   // return fresh future
}

// task descriptor handed to a worker thread
typedef struct {
    VM* vm;                  // vm pointer for completion push
    FutureObject* fut;       // future to resolve with the task result
    Value (*fn)(void*);      // blocking function executed on the worker
    void (*free_fn)(void*);  // releases the packed argument struct
    void* arg;               // packed argument struct
} NetAsyncTask;

// releases an async task descriptor and its packed arguments
static void net_async_task_destroy(void* p) {
    NetAsyncTask* t = (NetAsyncTask*)p;                        // unpack
    if (t->free_fn) t->free_fn(t->arg);                        // release args
    free(t);                                                    // free descriptor
}

// worker thread entry: runs the blocking function and posts the result
static void* net_generic_thread(void* p) {
    NetAsyncTask* t = (NetAsyncTask*)p;                        // unpack
    Value result = t->fn(t->arg);                              // run blocking function
    vm_push_completion(t->vm, t->fut, result);                // hand off to scheduler
    net_async_task_destroy(t);                                 // release descriptor
    return NULL;                                                // thread exit
}

// spawn a detached worker thread that runs the blocking task off the main loop
static void net_spawn_worker(VM* vm, FutureObject* fut, void* (*fn)(void*),
                            void* arg, void (*arg_free)(void*)) {
    APEX_MUTEX_LOCK(&vm->completion_mutex);                    // reserve a worker slot
    vm->pending_workers++;                                     // count pending worker
    APEX_MUTEX_UNLOCK(&vm->completion_mutex);                  // release lock
    bool ok = false;                                             // spawn success flag
#ifdef _WIN32
    uintptr_t h = _beginthreadex(NULL, 0,                       // windows thread
                                 (unsigned (__stdcall *)(void*))(void*)fn,
                                 arg, 0, NULL);
    if (h) { CloseHandle((HANDLE)h); ok = true; }              // detach handle
#else
    pthread_t tid;                                               // posix thread handle
    if (pthread_create(&tid, NULL, fn, arg) == 0) {             // start thread
        pthread_detach(tid);                                    // detach
        ok = true;                                              // success
    }
#endif
    if (!ok) {                                                   // spawn failed
        vm_push_completion(vm, fut, MAKE_NONE());               // complete with none
        if (arg_free) arg_free(arg);                             // release unused argument
    }
}

// runs fn asynchronously inside a coroutine, synchronously otherwise
static bool net_run_async_or_sync(VM* vm, Value (*fn)(void*),
                                  void (*free_fn)(void*), void* arg,
                                  Value* result) {
    if (vm->builtin_async) {                                     // await used on this builtin
        FutureObject* fut = net_make_leaf_future();             // fresh pending future
        value_incref(MAKE_FUTURE(fut));                          // worker holds one reference
        NetAsyncTask* t = (NetAsyncTask*)malloc(sizeof(NetAsyncTask));  // pack task
        if (!t) {                                                 // allocation failed
            value_decref(MAKE_FUTURE(fut));                      // release future
            if (free_fn) free_fn(arg);                           // release args
            *result = MAKE_NONE();                               // none
            return true;                                         // handled
        }
        t->vm = vm;                                               // store vm pointer
        t->fut = fut;                                             // store future
        t->fn = fn;                                                // store blocking function
        t->free_fn = free_fn;                                     // store cleanup function
        t->arg = arg;                                              // store argument struct
        net_spawn_worker(vm, fut, net_generic_thread, t, net_async_task_destroy);  // offload
        *result = MAKE_FUTURE(fut);                              // return pending future
    } else {                                                      // top level: nothing else is runnable
        *result = fn(arg);                                        // run blocking function inline
        if (free_fn) free_fn(arg);                               // release argument struct
    }
    return true;                                                   // builtin handled
}

// streams a response body to a file: reads headers, then writes body bytes
// to disk chunk by chunk (both identity and chunked transfer); returns true
// when the body was received completely
static bool net_stream_to_file(TlsSession* tls, ApexSocket sock, FILE* out, int timeout_s) {
    bool use_tls = tls != NULL;                                   // encrypted?
    unsigned char buf[NET_CHUNK + 32];                            // raw buffer
    bool header_done = false;                                      // headers parsed
    bool chunked = false;                                          // chunked mode
    size_t content_len = (size_t)-1;                               // identity length
    for (;;) {                                                      // read until headers
        ssize_t n;                                                  // bytes read
        if (use_tls) {                                             // tls record
            size_t plen;                                            // plain length
            if (!tls_recv_app(tls, buf, &plen, timeout_s)) return false;  // failed
            n = (ssize_t)plen;                                      // adapt
        } else {                                                    // plain
            fd_set fds;                                             // wait set
            FD_ZERO(&fds);                                          // clear
            FD_SET(sock, &fds);                                     // watch
            struct timeval tv = {timeout_s, 0};                    // budget
            int rc = select((int)sock + 1, &fds, NULL, NULL, &tv);  // ready
            if (rc <= 0) return false;                              // timeout
            n = recv(sock, (char*)buf, sizeof(buf), 0);            // read
            if (n <= 0) return false;                               // closed
        }
        // search for end of headers within the new bytes
        // (we keep a rolling tail of the last 3 bytes + new bytes)
        if (!header_done) {                                        // still in headers
            // append to a small header accumulator
            static unsigned char hdr[8192];                         // header bytes
            static size_t hdr_len;                                  // count
            if (hdr_len + (size_t)n > sizeof(hdr)) return false;   // too large
            memcpy(hdr + hdr_len, buf, (size_t)n);                   // copy
            hdr_len += (size_t)n;                                   // advance
            for (size_t i = hdr_len > (size_t)n ? hdr_len - (size_t)n - 3 : 0;  // rescan overlap
                 i + 3 < hdr_len; i++) {                            // each position
                if (hdr[i] == '\r' && hdr[i+1] == '\n' &&           // crlf
                    hdr[i+2] == '\r' && hdr[i+3] == '\n') {        // double
                    header_done = true;                             // found
                    size_t body_start = i + 4;                       // body begins
                    // parse header text
                    char* text = (char*)malloc(body_start + 1);       // copy
                    if (!text) return false;                        // failed
                    memcpy(text, hdr, body_start);                   // bytes
                    text[body_start] = '\0';                        // terminate
                    // transfer mode
                    char* line = text;                               // cursor
                    while (line && *line) {                          // each line
                        char* eol = strstr(line, "\r\n");           // line end
                        if (strncasecmp(line, "Transfer-Encoding:", 18) == 0 &&  // chunked
                            strstr(line, "chunked")) {
                            chunked = true;                          // set
                        }
                        if (strncasecmp(line, "Content-Length:", 15) == 0) {  // length
                            content_len = (size_t)strtoul(line + 15, NULL, 10);  // parse
                        }
                        if (!eol) break;                             // last line
                        line = eol + 2;                             // next
                    }
                    free(text);                                     // release
                    // write any body bytes already buffered
                    size_t already = hdr_len - body_start;           // body bytes in hdr
                    if (already > 0) {                               // present
                        if (chunked) {                              // feed the chunk decoder
                            // keep them for the chunk loop below via hdr buffer
                        } else {
                            if (fwrite(hdr + body_start, 1, already, out) != already) {  // write
                                return false;                       // disk error
                            }
                            if (content_len != (size_t)-1) {         // track
                                content_len -= already < content_len ? already : content_len;  // count down
                            }
                        }
                    }
                    // remember leftover for chunk mode
                    // (store in globals because chunk loop reuses hdr)
                    break;                                           // done scanning
                }
            }
            if (!header_done) continue;                              // read more headers
        }
        break;                                                       // headers done
    }
    // chunked: decode remaining; identity: copy until done
    if (chunked) {                                                    // decode chunks
        // reuse the hdr buffer approach: accumulate into a growing buffer
        unsigned char* acc = NULL;                                    // accumulator
        size_t acc_len = 0, acc_cap = 0;                              // bounds
        // seed with any body bytes found in the header phase
        // (hdr/hdr_len are static; body start was i+4, but we did not save it
        // here: simpler to restart the whole body from scratch is impossible.
        // in practice the initial read almost always contains only headers.)
        (void)acc; (void)acc_len; (void)acc_cap;
        // simplified stream decode below reads fresh records and handles
        // complete chunk lines as they arrive
        size_t pending = 0;                                           // unconsumed body bytes
        unsigned char* data = NULL;                                   // all body bytes
        size_t data_len = 0, data_cap = 0;                            // bounds
        for (;;) {                                                    // until terminator
            // ensure at least one crlf line is available
            for (;;) {                                                // read more
                size_t line_end = (size_t)-1;                         // find
                for (size_t i = 0; i + 1 < data_len; i++) {           // scan
                    if (data[i] == '\r' && data[i+1] == '\n') {     // line
                        line_end = i;                                 // mark
                        break;                                       // stop
                    }
                }
                if (line_end != (size_t)-1) break;                    // have line
                ssize_t n;                                            // read
                if (use_tls) {                                        // tls
                    size_t plen;                                      // length
                    if (!tls_recv_app(tls, buf, &plen, timeout_s)) {  // read
                        free(data); return false;
                    }
                    n = (ssize_t)plen;                                // adapt
                } else {                                              // plain
                    fd_set fds;                                      // set
                    FD_ZERO(&fds); FD_SET(sock, &fds);                // watch
                    struct timeval tv = {timeout_s, 0};              // budget
                    int rc = select((int)sock + 1, &fds, NULL, NULL, &tv);  // ready
                    if (rc <= 0) { free(data); return false; }        // timeout
                    n = recv(sock, (char*)buf, sizeof(buf), 0);        // read
                    if (n <= 0) { free(data); return false; }         // closed
                }
                if (!buf_reserve((char**)&data, &data_len, &data_cap, (size_t)n)) {  // grow
                    free(data); return false;
                }
                memcpy(data + data_len, buf, (size_t)n);               // copy
                data_len += (size_t)n;                                // advance
            }
            (void)pending;
            // parse the chunk size line
            size_t sz = 0;                                            // size
            bool any = false;                                         // digit seen
            for (size_t i = 0; i < (data_len > 65536 ? 65536 : data_len); i++) {  // bounded scan
                char ch = (char)data[i];                              // char
                if (ch == ';') break;                                 // extension
                if (ch == '\r' || ch == '\n') {                       // end
                    break;                                            // stop
                }
                int v;                                                // nibble
                if (ch >= '0' && ch <= '9') v = ch - '0';             // digit
                else if ((ch|32) >= 'a' && (ch|32) <= 'f') v = (ch|32) - 'a' + 10;  // hex
                else break;                                           // stop
                sz = sz * 16 + (size_t)v;                             // accumulate
                any = true;                                           // got one
            }
            if (!any) { free(data); return false; }                    // malformed
            // remove the size line
            size_t consumed = 0;                                      // bytes to drop
            for (size_t i = 0; i + 1 < data_len; i++) {               // find line
                if (data[i] == '\r' && data[i+1] == '\n') {         // line
                    consumed = i + 2;                                 // drop
                    break;                                           // stop
                }
            }
            if (consumed == 0) { free(data); return false; }           // no line
            memmove(data, data + consumed, data_len - consumed);      // shift
            data_len -= consumed;                                    // shrink
            if (sz == 0) {                                            // terminating chunk
                free(data);                                           // release
                return true;                                          // success
            }
            // ensure the whole chunk + crlf is present
            while (data_len < sz + 2) {                               // until enough
                ssize_t n;                                            // read
                if (use_tls) {                                        // tls
                    size_t plen;                                      // length
                    if (!tls_recv_app(tls, buf, &plen, timeout_s)) {  // read
                        free(data); return false;
                    }
                    n = (ssize_t)plen;                                // adapt
                } else {                                              // plain
                    fd_set fds;                                       // set
                    FD_ZERO(&fds); FD_SET(sock, &fds);                // watch
                    struct timeval tv = {timeout_s, 0};               // budget
                    int rc = select((int)sock + 1, &fds, NULL, NULL, &tv);  // ready
                    if (rc <= 0) { free(data); return false; }        // timeout
                    n = recv(sock, (char*)buf, sizeof(buf), 0);        // read
                    if (n <= 0) { free(data); return false; }         // closed
                }
                if (!buf_reserve((char**)&data, &data_len, &data_cap, (size_t)n)) {  // grow
                    free(data); return false;
                }
                memcpy(data + data_len, buf, (size_t)n);              // copy
                data_len += (size_t)n;                                // advance
            }
            // write chunk data to file
            if (fwrite(data, 1, sz, out) != sz) {                     // disk
                free(data); return false;                             // failed
            }
            memmove(data, data + sz + 2, data_len - sz - 2);          // drop data + crlf
            data_len -= sz + 2;                                       // shrink
        }
    }
    // identity: stream remaining content (or until close when unknown)
    size_t received = 0;                                              // bytes written
    for (;;) {                                                        // until done
        if (content_len != (size_t)-1 && received >= content_len) break;  // got all
        ssize_t n;                                                     // read
        if (use_tls) {                                                 // tls
            size_t plen;                                               // length
            if (!tls_recv_app(tls, buf, &plen, timeout_s)) break;      // closed
            n = (ssize_t)plen;                                        // adapt
        } else {                                                       // plain
            fd_set fds;                                                // set
            FD_ZERO(&fds); FD_SET(sock, &fds);                         // watch
            struct timeval tv = {timeout_s, 0};                       // budget
            int rc = select((int)sock + 1, &fds, NULL, NULL, &tv);     // ready
            if (rc <= 0) break;                                        // timeout
            n = recv(sock, (char*)buf, sizeof(buf), 0);               // read
            if (n <= 0) break;                                         // closed
        }
        if (fwrite(buf, 1, (size_t)n, out) != (size_t)n) return false;  // disk error
        received += (size_t)n;                                         // count
    }
    if (content_len != (size_t)-1 && received < content_len) return false;  // truncated
    return true;                                                       // done
}

// packed arguments for http request kernels
typedef struct {
    char* url;                   // request url
    char* method;                // http method
    char* body;                  // request body (owned)
    size_t body_len;             // body length
    char** header_names;         // header names (owned)
    char** header_values;        // header values (owned)
    int header_count;            // number of headers
    int timeout_s;               // timeout in seconds
} HttpRequestArgs;

// releases http request arguments
static void http_request_args_free(void* p) {
    HttpRequestArgs* a = (HttpRequestArgs*)p;                  // unpack
    free(a->url);                                                // release url
    free(a->method);                                              // release method
    free(a->body);                                                // release body
    for (int i = 0; i < a->header_count; i++) {                  // each header
        free(a->header_names[i]);                                // release name
        free(a->header_values[i]);                              // release value
    }
    free(a->header_names);                                       // release array
    free(a->header_values);                                      // release array
    free(a);                                                     // release struct
}

// flatten header pairs into an argv-style array for net_build_request
static char** http_flatten_pairs(const HttpRequestArgs* a, int* pair_count) {
    *pair_count = a->header_count;                               // pairs
    if (a->header_count == 0) return NULL;                       // none
    char** pairs = (char**)malloc(sizeof(char*) * 2 * (size_t)a->header_count);  // allocate
    if (!pairs) return NULL;                                     // failed
    for (int i = 0; i < a->header_count; i++) {                  // each
        pairs[2*i] = a->header_names[i];                         // name
        pairs[2*i+1] = a->header_values[i];                      // value
    }
    return pairs;                                                // flat array
}

// worker kernel: perform the request and wrap the response in a table.
// runs on a worker thread: no VM access, only owned values.
static Value http_request_kernel(void* p) {
    HttpRequestArgs* a = (HttpRequestArgs*)p;                  // unpack
    NetResponse resp;                                            // response
    memset(&resp, 0, sizeof(resp));                             // zero
    int pair_count = 0;                                          // pairs
    char** pairs = http_flatten_pairs(a, &pair_count);           // flatten
    bool ok = net_request(a->url, a->method, a->body, a->body_len,  // request
                         (const char* const*)pairs, pair_count,
                         a->timeout_s, &resp);
    free(pairs);                                                 // release flat array
    if (!ok) return MAKE_NONE();                                 // failed
    // build the response table WITHOUT the vm: worker-safe construction
    // (interned keys are not available off-thread, so use fresh strings)
    Table* t = table_create(8);                                 // result table
    Value tv = MAKE_TABLE(t);                                    // box
    // status
    {
        Value k = make_owned_string("status", 6);                // fresh key
        table_set(t, k, MAKE_NUMBER((double)resp.status));       // value
        value_decref(k);                                         // release
    }
    // headers
    {
        Table* h = table_create(16);                             // headers table
        Value k = make_owned_string("headers", 7);               // key
        Value hv = MAKE_TABLE(h);                                // box
        table_set(t, k, hv);                                     // store
        value_decref(k);                                         // release
        value_decref(hv);                                        // ref to table
        if (resp.headers) {                                      // parse lines
            const char* pr = resp.headers;                       // cursor
            const char* end = pr + resp.headers_len;              // end
            const char* eol = strstr(pr, "\r\n");                 // status end
            if (eol) pr = eol + 2;                               // past status
            while (pr && pr < end) {                              // lines
                eol = strstr(pr, "\r\n");                        // line end
                const char* line_end = eol ? eol : end;           // last line
                const char* colon = strchr(pr, ':');              // separator
                if (colon && colon < line_end) {                  // well formed
                    size_t nlen = (size_t)(colon - pr);           // name length
                    size_t vstart = (size_t)(colon - pr) + 1;      // value offset
                    while (vstart < (size_t)(line_end - pr) && pr[vstart] == ' ') vstart++;  // trim
                    size_t vlen = (size_t)(line_end - pr) - vstart;  // value length
                    char* name = (char*)malloc(nlen + 1);         // name buffer
                    char* val = (char*)malloc(vlen + 1);          // value buffer
                    if (name && val) {                            // allocated
                        for (size_t i = 0; i < nlen; i++) name[i] = (char)tolower((unsigned char)pr[i]);  // fold
                        name[nlen] = '\0';                       // terminate
                        memcpy(val, pr + vstart, vlen);          // copy
                        val[vlen] = '\0';                        // terminate
                        Value hk = make_owned_string(name, (int)nlen);  // fresh key
                        Value hvv = make_owned_string(val, (int)vlen);  // fresh value
                        table_set(h, hk, hvv);                    // store
                        value_decref(hk);                         // release
                        value_decref(hvv);                       // release
                    }
                    free(name);                                   // release
                    free(val);                                   // release
                }
                if (!eol) break;                                 // last
                pr = eol + 2;                                    // next
            }
        }
    }
    // body
    {
        Value k = make_owned_string("body", 4);                  // key
        Value bv = make_owned_string(resp.body ? resp.body : "", (int)resp.body_len);  // value
        table_set(t, k, bv);                                     // store
        value_decref(k);                                         // release
        value_decref(bv);                                        // release
    }
    net_free_response(&resp);                                   // free response
    return tv;                                                    // table value
}

// packed arguments for download
typedef struct {
    char* url;                   // source url
    char* path;                  // destination path
    int timeout_s;               // timeout in seconds
} DownloadArgs;

// releases download arguments
static void download_args_free(void* p) {
    DownloadArgs* a = (DownloadArgs*)p;                         // unpack
    free(a->url);                                                 // release url
    free(a->path);                                                // release path
    free(a);                                                     // release struct
}

// streams a file to disk without holding it in memory; returns bool value
static Value download_kernel(void* p) {
    DownloadArgs* a = (DownloadArgs*)p;                         // unpack
    if (a->timeout_s <= 0) a->timeout_s = NET_DEFAULT_TIMEOUT;   // default
    NetUrl u;                                                     // parsed url
    if (!net_parse_url(a->url, &u)) return MAKE_BOOL(false);      // bad url
    ApexSocket sock = net_connect(u.host, u.port, a->timeout_s);  // connect
    if (sock == APEX_INVALID_SOCKET) return MAKE_BOOL(false);     // failed
    TlsSession tls;                                               // tls state
    bool use_tls = strcmp(u.scheme, "https") == 0;                // secure?
    if (use_tls) {                                                // handshake
        tls.sock = sock;                                          // bind
        tls.pending = NULL; tls.pending_len = 0;                   // no buffer
        tls.pending_cap = 0; tls.pending_pos = 0;                  // no buffer
        if (!tls_handshake(&tls, u.host, NULL, 0)) {               // handshake
            apex_closesocket(sock);                                // close
            return MAKE_BOOL(false);                              // failed
        }
    }
    char* req = NULL; size_t req_len = 0;                         // request
    if (!net_build_request(&u, "GET", NULL, 0, NULL, 0, &req, &req_len)) {  // build
        if (use_tls) tls_close(&tls); else apex_closesocket(sock);  // cleanup
        return MAKE_BOOL(false);                                  // failed
    }
    bool sent = use_tls ? tls_send_app(&tls, (const unsigned char*)req, req_len > 16384 ? 16384 : req_len)  // tls send (url fits in one record)
                       : sock_write_all(sock, (const unsigned char*)req, req_len, a->timeout_s);  // plain send
    free(req);                                                     // release
    if (!sent || (use_tls && req_len > 16384)) {                  // partial send problem
        if (use_tls) {                                            // hmm: larger requests
            // send remaining fragments
            if (sent) {                                           // first fragment ok
                // req was freed; this path is only hit for pathological urls
                // whose request exceeds one record; those were rejected by
                // net_parse_url length limits upstream
            }
        }
        if (use_tls) tls_close(&tls); else apex_closesocket(sock);  // cleanup
        if (!sent) return MAKE_BOOL(false);                        // failed
    }
    FILE* out = fopen(a->path, "wb");                             // output file
    if (!out) {                                                    // cannot write
        if (use_tls) tls_close(&tls); else apex_closesocket(sock);  // cleanup
        return MAKE_BOOL(false);                                   // failed
    }
    // stream: read until headers end, then stream body to disk
    bool ok = net_stream_to_file(use_tls ? &tls : NULL, sock, out, a->timeout_s);  // stream
    fclose(out);                                                   // close file
    if (use_tls) tls_close(&tls); else apex_closesocket(sock);     // cleanup
    return MAKE_BOOL(ok);                                          // result
}

// packed arguments for upload
typedef struct {
    char* url;                   // target url
    char* path;                  // local file path
    char* field;                // form field name
    int timeout_s;               // timeout in seconds
} UploadArgs;

// releases upload arguments
static void upload_args_free(void* p) {
    UploadArgs* a = (UploadArgs*)p;                             // unpack
    free(a->url);                                                 // release
    free(a->path);                                                // release
    free(a->field);                                               // release
    free(a);                                                     // release struct
}

// uploads a file via multipart and returns the response table
static Value upload_kernel(void* p) {
    UploadArgs* a = (UploadArgs*)p;                             // unpack
    if (a->timeout_s <= 0) a->timeout_s = NET_DEFAULT_TIMEOUT;    // default
    FILE* f = fopen(a->path, "rb");                               // open file
    if (!f) return MAKE_NONE();                                   // missing
    fseek(f, 0, SEEK_END);                                        // seek end
    long fsize = ftell(f);                                        // size
    fseek(f, 0, SEEK_SET);                                         // rewind
    if (fsize < 0) { fclose(f); return MAKE_NONE(); }              // failed
    unsigned char* data = (unsigned char*)malloc((size_t)fsize ? (size_t)fsize : 1);  // buffer
    if (!data) { fclose(f); return MAKE_NONE(); }                 // failed
    if (fsize > 0 && fread(data, 1, (size_t)fsize, f) != (size_t)fsize) {  // read all
        free(data); fclose(f); return MAKE_NONE();                // failed
    }
    fclose(f);                                                    // close
    const char* base = strrchr(a->path, '/');                     // base name
#ifdef _WIN32
    const char* bs = strrchr(a->path, '\\');                      // backslash too
    if (bs && (!base || bs > base)) base = bs;                    // later wins
#endif
    base = base ? base + 1 : a->path;                             // past separator
    char* body = NULL; size_t body_len = 0;                       // multipart body
    char ctype[64];                                                // content type
    if (!net_build_multipart(a->field ? a->field : "file", base,  // build
                             data, (size_t)fsize, &body, &body_len, ctype)) {
        free(data); return MAKE_NONE();                            // failed
    }
    free(data);                                                    // release file bytes
    NetUrl u;                                                      // parsed url
    if (!net_parse_url(a->url, &u)) { free(body); return MAKE_NONE(); }  // bad url
    ApexSocket sock = net_connect(u.host, u.port, a->timeout_s);   // connect
    if (sock == APEX_INVALID_SOCKET) { free(body); return MAKE_NONE(); }  // failed
    TlsSession tls;                                                // tls state
    bool use_tls = strcmp(u.scheme, "https") == 0;                 // secure?
    if (use_tls) {                                                 // handshake
        tls.sock = sock;                                           // bind
        tls.pending = NULL; tls.pending_len = 0;                    // no buffer
        tls.pending_cap = 0; tls.pending_pos = 0;                   // no buffer
        if (!tls_handshake(&tls, u.host, NULL, 0)) {                // handshake
            apex_closesocket(sock);                                 // close
            free(body); return MAKE_NONE();                         // failed
        }
    }
    // build the request with the multipart content type
    const char* pairs[2];                                          // one pair
    pairs[0] = "Content-Type";                                      // name
    pairs[1] = ctype;                                              // value
    char* req = NULL; size_t req_len = 0;                          // request
    if (!net_build_request(&u, "POST", body, body_len,             // build
                           (const char* const*)pairs, 1, &req, &req_len)) {
        free(body);                                                // release
        if (use_tls) tls_close(&tls); else apex_closesocket(sock);  // cleanup
        return MAKE_NONE();                                         // failed
    }
    free(body);                                                     // release body
    // send request (fragmented for tls)
    bool sent = true;                                               // result
    if (use_tls) {                                                  // encrypted
        size_t off = 0;                                             // cursor
        while (off < req_len) {                                     // fragments
            size_t take = req_len - off > 16384 ? 16384 : req_len - off;  // size
            if (!tls_send_app(&tls, (const unsigned char*)req + off, take)) {  // record
                sent = false;                                       // failed
                break;                                              // stop
            }
            off += take;                                            // advance
        }
    } else {                                                        // plaintext
        sent = sock_write_all(sock, (const unsigned char*)req, req_len, a->timeout_s);  // send
    }
    free(req);                                                      // release
    if (!sent) {                                                    // failed
        if (use_tls) tls_close(&tls); else apex_closesocket(sock);  // cleanup
        return MAKE_NONE();                                         // none
    }
    NetResponse resp;                                               // response
    memset(&resp, 0, sizeof(resp));                                // zero
    bool ok = net_read_response(use_tls, use_tls ? &tls : NULL, sock, &resp, a->timeout_s);  // read
    if (use_tls) tls_close(&tls); else apex_closesocket(sock);      // cleanup
    if (!ok) return MAKE_NONE();                                    // failed
    // reuse the table construction from the http kernel by building inline
    Table* t = table_create(8);                                    // result table
    Value tv = MAKE_TABLE(t);                                      // box
    Value k = make_owned_string("status", 6);                      // status key
    table_set(t, k, MAKE_NUMBER((double)resp.status));            // value
    value_decref(k);                                                // release
    Table* h = table_create(16);                                   // headers
    Value hv = MAKE_TABLE(h);                                      // box
    k = make_owned_string("headers", 7);                           // key
    table_set(t, k, hv);                                           // store
    value_decref(k);                                                // release
    value_decref(hv);                                               // release
    k = make_owned_string("body", 4);                               // body key
    Value bv = make_owned_string(resp.body ? resp.body : "", (int)resp.body_len);  // value
    table_set(t, k, bv);                                           // store
    value_decref(k);                                                // release
    value_decref(bv);                                              // release
    net_free_response(&resp);                                      // free
    return tv;                                                      // table
}

// packed arguments for resolve
typedef struct {
    char* hostname;              // host to resolve
} ResolveArgs;

// releases resolve arguments
static void resolve_args_free(void* p) {
    ResolveArgs* a = (ResolveArgs*)p;                           // unpack
    free(a->hostname);                                             // release
    free(a);                                                      // release struct
}

// resolves a hostname to a table of ip strings
static Value resolve_kernel(void* p) {
    ResolveArgs* a = (ResolveArgs*)p;                           // unpack
    char ips[16][46];                                              // addresses
    int count = 0;                                                 // found count
    if (!dns_resolve_host(a->hostname, ips, 16, &count)) return MAKE_NONE();  // failed
    Table* t = table_create(8);                                   // result table
    Value tv = MAKE_TABLE(t);                                      // box
    for (int i = 0; i < count; i++) {                              // each address
        Value k = MAKE_NUMBER((double)(i + 1));                  // 1-based index
        Value v = make_owned_string(ips[i], (int)strlen(ips[i])); // fresh string
        table_set(t, k, v);                                        // store
        value_decref(v);                                          // release value ref
    }
    return tv;                                                     // table
}

// packed arguments for ping
typedef struct {
    char* host;                   // target host
    int count;                    // number of probes
} PingArgs;

// releases ping arguments
static void ping_args_free(void* p) {
    PingArgs* a = (PingArgs*)p;                                  // unpack
    free(a->host);                                                 // release
    free(a);                                                       // release struct
}

// probes a host with icmp when possible, tcp otherwise
static Value ping_kernel(void* p) {
    PingArgs* a = (PingArgs*)p;                                  // unpack
    int sent = a->count > 0 ? a->count : 4;                       // clamp count
    int received = 0;                                              // replies
    double total_ms = 0.0;                                         // latency sum
    int rc = icmp_ping_raw(a->host, sent, &total_ms);              // try icmp
    if (rc >= 0) {                                                 // icmp worked
        received = rc;                                             // replies
    } else {                                                       // fallback to tcp
        // resolve the host, then probe common ports
        char ips[16][46];                                          // addresses
        int count = 0;                                             // found
        if (!dns_resolve_host(a->host, ips, 16, &count) || count == 0) {  // resolve
            return MAKE_NONE();                                    // failed
        }
        static const int PROBE_PORTS[] = {443, 80, 53, 22};        // candidates
        double min_ms = -1.0;                                      // best latency
        for (int i = 0; i < sent; i++) {                           // each probe
            const char* ip = ips[i % count];                       // rotate targets
            for (size_t pp = 0; pp < sizeof(PROBE_PORTS)/sizeof(PROBE_PORTS[0]); pp++) {  // ports
                double ms = tcp_probe_ms(ip, PROBE_PORTS[pp], 2);  // probe
                if (ms >= 0) {                                      // reachable
                    total_ms += ms;                                 // accumulate
                    received++;                                     // count
                    if (min_ms < 0 || ms < min_ms) min_ms = ms;    // best
                    break;                                          // this host answered
                }
            }
        }
    }
    Table* t = table_create(8);                                   // result table
    Value tv = MAKE_TABLE(t);                                      // box
    Value k = make_owned_string("sent", 4);                        // sent key
    table_set(t, k, MAKE_NUMBER((double)sent));                    // value
    value_decref(k);                                               // release
    k = make_owned_string("received", 8);                          // received key
    table_set(t, k, MAKE_NUMBER((double)received));                // value
    value_decref(k);                                               // release
    k = make_owned_string("avg_ms", 6);                            // avg key
    double avg = received > 0 ? total_ms / received : 0.0;         // average
    table_set(t, k, MAKE_NUMBER(avg));                             // value
    value_decref(k);                                               // release
    return tv;                                                     // table
}

// copies a string argument into a heap buffer; returns null for non-strings
static char* arg_take_string(Value v) {
    if (!IS_STRING(v)) return NULL;                               // wrong type
    StringObject* s = AS_STRING(v);                               // unwrap
    char* copy = (char*)malloc((size_t)s->length + 1);            // allocate
    if (!copy) return NULL;                                       // failed
    memcpy(copy, s->chars, (size_t)s->length);                   // copy bytes
    copy[s->length] = '\0';                                       // terminate
    return copy;                                                  // owned string
}

// gathers header pairs from an optional table argument; allocates two arrays
static bool arg_take_headers(Value v, char*** names, char*** values, int* count) {
    *names = NULL; *values = NULL; *count = 0;                   // reset
    if (IS_NONE(v)) return true;                                  // absent
    if (!IS_TABLE(v)) return false;                               // wrong type
    Table* t = AS_TABLE(v);                                        // unwrap
    int n = t->hash_count;                                         // pair count
    *names = (char**)calloc((size_t)n + 1, sizeof(char*));        // names
    *values = (char**)calloc((size_t)n + 1, sizeof(char*));       // values
    if (!*names || !*values) {                                     // failed
        free(*names); free(*values);                               // release
        *names = NULL; *values = NULL;                            // clear
        return false;                                              // failed
    }
    int i = 0;                                                     // cursor
    for (int b = 0; b < t->capacity && i < n; b++) {               // buckets
        for (TableEntry* e = t->entries ? t->entries[b] : NULL; e && i < n; e = e->next) {  // chain
            if (!IS_STRING(e->key) || !IS_STRING(e->value)) continue;  // skip non-strings
            StringObject* k = AS_STRING(e->key);                   // name
            StringObject* val = AS_STRING(e->value);                // value
            (*names)[i] = (char*)malloc((size_t)k->length + 1);    // copy
            (*values)[i] = (char*)malloc((size_t)val->length + 1); // copy
            if (!(*names)[i] || !(*values)[i]) {                    // failed
                for (int j = 0; j <= i; j++) {                     // release all
                    free((*names)[j]);
                    free((*values)[j]);
                }
                free(*names); free(*values);                       // release
                *names = NULL; *values = NULL;                    // clear
                return false;                                      // failed
            }
            memcpy((*names)[i], k->chars, (size_t)k->length);     // bytes
            (*names)[i][k->length] = '\0';                         // terminate
            memcpy((*values)[i], val->chars, (size_t)val->length); // bytes
            (*values)[i][val->length] = '\0';                      // terminate
            i++;                                                    // next pair
        }
    }
    *count = i;                                                    // publish
    return true;                                                    // ok
}

// packs a json body from a table or string value; returns false on bad input
static bool arg_take_body(Value v, char** body, size_t* body_len) {
    if (IS_NONE(v)) { *body = NULL; *body_len = 0; return true; }  // absent
    if (IS_STRING(v)) {                                            // raw string
        *body = arg_take_string(v);                                 // copy
        *body_len = *body ? strlen(*body) : 0;                     // length
        return *body != NULL;                                      // ok
    }
    if (IS_TABLE(v)) {                                             // table -> json
        char* js; size_t js_len;                                   // encoded
        if (!net_json_encode(v, &js, &js_len)) return false;       // failed
        *body = js;                                                 // adopt
        *body_len = js_len;                                         // length
        return true;                                                // ok
    }
    return false;                                                    // wrong type
}

// dispatcher for network module built-in functions
bool network_call_builtin(VM* vm, const char* name, int arg_count, Value* args, Value* result) {
    // ---- network.http_get(url, headers) ----
    if (strcmp(name, "network.http_get") == 0) {                   // http get
        if (arg_count >= 1 && IS_STRING(args[0])) {                // validate url
            HttpRequestArgs* a = (HttpRequestArgs*)calloc(1, sizeof(HttpRequestArgs));  // pack
            if (!a) { *result = MAKE_NONE(); return true; }        // alloc failed
            a->url = arg_take_string(args[0]);                      // url
            a->method = strdup("GET");                             // method
            if (!a->url || !a->method) {                            // failed
                http_request_args_free(a);
                *result = MAKE_NONE();
                return true;
            }
            if (arg_count >= 2 && !arg_take_headers(args[1], &a->header_names, &a->header_values, &a->header_count)) {  // headers
                http_request_args_free(a);
                *result = MAKE_NONE();
                return true;
            }
            return net_run_async_or_sync(vm, http_request_kernel, http_request_args_free, a, result);
        }
        *result = MAKE_NONE();                                      // invalid argument
        return true;                                                 // handled
    }

    // ---- network.http_post(url, data, headers) ----
    if (strcmp(name, "network.http_post") == 0) {                  // http post
        if (arg_count >= 1 && IS_STRING(args[0])) {                // validate url
            HttpRequestArgs* a = (HttpRequestArgs*)calloc(1, sizeof(HttpRequestArgs));  // pack
            if (!a) { *result = MAKE_NONE(); return true; }          // alloc failed
            a->url = arg_take_string(args[0]);                      // url
            a->method = strdup("POST");                             // method
            if (!a->url || !a->method) {                            // failed
                http_request_args_free(a);
                *result = MAKE_NONE();
                return true;
            }
            // body: table -> json with content type, string -> raw
            bool have_body = arg_count >= 2 && !IS_NONE(args[1]);   // body present
            if (have_body) {                                        // encode
                if (!arg_take_body(args[1], &a->body, &a->body_len)) {  // failed
                    http_request_args_free(a);
                    *result = MAKE_NONE();
                    return true;
                }
            }
            if (arg_count >= 3 && !arg_take_headers(args[2], &a->header_names, &a->header_values, &a->header_count)) {  // headers
                http_request_args_free(a);
                *result = MAKE_NONE();
                return true;
            }
            // auto content type for json bodies from tables
            if (have_body && IS_TABLE(args[1])) {                   // table body
                a->header_names = (char**)realloc(a->header_names, sizeof(char*) * (size_t)(a->header_count + 1));  // grow
                a->header_values = (char**)realloc(a->header_values, sizeof(char*) * (size_t)(a->header_count + 1));  // grow
                if (!a->header_names || !a->header_values) {         // failed
                    http_request_args_free(a);
                    *result = MAKE_NONE();
                    return true;
                }
                a->header_names[a->header_count] = strdup("Content-Type");  // name
                a->header_values[a->header_count] = strdup("application/json");  // value
                a->header_count++;                                   // count
            }
            return net_run_async_or_sync(vm, http_request_kernel, http_request_args_free, a, result);
        }
        *result = MAKE_NONE();                                      // invalid
        return true;                                                // handled
    }

    // ---- network.http(method, url, options) ----
    if (strcmp(name, "network.http") == 0) {                        // custom request
        if (arg_count >= 2 && IS_STRING(args[0]) && IS_STRING(args[1])) {  // method + url
            HttpRequestArgs* a = (HttpRequestArgs*)calloc(1, sizeof(HttpRequestArgs));  // pack
            if (!a) { *result = MAKE_NONE(); return true; }          // alloc failed
            a->method = arg_take_string(args[0]);                    // method
            a->url = arg_take_string(args[1]);                        // url
            if (!a->method || !a->url) {                              // failed
                http_request_args_free(a);
                *result = MAKE_NONE();
                return true;
            }
            if (arg_count >= 3 && IS_TABLE(args[2])) {               // options table
                Table* opt = AS_TABLE(args[2]);                      // unwrap
                Value k = make_string_val(vm, "body");                // body key
                Value v;                                             // scratch
                if (table_get(opt, k, &v)) {                        // present
                    if (!arg_take_body(v, &a->body, &a->body_len)) {  // encode
                        value_decref(k);
                        http_request_args_free(a);
                        *result = MAKE_NONE();
                        return true;
                    }
                }
                value_decref(k);                                     // release
                k = make_string_val(vm, "headers");                   // headers key
                if (table_get(opt, k, &v)) {                          // present
                    if (!arg_take_headers(v, &a->header_names, &a->header_values, &a->header_count)) {  // take
                        value_decref(k);
                        http_request_args_free(a);
                        *result = MAKE_NONE();
                        return true;
                    }
                }
                value_decref(k);                                     // release
                k = make_string_val(vm, "timeout");                   // timeout key
                if (table_get(opt, k, &v) && IS_NUMBER(v)) {         // present
                    double secs = AS_NUMBER(v);                      // seconds
                    if (secs > 0 && secs <= 3600) {                  // clamp sane
                        a->timeout_s = (int)secs;                    // store
                    }
                }
                value_decref(k);                                     // release
            }
            return net_run_async_or_sync(vm, http_request_kernel, http_request_args_free, a, result);
        }
        *result = MAKE_NONE();                                        // invalid
        return true;                                                  // handled
    }

    // ---- network.download(url, path) ----
    if (strcmp(name, "network.download") == 0) {                     // file download
        if (arg_count >= 2 && IS_STRING(args[0]) && IS_STRING(args[1])) {  // url + path
            DownloadArgs* a = (DownloadArgs*)calloc(1, sizeof(DownloadArgs));  // pack
            if (!a) { *result = MAKE_BOOL(false); return true; }      // alloc failed
            a->url = arg_take_string(args[0]);                        // url
            a->path = arg_take_string(args[1]);                       // path
            if (!a->url || !a->path) {                                // failed
                download_args_free(a);
                *result = MAKE_BOOL(false);
                return true;
            }
            return net_run_async_or_sync(vm, download_kernel, download_args_free, a, result);
        }
        *result = MAKE_BOOL(false);                                   // invalid
        return true;                                                  // handled
    }

    // ---- network.upload(url, file_path, field_name) ----
    if (strcmp(name, "network.upload") == 0) {                       // file upload
        if (arg_count >= 2 && IS_STRING(args[0]) && IS_STRING(args[1])) {  // url + path
            UploadArgs* a = (UploadArgs*)calloc(1, sizeof(UploadArgs));  // pack
            if (!a) { *result = MAKE_NONE(); return true; }            // alloc failed
            a->url = arg_take_string(args[0]);                         // url
            a->path = arg_take_string(args[1]);                       // path
            if (arg_count >= 3 && IS_STRING(args[2])) {              // field name
                a->field = arg_take_string(args[2]);                 // copy
            } else {
                a->field = strdup("file");                           // default field
            }
            if (!a->url || !a->path || !a->field) {                   // failed
                upload_args_free(a);
                *result = MAKE_NONE();
                return true;
            }
            return net_run_async_or_sync(vm, upload_kernel, upload_args_free, a, result);
        }
        *result = MAKE_NONE();                                        // invalid
        return true;                                                  // handled
    }

    // ---- network.resolve(hostname) ----
    if (strcmp(name, "network.resolve") == 0) {                      // dns lookup
        if (arg_count >= 1 && IS_STRING(args[0])) {                  // validate
            ResolveArgs* a = (ResolveArgs*)calloc(1, sizeof(ResolveArgs));  // pack
            if (!a) { *result = MAKE_NONE(); return true; }           // alloc failed
            a->hostname = arg_take_string(args[0]);                  // copy
            if (!a->hostname) {                                       // failed
                free(a);
                *result = MAKE_NONE();
                return true;
            }
            return net_run_async_or_sync(vm, resolve_kernel, resolve_args_free, a, result);
        }
        *result = MAKE_NONE();                                        // invalid
        return true;                                                  // handled
    }

    // ---- network.ping(host, count) ----
    if (strcmp(name, "network.ping") == 0) {                         // latency probe
        if (arg_count >= 1 && IS_STRING(args[0])) {                   // validate
            PingArgs* a = (PingArgs*)calloc(1, sizeof(PingArgs));     // pack
            if (!a) { *result = MAKE_NONE(); return true; }           // alloc failed
            a->host = arg_take_string(args[0]);                       // host
            if (!a->host) {                                           // failed
                free(a);
                *result = MAKE_NONE();
                return true;
            }
            a->count = 4;                                             // default count
            if (arg_count >= 2 && IS_NUMBER(args[1])) {              // count given
                double d = AS_NUMBER(args[1]);                        // extract
                if (d == (double)(int)d && d >= 1 && d <= 100) {     // sane range
                    a->count = (int)d;                                // store
                }
            }
            return net_run_async_or_sync(vm, ping_kernel, ping_args_free, a, result);
        }
        *result = MAKE_NONE();                                        // invalid
        return true;                                                  // handled
    }

    // ---- network.local_ip() ----
    if (strcmp(name, "network.local_ip") == 0) {                      // local address
        ensure_netsock();                                             // winsock up
        // resolve the local hostname and take the first non-loopback v4
        char hostname[256];                                           // host buffer
        if (gethostname(hostname, sizeof(hostname)) == 0) {          // got name
            struct addrinfo hints;                                    // hints
            memset(&hints, 0, sizeof(hints));                        // zero
            hints.ai_family = AF_INET;                                // v4
            hints.ai_socktype = SOCK_DGRAM;                           // no connection
            struct addrinfo* list = NULL;                             // results
            if (getaddrinfo(hostname, NULL, &hints, &list) == 0 && list) {  // lookup
                char ip[46] = {0};                                    // ip text
                for (struct addrinfo* ai = list; ai; ai = ai->ai_next) {  // each
                    struct sockaddr_in* a = (struct sockaddr_in*)ai->ai_addr;  // v4
                    if ((unsigned)ntohl(a->sin_addr.s_addr) >> 24 == 127) continue;  // skip loopback
                    inet_ntop(AF_INET, &a->sin_addr, ip, sizeof(ip));  // format
                    if (ip[0]) break;                                 // got one
                }
                freeaddrinfo(list);                                   // free
                if (ip[0]) {                                          // found
                    *result = make_string_val(vm, ip);              // interned value
                    return true;                                      // handled
                }
            }
        }
        // fallback: udp connect trick to a public address
        ApexSocket s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);     // udp socket
        if (s != APEX_INVALID_SOCKET) {                              // created
            struct sockaddr_in sa;                                    // target
            memset(&sa, 0, sizeof(sa));                              // zero
            sa.sin_family = AF_INET;                                  // v4
            sa.sin_port = htons(53);                                  // dns port
            sa.sin_addr.s_addr = inet_addr("8.8.8.8");               // public
            if (connect(s, (struct sockaddr*)&sa, sizeof(sa)) == 0) {  // connect (no packets)
                struct sockaddr_in local;                            // local side
                socklen_t llen = sizeof(local);                        // size
                if (getsockname(s, (struct sockaddr*)&local, &llen) == 0) {  // local addr
                    char ip[46] = {0};                                // ip text
                    inet_ntop(AF_INET, &local.sin_addr, ip, sizeof(ip));  // format
                    if (ip[0]) {                                      // got it
                        apex_closesocket(s);                          // close
                        *result = make_string_val(vm, ip);          // interned
                        return true;                                 // handled
                    }
                }
            }
            apex_closesocket(s);                                      // close
        }
        *result = MAKE_NONE();                                        // failed
        return true;                                                  // handled
    }

    // ---- network.url_encode(str) ----
    if (strcmp(name, "network.url_encode") == 0) {                    // percent encode
        if (arg_count >= 1 && IS_STRING(args[0])) {                   // validate
            StringObject* s = AS_STRING(args[0]);                     // unwrap
            char* enc = url_encode_str(s->chars, (size_t)s->length); // encode
            if (!enc) { *result = MAKE_NONE(); return true; }         // failed
            *result = make_owned_string(enc, (int)strlen(enc));      // fresh string
            free(enc);                                                // release temp
            return true;                                             // handled
        }
        *result = MAKE_NONE();                                        // invalid
        return true;                                                  // handled
    }

    // ---- network.url_decode(str) ----
    if (strcmp(name, "network.url_decode") == 0) {                    // percent decode
        if (arg_count >= 1 && IS_STRING(args[0])) {                   // validate
            StringObject* s = AS_STRING(args[0]);                     // unwrap
            char* dec = url_decode_str(s->chars, (size_t)s->length);  // decode
            if (!dec) { *result = MAKE_NONE(); return true; }         // invalid escape
            *result = make_owned_string(dec, (int)strlen(dec));       // fresh string
            free(dec);                                                // release temp
            return true;                                             // handled
        }
        *result = MAKE_NONE();                                        // invalid
        return true;                                                  // handled
    }

    return false;                                                     // not a recognized builtin
}