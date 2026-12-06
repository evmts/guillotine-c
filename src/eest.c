#include "json.h"
#include <ftw.h>
#include <pthread.h>
#include <stdatomic.h>
static const char *forks[] = {"Frontier",
                              "Homestead",
                              "TangerineWhistle",
                              "SpuriousDragon",
                              "Byzantium",
                              "Constantinople",
                              "ConstantinopleFix",
                              "Istanbul",
                              "Berlin",
                              "London",
                              "Paris",
                              "Shanghai",
                              "Cancun",
                              "Prague",
                              "Osaka"};
static U blobfee(int h, U excess) {
  U d = h >= Prague ? 5007716 : 3338477, total = 0, term = d;
  for (unsigned i = 1; term; i++) {
    if (excess && term > divide(~(U)0, excess, false))
      return ~(U)0;
    total += term;
    term = divide(term * excess, d * i, false);
  }
  return divide(total, d, false);
}
static void authorize(World *w, J *auth) {
  Arena *a = &w->arena;
  EACH(auth, i, v) {
    U chain = NUM(v, "chainId"), nonce = NUM(v, "nonce"),
      addr = NUM(v, "address"), s = NUM(v, "s"), y = NUM(v, "v");
    if ((chain && chain != w->chain) || nonce >= UINT64_MAX || y > 1 ||
        s > hex("7fffffffffffffffffffffffffffffff5d576e7357a4501ddfe92f46681b20"
                "a0"))
      continue;
    B b[32];
    store(b, addr);
    Bytes fields[] = {integer(a, chain), rlp(a, SPAN(b + 12, 20), false),
                      integer(a, nonce)};
    Bytes parts[] = {SPAN((B *)"\x05", 1), rlp(a, concat(a, fields, 3), true)};
    Bytes data = concat(a, parts, 2);
    store(b, keccak(data.p, data.n));
    U signer = recover(b, y, NUM(v, "r"), s);
    if (!signer)
      continue;
    Account *t = account(w, signer);
    t->warm = true;
    if (t->nonce != nonce ||
        (t->code.n && (t->code.n != 23 || memcmp(t->code.p, "\xef\x01\0", 3))))
      continue;
    if (t->exists)
      w->refund += 12500;
    t->exists = true;
    t->nonce++;
    store(b, addr);
    memcpy(b + 9, "\xef\x01\0", 3);
    t->code = dupbytes(a, b + 9, addr ? 23 : 0);
    t->schedule = NULL;
    t->heat = 0;
  }
}
// Decode one canonical RLP item and advance the input cursor.
static bool item(Bytes *src, Bytes *out, bool list) {
  if (!src->n)
    return false;
  B tag = *src->p;
  if ((tag >= 192) != list)
    return false;
  size_t skip = tag < 128 ? 0 : 1, n = tag < 128 ? 1 : tag - (list ? 192 : 128);
  if (n >= 56) {
    size_t k = n - 55;
    if (k > 8 || src->n <= k || !src->p[1])
      return false;
    n = load(src->p + 1, k);
    if (n < 56)
      return false;
    skip += k;
  }
  if (n > src->n - skip)
    return false;
  *out = SPAN(src->p + skip, n);
  src->p += skip + n;
  src->n -= skip + n;
  return true;
}
static bool signed_by(World *w, J *post, int type, U sender) {
  Bytes raw = decode(&w->arena, str(get(post, "txbytes"))), fields;
  if (type) {
    if (!raw.n || *raw.p != type)
      return false;
    raw.p++;
    raw.n--;
  }
  if (!item(&raw, &fields, true) || raw.n)
    return false;
  B *start = fields.p;
  int n = type == 0 ? 6 : type == 1 ? 8 : type == 2 ? 9 : type == 3 ? 11 : 10;
  for (int i = 0; i < n; i++) {
    Bytes tmp;
    if (!fields.n || !item(&fields, &tmp, *fields.p >= 192))
      return false;
  }
  Bytes signing = SPAN(start, (size_t)(fields.p - start));
  U vrs[3];
  for (int i = 0; i < 3; i++) {
    Bytes x;
    if (!item(&fields, &x, false) || x.n > 32 || (x.n && !x.p[0]))
      return false;
    vrs[i] = load(x.p, x.n);
  }
  if (fields.n)
    return false;
  U v = vrs[0];
  Arena *a = &w->arena;
  if (!type) {
    if (v == 27 || v == 28)
      v -= 27;
    else if (v >= 35 && w->fork >= Spurious) {
      v -= 35;
      if ((v >> 1) != w->chain)
        return false;
      v &= 1;
      Bytes suffix[] = {signing, integer(a, w->chain), integer(a, 0),
                        integer(a, 0)};
      signing = concat(a, suffix, 4);
    } else
      return false;
  }
  if (v > 1 ||
      (w->fork >= Homestead && vrs[2] > hex("7fffffffffffffffffffffffffffffff5d"
                                            "576e7357a4501ddfe92f46681b20a0")))
    return false;
  signing = rlp(a, signing, true);
  if (type) {
    B tag = type;
    Bytes parts[] = {SPAN(&tag, 1), signing};
    signing = concat(a, parts, 2);
  }
  B hash[32];
  store(hash, keccak(signing.p, signing.n));
  return sender && sender == recover(hash, v, vrs[1], vrs[2]);
}
#define REJECT(x) return "TransactionException." #x
static const char *transaction(World *w, J *tx, J *post) {
  int h = w->fork;
  J *idx = get(post, "indexes");
  size_t i = NUM(idx, "data");
  Bytes data = decode(&w->arena, str(at(get(tx, "data"), i)));
  U value = num(at(get(tx, "value"), NUM(idx, "value"))),
    limit = num(at(get(tx, "gasLimit"), NUM(idx, "gas")));
  J *list = at(get(tx, "accessLists"), i), *auth = get(tx, "authorizationList"),
    *blobs = get(tx, "blobVersionedHashes");
  int type = auth                      ? 4
             : blobs                   ? 3
             : get(tx, "maxFeePerGas") ? 2
             : yyjson_is_arr(list)     ? 1
                                       : 0;
  if (type == 4 && h < Prague)
    REJECT(TYPE_4_TX_PRE_FORK);
  if (type == 3 && h < Cancun)
    REJECT(TYPE_3_TX_PRE_FORK);
  if (type == 2 && h < London)
    REJECT(TYPE_2_TX_PRE_FORK);
  if (type == 1 && h < Berlin)
    REJECT(TYPE_1_TX_PRE_FORK);
  if (get(tx, "chainId") && NUM(tx, "chainId") != w->chain)
    REJECT(INVALID_CHAINID);
  w->origin = NUM(tx, "sender");
  if (!signed_by(w, post, type, w->origin))
    REJECT(INVALID_SIGNATURE_VRS);
  Account *sender = account(w, w->origin);
  U to = NUM(tx, "to");
  bool create = !str(get(tx, "to")) || strlen(str(get(tx, "to"))) < 3;
  if (create)
    to = create_address(w->origin, sender->nonce);
  if (auth && create)
    REJECT(TYPE_4_TX_CONTRACT_CREATION);
  if (auth && !countof(auth))
    REJECT(TYPE_4_EMPTY_AUTHORIZATION_LIST);
  if (blobs && create)
    REJECT(TYPE_3_TX_CONTRACT_CREATION);
  if (h >= Osaka && limit > 16777216)
    REJECT(GAS_LIMIT_EXCEEDS_MAXIMUM);
  if (limit > w->limit)
    REJECT(GAS_ALLOWANCE_EXCEEDED);
  if (h >= London && sender->code.n &&
      !(h >= Prague && sender->code.n == 23 &&
        !memcmp(sender->code.p, "\xef\x01\0", 3)))
    REJECT(SENDER_NOT_EOA);
  if (sender->nonce < NUM(tx, "nonce"))
    REJECT(NONCE_MISMATCH_TOO_HIGH);
  if (sender->nonce > NUM(tx, "nonce"))
    REJECT(NONCE_MISMATCH_TOO_LOW);
  if (sender->nonce >= UINT64_MAX)
    REJECT(NONCE_IS_MAX);
  if (create && h >= Shanghai && data.n > 49152)
    REJECT(INITCODE_SIZE_EXCEEDED);
  U max = type >= 2 ? NUM(tx, "maxFeePerGas") : NUM(tx, "gasPrice"),
    tip = type >= 2 ? NUM(tx, "maxPriorityFeePerGas") : max;
  if (tip > max)
    REJECT(PRIORITY_GREATER_THAN_MAX_FEE_PER_GAS);
  if (max < w->base)
    REJECT(INSUFFICIENT_MAX_FEE_PER_GAS);
  w->price = w->base + MIN(tip, max - w->base);
  U blobmax = NUM(tx, "maxFeePerBlobGas");
  w->nhashes = countof(blobs);
  U bg = w->nhashes * 131072;
  if (blobs) {
    if (!w->nhashes)
      REJECT(TYPE_3_TX_ZERO_BLOBS);
    if (w->nhashes > (size_t)(h >= Osaka ? 6 : h >= Prague ? 9 : 6))
      REJECT(TYPE_3_TX_BLOB_COUNT_EXCEEDED);
    if (blobmax < w->blobbase)
      REJECT(INSUFFICIENT_MAX_FEE_PER_BLOB_GAS);
    w->hashes = alloc(&w->arena, w->nhashes * sizeof(U));
    EACH(blobs, j, x) {
      w->hashes[j] = num(x);
      if ((w->hashes[j] >> 248) != 1)
        REJECT(TYPE_3_TX_INVALID_BLOB_VERSIONED_HASH);
    }
  }
  Gas intrinsic = prepare(w, to, data, list, create) + 25000 * countof(auth),
      floor = 0;
  if (limit < (U)intrinsic)
    REJECT(INTRINSIC_GAS_TOO_LOW);
  if (h >= Prague) {
    floor = 21000;
    for (size_t j = 0; j < data.n; j++)
      floor += data.p[j] ? 40 : 10;
    if (limit < (U)floor)
      REJECT(INTRINSIC_GAS_BELOW_FLOOR_GAS_COST);
  }
  if (sender->balance < value ||
      max > divide(sender->balance - value, limit, false) ||
      (bg &&
       blobmax > divide(sender->balance - value - max * limit, bg, false)))
    REJECT(INSUFFICIENT_ACCOUNT_FUNDS);
  sender->balance -= w->price * limit + bg * w->blobbase;
  sender->nonce++;
  sender->exists = true;
  if (auth)
    authorize(w, auth);
  Account *t = account(w, to);
  if (!create && h >= Prague && t->code.n == 23 &&
      !memcmp(t->code.p, "\xef\x01\0", 3))
    account(w, load(t->code.p + 3, 20))->warm = true;
  Frame f = {.self = t,
             .caller = w->origin,
             .value = value,
             .gas = (Gas)limit - intrinsic};
  if (create)
    f.code = data;
  else
    f.input = data;
  Result r = invoke(w, f, to, create ? 240 : 241);
  Gas used = (Gas)limit - r.gas;
  used -= MIN(w->refund, used / (h >= London ? 5 : 2));
  if (used < floor)
    used = floor;
  sender->balance += (limit - used) * w->price;
  Account *miner = account(w, w->coinbase);
  miner->balance += (w->price - w->base) * used;
  miner->exists = miner->touched = true;
  return NULL;
}
static char **paths;
static size_t files;
static const char *filter = "";
static atomic_size_t cursor, passed, failed, errors;
static int visit(const char *path, const struct stat *st, int type) {
  (void)st;
  size_t n = strlen(path);
  if (type == FTW_F && n > 5 && !strcmp(path + n - 5, ".json")) {
    if (files % 1024 == 0) {
      paths = realloc(paths, (files + 1024) * sizeof(char *));
      if (!paths)
        abort();
    }
    paths[files++] = strdup(path);
    if (!paths[files - 1])
      abort();
  }
  return 0;
}
// EEST defines synthetic ancestors by hashing the decimal block number.
static U fixture_block_hash(void *host, uint64_t number) {
  (void)host;
  char buf[32];
  int n = snprintf(buf, sizeof(buf), "%llu", (unsigned long long)number);
  return keccak(buf, n);
}
static bool matches(const char *want, const char *ex) {
  if (!ex || !want)
    return ex == want;
  size_t len = strlen(ex);
  while (*want) {
    size_t n = strcspn(want, "|");
    if (n == len && !memcmp(want, ex, n))
      return true;
    want += n;
    if (*want)
      want++;
  }
  return false;
}
static void run(J *t, J *p, int h, const char *name, size_t index) {
  World world = {.fork = h, .chain = 1, .block_hash = fixture_block_hash};
  World *w = &world;
  J *env = get(t, "env");
  w->coinbase = NUM(env, "currentCoinbase");
  w->time = NUM(env, "currentTimestamp");
  w->number = NUM(env, "currentNumber");
  w->limit = NUM(env, "currentGasLimit");
  w->random = NUM(env, h >= Paris ? "currentRandom" : "currentDifficulty");
  w->base = h >= London ? NUM(env, "currentBaseFee") : 0;
  if (h >= Cancun)
    w->blobbase = blobfee(h, NUM(env, "currentExcessBlobGas"));
  OBJECT(get(t, "pre"), j, k, v) { init_account(w, num(k), v); }
  const char *ex = transaction(w, get(t, "transaction"), p),
             *want = str(get(p, "expectException"));
  Bytes logs = rlp(&w->arena, w->logs, true);
  bool state = state_root(w) == NUM(p, "hash"),
       log = keccak(logs.p, logs.n) == NUM(p, "logs");
  bool exception = matches(want, ex);
  if (state && log && exception)
    passed++;
  else {
    failed++;
    fprintf(stderr, "FAIL %s %s #%zu state=%d logs=%d got=%s expected=%s\n",
            forks[h], name, index, state, log, ex ? ex : "valid",
            want ? want : "valid");
  }
  clear(&w->arena);
}
static void *worker(void *arg) {
  (void)arg;
  for (;;) {
    size_t x = cursor++;
    if (x >= files)
      break;
    yyjson_read_err err;
    yyjson_doc *doc = yyjson_read_file(paths[x], 0, NULL, &err);
    if (!doc) {
      fprintf(stderr, "%s: %s\n", paths[x], err.msg);
      errors++;
      continue;
    }
    OBJECT(yyjson_doc_get_root(doc), i, key, t) {
      const char *name = str(key);
      if (!strstr(name, filter) && !strstr(paths[x], filter))
        continue;
      OBJECT(get(t, "post"), j, k, posts) {
        if (!strcmp(str(k), "Amsterdam"))
          continue;
        int h = 0;
        while (h <= Osaka && strcmp(str(k), forks[h]))
          h++;
        if (h > Osaka) {
          errors++;
          fprintf(stderr, "unknown fork %s\n", str(k));
          continue;
        }
        EACH(posts, l, p) { run(t, p, h, name, l); }
      }
    }
    yyjson_doc_free(doc);
  }
  return NULL;
}
int main(int argc, char **argv) {
  const char *dir = NULL;
  int n = 4;
  for (int i = 1; i < argc; i += 2) {
    if (i + 1 >= argc)
      return 2;
    if (!strcmp(argv[i], "--dir"))
      dir = argv[i + 1];
    else if (!strcmp(argv[i], "--threads"))
      n = atoi(argv[i + 1]);
    else if (!strcmp(argv[i], "--filter"))
      filter = argv[i + 1];
    else
      return 2;
  }
  if (!dir || n < 1 || n > 256 || ftw(dir, visit, 32))
    return 2;
  pthread_attr_t attr;
  if (pthread_attr_init(&attr) || pthread_attr_setstacksize(&attr, 32 << 20))
    return 2;
  pthread_t ids[256];
  for (int i = 0; i < n; i++)
    if (pthread_create(ids + i, &attr, worker, NULL))
      return 2;
  for (int i = 0; i < n; i++)
    if (pthread_join(ids[i], NULL))
      return 2;
  pthread_attr_destroy(&attr);
  for (size_t i = 0; i < files; i++)
    free(paths[i]);
  free(paths);
  printf("EEST SUMMARY: passed=%zu failed=%zu total=%zu\n", (size_t)passed,
         (size_t)failed, passed + failed);
  return errors || failed || !passed;
}
