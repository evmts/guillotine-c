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
  if (!excess)
    return 1;
  // EIP-4844 floors after each division. Even the undivided sum can be
  // wider than a word while the final fee still fits.
  unsigned long d = h >= Prague ? 5007716 : 3338477;
  mpz_t x, total, term, bound;
  mpz_inits(x, total, term, bound, NULL);
  mpz_import(x, 1, 1, sizeof(excess), 0, 0, &excess);
  mpz_set_ui(term, d);
  mpz_mul_2exp(bound, term, 256);
  for (unsigned long i = 1; mpz_sgn(term); i++) {
    mpz_add(total, total, term);
    if (mpz_cmp(total, bound) >= 0)
      break;
    mpz_mul(term, term, x);
    mpz_fdiv_q_ui(term, term, d * i);
  }
  U fee = ~(U)0;
  if (mpz_cmp(total, bound) < 0) {
    mpz_fdiv_q_ui(total, total, d);
    mpz_export(&fee, NULL, 1, sizeof(fee), 0, 0, total);
  }
  mpz_clears(x, total, term, bound, NULL);
  return fee;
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
  if (n > src->n - skip || (tag == 0x81 && src->p[1] < 0x80))
    return false;
  *out = SPAN(src->p + skip, n);
  src->p += skip + n;
  src->n -= skip + n;
  return true;
}
// Width zero denotes a minimally encoded integer. Addresses, hashes and
// storage keys are byte strings of a fixed width, including leading zeroes.
static bool field(Bytes *fields, U value, size_t width) {
  Bytes x;
  return item(fields, &x, false) &&
         (width ? x.n == width : x.n <= 32 && (!x.n || x.p[0])) &&
         load(x.p, x.n) == value;
}
static bool json_field(Bytes *fields, J *obj, const char *key, size_t width) {
  J *v = get(obj, key);
  return quantity(v) && field(fields, num(v), width);
}
static bool access_list(Bytes *fields, J *list) {
  Bytes entries;
  if (!item(fields, &entries, true))
    return false;
  EACH(list, i, v) {
    Bytes entry, keys;
    if (!item(&entries, &entry, true) || !json_field(&entry, v, "address", 20) ||
        !item(&entry, &keys, true) || entry.n)
      return false;
    J *json = storage_keys(v);
    if (!yyjson_is_arr(json))
      return false;
    EACH(json, j, key) {
      if (!quantity(key) || !field(&keys, num(key), 32))
        return false;
    }
    if (keys.n)
      return false;
  }
  return !entries.n;
}
static bool signed_fields(Bytes *fields, J *tx, int type, U chain, J *list,
                          U limit, U value, Bytes data, bool create) {
  if ((type && !field(fields, chain, 0)) || !json_field(fields, tx, "nonce", 0))
    return false;
  if (type >= 2) {
    if (!json_field(fields, tx, "maxPriorityFeePerGas", 0) ||
        !json_field(fields, tx, "maxFeePerGas", 0))
      return false;
  } else if (!json_field(fields, tx, "gasPrice", 0))
    return false;
  Bytes input;
  if (!field(fields, limit, 0) ||
      !(create ? field(fields, 0, 0) : json_field(fields, tx, "to", 20)) ||
      !field(fields, value, 0) || !item(fields, &input, false) ||
      input.n != data.n || (data.n && memcmp(input.p, data.p, data.n)) ||
      (type && !access_list(fields, list)))
    return false;
  if (type == 3) {
    Bytes hashes;
    if (!json_field(fields, tx, "maxFeePerBlobGas", 0) ||
        !item(fields, &hashes, true))
      return false;
    EACH(get(tx, "blobVersionedHashes"), i, hash) {
      if (!quantity(hash) || !field(&hashes, num(hash), 32))
        return false;
    }
    return !hashes.n;
  }
  if (type == 4) {
    Bytes auth;
    if (!item(fields, &auth, true))
      return false;
    EACH(get(tx, "authorizationList"), i, v) {
      Bytes entry;
      if (!item(&auth, &entry, true) || !json_field(&entry, v, "chainId", 0) ||
          !json_field(&entry, v, "address", 20) ||
          !json_field(&entry, v, "nonce", 0) || !json_field(&entry, v, "v", 0) ||
          !json_field(&entry, v, "r", 0) || !json_field(&entry, v, "s", 0) ||
          entry.n)
        return false;
    }
    return !auth.n;
  }
  return true;
}
static bool signed_by(World *w, Bytes signing, Bytes fields, int type, U sender) {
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
static bool variant(J *idx, const char *name, J *array, size_t *out) {
  J *v = get(idx, name);
  if (!yyjson_is_arr(array) || !yyjson_is_uint(v) ||
      yyjson_get_uint(v) >= countof(array))
    return false;
  *out = yyjson_get_uint(v);
  return true;
}
static const char *transaction(World *w, J *tx, J *post) {
  int h = w->fork;
  J *idx = get(post, "indexes");
  size_t i, g, v;
  if (!variant(idx, "data", get(tx, "data"), &i) ||
      !variant(idx, "gas", get(tx, "gasLimit"), &g) ||
      !variant(idx, "value", get(tx, "value"), &v))
    return "fixture: invalid indexes";
  if (!hex_text(at(get(tx, "data"), i), SIZE_MAX, true) ||
      !quantity(at(get(tx, "value"), v)) ||
      !quantity(at(get(tx, "gasLimit"), g)))
    return "fixture: invalid transaction variant";
  Bytes data = decode(&w->arena, str(at(get(tx, "data"), i)));
  U value = num(at(get(tx, "value"), v)),
    limit = num(at(get(tx, "gasLimit"), g));
  J *list = at(get(tx, "accessLists"), i), *auth = get(tx, "authorizationList"),
    *blobs = get(tx, "blobVersionedHashes");
  if ((get(tx, "accessLists") && !yyjson_is_null(list) && !yyjson_is_arr(list)) ||
      (auth && !yyjson_is_arr(auth)) || (blobs && !yyjson_is_arr(blobs)) ||
      (auth && blobs))
    return "fixture: invalid transaction lists";
  int type = auth                      ? 4
             : blobs                   ? 3
             : get(tx, "maxFeePerGas") ? 2
             : yyjson_is_arr(list)     ? 1
                                       : 0;
  J *to_field = get(tx, "to");
  const char *recipient = str(to_field);
  bool create = !to_field || yyjson_is_null(to_field) ||
                (recipient && (!*recipient || !strcmp(recipient, "0x")));
  if (get(tx, "chainId") && !quantity(get(tx, "chainId")))
    return "fixture: invalid chainId";
  U chain = get(tx, "chainId") ? NUM(tx, "chainId") : w->chain;
  if (!hex_text(get(post, "txbytes"), SIZE_MAX, false))
    return "fixture: invalid txbytes";
  Bytes raw = decode(&w->arena, str(get(post, "txbytes"))), fields;
  if (type) {
    if (*raw.p != type)
      return "fixture: txbytes type mismatch";
    raw.p++;
    raw.n--;
  }
  if (!item(&raw, &fields, true) || raw.n)
    return "fixture: invalid txbytes envelope";
  B *start = fields.p;
  if (!signed_fields(&fields, tx, type, chain, list, limit, value, data, create))
    return "fixture: txbytes field mismatch";
  Bytes signing = SPAN(start, (size_t)(fields.p - start));
  if (type == 4 && h < Prague)
    REJECT(TYPE_4_TX_PRE_FORK);
  if (type == 3 && h < Cancun)
    REJECT(TYPE_3_TX_PRE_FORK);
  if (type == 2 && h < London)
    REJECT(TYPE_2_TX_PRE_FORK);
  if (type == 1 && h < Berlin)
    REJECT(TYPE_1_TX_PRE_FORK);
  if (chain != w->chain)
    REJECT(INVALID_CHAINID);
  w->origin = NUM(tx, "sender");
  if (!signed_by(w, signing, fields, type, w->origin))
    REJECT(INVALID_SIGNATURE_VRS);
  Account *sender = account(w, w->origin);
  U to = NUM(tx, "to");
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
      floor = calldata_floor(h, data);
  if (limit < (U)intrinsic)
    REJECT(INTRINSIC_GAS_TOO_LOW);
  if (limit < (U)floor)
    REJECT(INTRINSIC_GAS_BELOW_FLOOR_GAS_COST);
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
  Account *t = tx_destination(w, to, create);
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
  if (type == FTW_DNR || type == FTW_NS) {
    fprintf(stderr, "%s: cannot %s\n", path,
            type == FTW_DNR ? "read directory" : "stat entry");
    return 1;
  }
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
  if (ex && !strncmp(ex, "fixture:", 8))
    return false;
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
    J *root = yyjson_doc_get_root(doc);
    if (!yyjson_obj_size(root)) {
      if (strstr(paths[x], filter)) {
        fprintf(stderr, "%s: expected nonempty fixture object\n", paths[x]);
        errors++;
      }
      yyjson_doc_free(doc);
      continue;
    }
    OBJECT(root, i, key, t) {
      const char *name = str(key);
      if (!strstr(name, filter) && !strstr(paths[x], filter))
        continue;
      J *post = get(t, "post");
      if (!yyjson_obj_size(post)) {
        fprintf(stderr, "%s: %s: expected nonempty post object\n", paths[x], name);
        errors++;
        continue;
      }
      OBJECT(post, j, k, posts) {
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
        if (!countof(posts) || !yyjson_is_obj(get(t, "env")) ||
            !yyjson_is_obj(get(t, "pre")) || !yyjson_is_obj(get(t, "transaction"))) {
          fprintf(stderr, "%s: %s: invalid %s fixture or post array\n",
                  paths[x], name, str(k));
          errors++;
          continue;
        }
        EACH(posts, l, p) {
          if (!yyjson_is_obj(p)) {
            fprintf(stderr, "%s: %s: invalid %s post #%zu\n",
                    paths[x], name, str(k), l);
            errors++;
            continue;
          }
          run(t, p, h, name, l);
        }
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
  if (!dir || n < 1 || n > 256)
    return 2;
  int walk = ftw(dir, visit, 32);
  if (walk < 0)
    perror(dir);
  if (walk)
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
