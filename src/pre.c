#include "evm.h"
#include <blst.h>
#include <mcl/bn_c384_256.h>
#include <openssl/ec.h>
#include <openssl/obj_mac.h>
#include <openssl/ripemd.h>
#include <openssl/sha.h>
#include <pthread.h>
#include <secp256k1_recovery.h>
int pre_id(int h, U addr) {
  if (addr == 256 && h >= Osaka)
    return 256;
  return addr <= (U)(h >= Prague      ? 17
                     : h >= Cancun    ? 10
                     : h >= Istanbul  ? 9
                     : h >= Byzantium ? 8
                                      : 4)
             ? (int)addr
             : 0;
}
U recover(const B *hash, int parity, U r, U s) {
  B buf[65];
  store(buf, r);
  store(buf + 32, s);
  secp256k1_ecdsa_recoverable_signature sig;
  secp256k1_pubkey pub;
  size_t n = 65;
  const secp256k1_context *ctx = secp256k1_context_static;
  if (parity < 0 || parity > 1 ||
      !secp256k1_ecdsa_recoverable_signature_parse_compact(ctx, &sig, buf,
                                                           parity) ||
      !secp256k1_ecdsa_recover(ctx, &pub, &sig, hash) ||
      !secp256k1_ec_pubkey_serialize(ctx, buf, &n, &pub,
                                     SECP256K1_EC_UNCOMPRESSED))
    return 0;
  return keccak(buf + 1, 64) & MASK;
}
typedef struct {
  EC_KEY *key;
  EC_POINT *point;
} P256Cache;
static pthread_key_t p256_key;
static pthread_once_t p256_once = PTHREAD_ONCE_INIT;
static void free_p256(void *arg) {
  P256Cache *cache = arg;
  EC_POINT_free(cache->point);
  EC_KEY_free(cache->key);
  *cache = (P256Cache){0};
}
static void init_p256_key(void) {
  if (pthread_key_create(&p256_key, free_p256))
    abort();
}
// P-256 has cofactor one, so a point with coordinates below the field prime
// that satisfies the curve equation is a valid public key. That skips the
// order multiplication EC_KEY_check_key performs. The key object is reused.
static bool p256(B *p) {
  static _Thread_local P256Cache cache;
  if (!cache.key) {
    cache.key = EC_KEY_new_by_curve_name(NID_X9_62_prime256v1);
    if (!cache.key ||
        !(cache.point = EC_POINT_new(EC_KEY_get0_group(cache.key))) ||
        pthread_once(&p256_once, init_p256_key) ||
        pthread_setspecific(p256_key, &cache))
      abort();
  }
  EC_KEY *k = cache.key;
  EC_POINT *q = cache.point;
  U prime = hex("ffffffff00000001000000000000000000000000fffffffffffffffffffff"
                "fff");
  if (load(p + 96, 32) >= prime || load(p + 128, 32) >= prime)
    return false;
  ECDSA_SIG *s = ECDSA_SIG_new();
  BIGNUM *x = BN_bin2bn(p + 96, 32, NULL), *y = BN_bin2bn(p + 128, 32, NULL);
  if (!s || !x || !y ||
      !ECDSA_SIG_set0(s, BN_bin2bn(p + 32, 32, NULL),
                      BN_bin2bn(p + 64, 32, NULL)))
    abort();
  bool ok = EC_POINT_set_affine_coordinates(EC_KEY_get0_group(k), q, x, y,
                                            NULL) &&
            EC_KEY_set_public_key(k, q) && ECDSA_do_verify(p, 32, s, k) == 1;
  BN_free(x);
  BN_free(y);
  ECDSA_SIG_free(s);
  return ok;
}
#define BAD ((Result){0})
#define PAY(x)                                                                 \
  do {                                                                         \
    U charge_ = (x);                                                           \
    if (charge_ > (U)gas)                                                      \
      return BAD;                                                              \
    gas -= (Gas)charge_;                                                       \
  } while (0)
#define OUT(p, n) ((Result){1, gas, dupbytes(&w->arena, p, n)})
static Result modexp(World *w, Bytes in, Gas gas, B *buf) {
  U b = load(buf, 32), e = load(buf + 32, 32), m = load(buf + 64, 32);
  int h = w->fork;
  if (h >= Osaka && (b > 1024 || e > 1024 || m > 1024))
    return BAD;
  if (h < Osaka && !b && !m) {
    PAY(h >= Berlin ? 200 : 0);
    return OUT(NULL, 0);
  }
  if ((b | e | m) > UINT32_MAX)
    return BAD;
  U head = 0;
  for (size_t i = 0; i < MIN(e, 32); i++) {
    size_t j = 96 + (size_t)b + i;
    head = head << 8 | (j < in.n ? in.p[j] : 0);
  }
  U it = (e > 32 ? (e - 32) * (h >= Osaka ? 16 : 8) : 0) +
         (head ? 255 - clz(head) : 0);
  if (!it)
    it = 1;
  U n = b > m ? b : m, z = (n + 7) >> 3, fee;
  if (h >= Osaka) {
    fee = (n <= 32 ? 16 : 2 * z * z) * it;
    if (fee < 500)
      fee = 500;
  } else if (h >= Berlin) {
    fee = divide(z * z * it, 3, false);
    if (fee < 200)
      fee = 200;
  } else {
    U c = n <= 64     ? n * n
          : n <= 1024 ? (n * n >> 2) + 96 * n - 3072
                      : (n * n >> 4) + 480 * n - 199680;
    fee = divide(c * it, 20, false);
  }
  PAY(fee);
  if (!m)
    return OUT(NULL, 0);
  B *out = alloc(&w->arena, m);
  memset(out, 0, m);
  if (96 + b + e < in.n) {
    mpz_t t[3];
    size_t pos = 96, lens[] = {b, e, m};
    for (int i = 0; i < 3; i++) {
      size_t len = lens[i], have = MIN(len, in.n - pos);
      mpz_init(t[i]);
      mpz_import(t[i], have, 1, 1, 1, 0, in.p + pos);
      mpz_mul_2exp(t[i], t[i], 8 * (len - have));
      pos += len;
    }
    if (mpz_sgn(t[2])) {
      mpz_powm(t[0], t[0], t[1], t[2]);
      mpz_export(out + (size_t)m - (mpz_sizeinbase(t[0], 2) + 7) / 8, NULL, 1,
                 1, 1, 0, t[0]);
    }
    for (int i = 0; i < 3; i++)
      mpz_clear(t[i]);
  }
  return (Result){1, gas, SPAN(out, m)};
}
static void blake(B *out, B *p, uint32_t rounds) {
  static const uint64_t iv[] = {0x6a09e667f3bcc908, 0xbb67ae8584caa73b,
                                0x3c6ef372fe94f82b, 0xa54ff53a5f1d36f1,
                                0x510e527fade682d1, 0x9b05688c2b3e6c1f,
                                0x1f83d9abfb41bd6b, 0x5be0cd19137e2179};
  static const B sigma[10][16] = {
      {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
      {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3},
      {11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4},
      {7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8},
      {9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13},
      {2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9},
      {12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11},
      {13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10},
      {6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5},
      {10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0}};
  uint64_t h[8], v[16], m[16], t[2];
  memcpy(h, p + 4, 64);
  memcpy(m, p + 68, 128);
  memcpy(t, p + 196, 16);
  memcpy(v, h, 64);
  memcpy(v + 8, iv, 64);
  v[12] ^= t[0];
  v[13] ^= t[1];
  if (p[212])
    v[14] = ~v[14];
  for (uint32_t i = 0; i < rounds; i++) {
    const B *s = sigma[i % 10];
    for (int j = 0; j < 8; j++) {
      int a = j % 4, b = 4 + (a + (j >= 4)) % 4, c = 8 + (a + 2 * (j >= 4)) % 4,
          d = 12 + (a + 3 * (j >= 4)) % 4;
      v[a] += v[b] + m[s[j * 2]];
      v[d] = __builtin_rotateright64(v[d] ^ v[a], 32);
      v[c] += v[d];
      v[b] = __builtin_rotateright64(v[b] ^ v[c], 24);
      v[a] += v[b] + m[s[j * 2 + 1]];
      v[d] = __builtin_rotateright64(v[d] ^ v[a], 16);
      v[c] += v[d];
      v[b] = __builtin_rotateright64(v[b] ^ v[c], 63);
    }
  }
  for (int i = 0; i < 8; i++)
    h[i] ^= v[i] ^ v[i + 8];
  memcpy(out, h, 64);
}
static pthread_once_t bn_once = PTHREAD_ONCE_INIT, kzg_once = PTHREAD_ONCE_INIT;
static void init_bn(void) {
  if (mclBn_init(MCL_BN_SNARK1, MCLBN_COMPILED_TIME_VAR))
    abort();
  // g2() checks the subgroup once, explicitly.
  mclBn_verifyOrderG2(0);
}
static bool fp(mclBnFp *x, B *p) {
  return load(p, 32) < hex("30644e72e131a029b85045b68181585d97816a916871ca8d3c2"
                           "08c16d87cfd47") &&
         !mclBnFp_setBigEndianMod(x, p, 32);
}
static bool zero(B *p, size_t n) {
  for (size_t i = 0; i < n; i++)
    if (p[i])
      return false;
  return true;
}
static bool g1(mclBnG1 *q, B *p) {
  if (zero(p, 64)) {
    mclBnG1_clear(q);
    return true;
  }
  mclBnFp_setInt(&q->z, 1);
  return fp(&q->x, p) && fp(&q->y, p + 32) && mclBnG1_isValid(q);
}
static bool g2(mclBnG2 *q, B *p) {
  if (zero(p, 128)) {
    mclBnG2_clear(q);
    return true;
  }
  mclBnFp2_clear(&q->z);
  mclBnFp_setInt(&q->z.d[0], 1);
  return fp(&q->x.d[1], p) && fp(&q->x.d[0], p + 32) &&
         fp(&q->y.d[1], p + 64) && fp(&q->y.d[0], p + 96) &&
         mclBnG2_isValid(q) && mclBnG2_isValidOrder(q);
}
static Result bn(World *w, int id, Bytes in, Gas gas, B *buf) {
  pthread_once(&bn_once, init_bn);
  bool cheap = w->fork >= Istanbul;
  B out[64] = {0};
  mclBnG1 a, b;
  if (id == 8) {
    if (in.n % 192)
      return BAD;
    PAY((cheap ? 45000 : 100000) + (cheap ? 34000 : 80000) * (in.n / 192));
    // One shared Miller loop over every pair with two finite points.
    size_t pairs = 0;
    mclBnG1 *ps = alloc(&w->arena, (in.n / 192 + 1) * sizeof(mclBnG1));
    mclBnG2 *qs = alloc(&w->arena, (in.n / 192 + 1) * sizeof(mclBnG2));
    for (size_t i = 0; i < in.n; i += 192) {
      if (!g1(&ps[pairs], in.p + i) || !g2(&qs[pairs], in.p + i + 64))
        return BAD;
      pairs += !mclBnG1_isZero(&ps[pairs]) && !mclBnG2_isZero(&qs[pairs]);
    }
    mclBnGT acc;
    mclBnGT_setInt(&acc, 1);
    if (pairs) {
      mclBn_millerLoopVec(&acc, ps, qs, pairs);
      mclBn_finalExp(&acc, &acc);
    }
    out[31] = mclBnGT_isOne(&acc);
    return OUT(out, 32);
  }
  PAY(id == 6 ? (cheap ? 150 : 500) : (cheap ? 6000 : 40000));
  if (!g1(&a, buf))
    return BAD;
  if (id == 6) {
    if (!g1(&b, buf + 64))
      return BAD;
    mclBnG1_add(&a, &a, &b);
  } else {
    mclBnFr scalar;
    if (mclBnFr_setBigEndianMod(&scalar, buf + 64, 32))
      return BAD;
    mclBnG1_mul(&a, &a, &scalar);
  }
  if (!mclBnG1_isZero(&a)) {
    mclBnG1_normalize(&a, &a);
    B le[64];
    if (mclBnFp_serialize(le, 32, &a.x) != 32 ||
        mclBnFp_serialize(le + 32, 32, &a.y) != 32)
      abort();
    for (int i = 0; i < 64; i++)
      out[i] = le[i ^ 31];
  }
  return OUT(out, 64);
}
// The packaged c-kzg archive omits the setup and eip4844 header directories.
// Keep the settings opaque and aligned for the library's process lifetime.
static _Alignas(64) B settings[65536];
extern int load_trusted_setup_file(void *, FILE *, uint64_t);
extern int verify_kzg_proof(bool *, const void *, const void *, const void *,
                            const void *, const void *);
static void init_kzg(void) {
  FILE *f = fopen("/opt/evm-deps/trusted_setup.txt", "r");
  if (!f || load_trusted_setup_file(settings, f, 0) || fclose(f))
    abort();
}
static bool field(blst_fp *x, B *p) {
  B b[48];
  blst_fp_from_bendian(x, p + 16);
  blst_bendian_from_fp(b, x);
  return zero(p, 16) && !memcmp(b, p + 16, 48);
}
static bool point1(blst_p1 *q, B *p, bool sub) {
  blst_p1_affine t;
  if (!field(&t.x, p) || !field(&t.y, p + 64))
    return false;
  blst_p1_from_affine(q, &t);
  return blst_p1_on_curve(q) && (!sub || blst_p1_in_g1(q));
}
static bool field2(blst_fp2 *x, B *p) {
  return field(&x->fp[0], p) && field(&x->fp[1], p + 64);
}
static bool point2(blst_p2 *q, B *p, bool sub) {
  blst_p2_affine t;
  if (!field2(&t.x, p) || !field2(&t.y, p + 128))
    return false;
  blst_p2_from_affine(q, &t);
  return blst_p2_on_curve(q) && (!sub || blst_p2_in_g2(q));
}
static const unsigned short G1_DISCOUNT_TABLE[128] = {
    1000, 949, 848, 797, 764, 750, 738, 728, 719, 712, 705, 698, 692, 687, 682,
    677,  673, 669, 665, 661, 658, 654, 651, 648, 645, 642, 640, 637, 635, 632,
    630,  627, 625, 623, 621, 619, 617, 615, 613, 611, 609, 608, 606, 604, 603,
    601,  599, 598, 596, 595, 593, 592, 591, 589, 588, 586, 585, 584, 582, 581,
    580,  579, 577, 576, 575, 574, 573, 572, 570, 569, 568, 567, 566, 565, 564,
    563,  562, 561, 560, 559, 558, 557, 556, 555, 554, 553, 552, 551, 550, 549,
    548,  547, 547, 546, 545, 544, 543, 542, 541, 540, 540, 539, 538, 537, 536,
    536,  535, 534, 533, 532, 532, 531, 530, 529, 528, 528, 527, 526, 525, 525,
    524,  523, 522, 522, 521, 520, 520, 519};
static const unsigned short G2_DISCOUNT_TABLE[128] = {
    1000, 1000, 923, 884, 855, 832, 812, 796, 782, 770, 759, 749, 740, 732, 724,
    717,  711,  704, 699, 693, 688, 683, 679, 674, 670, 666, 663, 659, 655, 652,
    649,  646,  643, 640, 637, 634, 632, 629, 627, 624, 622, 620, 618, 615, 613,
    611,  609,  607, 606, 604, 602, 600, 598, 597, 595, 593, 592, 590, 589, 587,
    586,  584,  583, 582, 580, 579, 578, 576, 575, 574, 573, 571, 570, 569, 568,
    567,  566,  565, 563, 562, 561, 560, 559, 558, 557, 556, 555, 554, 553, 552,
    552,  551,  550, 549, 548, 547, 546, 545, 545, 544, 543, 542, 541, 541, 540,
    539,  538,  537, 537, 536, 535, 535, 534, 533, 532, 532, 531, 530, 530, 529,
    528,  528,  527, 526, 526, 525, 524, 524};
static Result bls(World *w, int id, Bytes in, Gas gas) {
  B out[256] = {0}, *p = in.p;
  size_t n = in.n;
  blst_p1 a = {0}, b;
  blst_p2 c = {0}, d;
  if (!n)
    return BAD;
  if (id == 11) {
    PAY(375);
    if (n != 256 || !point1(&a, p, false) || !point1(&b, p + 128, false))
      return BAD;
    blst_p1_add_or_double(&a, &a, &b);
  }
  if (id == 13) {
    PAY(600);
    if (n != 512 || !point2(&c, p, false) || !point2(&d, p + 256, false))
      return BAD;
    blst_p2_add_or_double(&c, &c, &d);
  }
  if (id == 12 || id == 14) {
    size_t step = id == 12 ? 160 : 288, k = n / step;
    if (n % step)
      return BAD;
    PAY(k * (id == 12 ? 12000 : 22500) *
        (id == 12 ? G1_DISCOUNT_TABLE : G2_DISCOUNT_TABLE)[MIN(k, 128) - 1] /
        1000);
    for (size_t i = 0; i < n; i += step) {
      blst_scalar s;
      blst_scalar_from_bendian(&s, p + i + step - 32);
      if (id == 12) {
        if (!point1(&b, p + i, true))
          return BAD;
        blst_p1_mult(&b, &b, s.b, 256);
        blst_p1_add_or_double(&a, &a, &b);
      } else {
        if (!point2(&d, p + i, true))
          return BAD;
        blst_p2_mult(&d, &d, s.b, 256);
        blst_p2_add_or_double(&c, &c, &d);
      }
    }
  }
  if (id == 15) {
    if (n % 384)
      return BAD;
    PAY(37700 + 32600 * (n / 384));
    blst_fp12 acc = *blst_fp12_one(), t;
    for (size_t i = 0; i < n; i += 384) {
      if (!point1(&b, p + i, true) || !point2(&d, p + i + 128, true))
        return BAD;
      if (blst_p1_is_inf(&b) || blst_p2_is_inf(&d))
        continue;
      blst_p1_affine x;
      blst_p2_affine y;
      blst_p1_to_affine(&x, &b);
      blst_p2_to_affine(&y, &d);
      blst_miller_loop(&t, &y, &x);
      blst_fp12_mul(&acc, &acc, &t);
    }
    blst_final_exp(&acc, &acc);
    out[31] = blst_fp12_is_one(&acc);
    return OUT(out, 32);
  }
  if (id == 16) {
    PAY(5500);
    blst_fp x;
    if (n != 64 || !field(&x, p))
      return BAD;
    blst_map_to_g1(&a, &x, NULL);
  }
  if (id == 17) {
    PAY(23800);
    blst_fp2 x;
    if (n != 128 || !field2(&x, p))
      return BAD;
    blst_map_to_g2(&c, &x, NULL);
  }
  if (id == 11 || id == 12 || id == 16) {
    blst_p1_affine x;
    blst_p1_to_affine(&x, &a);
    blst_bendian_from_fp(out + 16, &x.x);
    blst_bendian_from_fp(out + 80, &x.y);
    return OUT(out, 128);
  }
  blst_p2_affine y;
  blst_p2_to_affine(&y, &c);
  for (int i = 0; i < 2; i++) {
    blst_bendian_from_fp(out + 16 + 64 * i, &y.x.fp[i]);
    blst_bendian_from_fp(out + 144 + 64 * i, &y.y.fp[i]);
  }
  return OUT(out, 256);
}
Result precompile(World *w, int id, Bytes in, Gas gas) {
  B buf[128] = {0}, out[64] = {0}, *p = in.p;
  size_t n = in.n, z = (n + 31) / 32;
  if (n)
    memcpy(buf, p, MIN(n, 128));
  switch (id) {
  case 1: {
    PAY(3000);
    U v = load(buf + 32, 32);
    if (v != 27 && v != 28)
      return OUT(NULL, 0);
    U addr = recover(buf, (int)v - 27, load(buf + 64, 32), load(buf + 96, 32));
    store(out, addr);
    return OUT(out, addr ? 32 : 0);
  }
  case 2:
    PAY(60 + 12 * z);
    SHA256(p, n, out);
    return OUT(out, 32);
  case 3:
    PAY(600 + 120 * z);
    RIPEMD160(p, n, out + 12);
    return OUT(out, 32);
  case 4:
    PAY(15 + 3 * z);
    return OUT(p, n);
  case 5:
    return modexp(w, in, gas, buf);
  case 6 ... 8:
    return bn(w, id, in, gas, buf);
  case 9:
    if (n != 213 || p[212] > 1)
      return BAD;
    PAY(load(p, 4));
    blake(out, p, load(p, 4));
    return OUT(out, 64);
  case 10: {
    PAY(50000);
    if (n != 192)
      return BAD;
    SHA256(p + 96, 48, out);
    out[0] = 1;
    if (memcmp(out, p, 32))
      return BAD;
    pthread_once(&kzg_once, init_kzg);
    bool ok = false;
    if (verify_kzg_proof(&ok, p + 96, p + 32, p + 64, p + 144, settings) || !ok)
      return BAD;
    store(out, 4096);
    store(out + 32, hex("73eda753299d7d483339d80809a1d80553bda402fffe5bfeffffff"
                        "ff00000001"));
    return OUT(out, 64);
  }
  case 11 ... 17:
    return bls(w, id, in, gas);
  case 256:
    PAY(6900);
    out[31] = 1;
    return OUT(out, n == 160 && p256(p) ? 32 : 0);
  default:
    abort();
  }
}
