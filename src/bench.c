#include "json.h"
#include "trace.h"
#include <errno.h>
#include <stdarg.h>
#include <time.h>
static uint64_t now(void) {
  struct timespec t;
  if (clock_gettime(CLOCK_MONOTONIC, &t))
    abort();
  return t.tv_sec * 1000000000ULL + t.tv_nsec;
}
static int cmp(const void *a, const void *b) {
  uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return (x > y) - (x < y);
}
static bool optional_number(J *obj, const char *key) {
  J *v = get(obj, key);
  return !v || quantity(v);
}
static bool address(J *v) {
  return quantity(v) && !(num(v) >> 160);
}
static bool workload(J *root, Gas *limit) {
  J *tx = get(root, "tx"), *accounts = get(root, "accounts"),
    *b = get(root, "block");
  const char *fork = str(get(root, "hardfork"));
  if (!str(get(root, "name")) || !fork ||
      (strcmp(fork, "CANCUN") && strcmp(fork, "OSAKA") && strcmp(fork, "PRAGUE")) ||
      !yyjson_is_obj(tx) || !yyjson_is_arr(accounts) ||
      !address(get(tx, "caller")) || !address(get(tx, "to")) ||
      !quantity(get(tx, "gas_limit")) || !optional_number(tx, "gas_price") ||
      !optional_number(tx, "value") ||
      (get(tx, "input") && !hex_text(get(tx, "input"), SIZE_MAX, true)))
    return false;
  U gas = NUM(tx, "gas_limit");
  if (gas > INT64_MAX)
    return false;
  *limit = (Gas)gas;
  if (b && (!yyjson_is_obj(b) || !optional_number(b, "chain_id") ||
            !optional_number(b, "timestamp") || !optional_number(b, "number") ||
            !optional_number(b, "gas_limit") ||
            (get(b, "coinbase") && !address(get(b, "coinbase"))) ||
            !optional_number(b, "basefee") || !optional_number(b, "prevrandao")))
    return false;
  J *list = get(tx, "access_list");
  if (list && !yyjson_is_arr(list))
    return false;
  EACH(list, l, entry) {
    J *keys = storage_keys(entry);
    if (!address(get(entry, "address")) || (keys && !yyjson_is_arr(keys)))
      return false;
    EACH(keys, k, key) {
      if (!quantity(key))
        return false;
    }
  }
  EACH(accounts, i, a) {
    if (!address(get(a, "address")) || !optional_number(a, "nonce") ||
        !optional_number(a, "balance") ||
        (get(a, "code") && !hex_text(get(a, "code"), SIZE_MAX, true)))
      return false;
    J *storage = get(a, "storage");
    if (yyjson_is_obj(storage)) {
      OBJECT(storage, j, key, value) {
        if (!quantity(key) || !quantity(value))
          return false;
      }
    } else if (storage) {
      if (!yyjson_is_arr(storage))
        return false;
      EACH(storage, j, pair) {
        if (countof(pair) != 2 || !quantity(at(pair, 0)) || !quantity(at(pair, 1)))
          return false;
      }
    }
  }
  return true;
}
static Frame setup(World *w, J *root, World *cache, Gas limit) {
  J *tx = get(root, "tx"), *b = get(root, "block");
  w->fork = !strcmp(str(get(root, "hardfork")), "CANCUN")   ? Cancun
            : !strcmp(str(get(root, "hardfork")), "PRAGUE") ? Prague
                                                            : Osaka;
  w->origin = NUM(tx, "caller");
  w->price = NUM(tx, "gas_price");
  w->chain = NUM(b, "chain_id");
  w->time = NUM(b, "timestamp");
  w->number = NUM(b, "number");
  w->limit = NUM(b, "gas_limit");
  w->coinbase = NUM(b, "coinbase");
  w->base = NUM(b, "basefee");
  w->random = NUM(b, "prevrandao");
  w->blobbase = 1;
  EACH(get(root, "accounts"), i, v) {
    U addr = NUM(v, "address");
    init_account(w, addr, v);
    Account *dst = account(w, addr);
    // A state database stores each account's code hash. Derive it here,
    // outside the timed region.
    code_hash(dst);
    if (cache) {
      Account *src = account(cache, addr);
      if (!src->created) {
        dst->schedule = src->schedule;
        dst->heat = src->heat;
      }
    }
  }
  U to = NUM(tx, "to");
  Bytes data = DATA(tx, "input");
  Gas intrinsic = prepare(w, to, data, get(tx, "access_list"), false);
  Gas gas = limit < calldata_floor(w->fork, data) ? -1 : limit - intrinsic;
  return (Frame){.self = tx_destination(w, to, false),
                 .caller = w->origin,
                 .input = data,
                 .value = NUM(tx, "value"),
                 .gas = gas};
}
static Result settle(World *w, Frame f, Gas limit, Result r) {
  Gas used = limit - r.gas;
  used -= MIN(w->refund, used / 5);
  Gas floor = calldata_floor(w->fork, f.input);
  if (floor > used)
    used = floor;
  r.gas = limit - used;
  return r;
}
static Result call(World *w, Frame f, Gas limit) {
  if (f.gas < 0)
    return (Result){0};
  return settle(w, f, limit, invoke(w, f, f.self->addr, 241));
}
static Result observed(World *w, Frame f, Gas limit) {
  if (f.gas < 0)
    return (Result){0};
  return settle(w, f, limit, traced_invoke(w, f, f.self->addr, 241));
}
static Result prime(World *cache, J *root, Gas limit, bool cold,
                    Result (*call)(World *, Frame, Gas),
                    Schedule *(*compile)(Arena *, Bytes, int)) {
  Frame f = setup(cache, root, NULL, limit);
  Result ref = call(cache, f, limit);
  // Only initial account code persists across samples. Initcode and deployed
  // code start fresh on each replay, including in warm mode.
#ifdef FORCE_TIER0
  (void)compile;
#else
  for (int j = 0; j < 1024; j++)
    for (Account *a = cache->accounts[j]; a; a = a->next)
      if (!a->created && a->heat && !a->schedule)
        a->schedule = compile(&cache->arena, a->code, cache->fork);
#endif
  for (int i = 0; !cold && i < HOT_VISITS; i++) {
    World world = {0};
    Frame frame = setup(&world, root, cache, limit);
    call(&world, frame, limit);
    clear(&world.arena);
  }

  return ref;
}
static bool same_result(Result a, Result b) {
  return a.status == b.status && a.gas == b.gas && a.output.n == b.output.n &&
         (!a.output.n || !memcmp(a.output.p, b.output.p, a.output.n));
}
static int run_trace(FILE *out, J *root, const char *mode, bool cold,
                     bool profile, Gas limit) {
  World cache = {0}, world = {0};
  uint64_t wall = 0;
  Result timed = {0};
  if (profile) {
    prime(&cache, root, limit, cold, call, compile_code);
    Frame f = setup(&world, root, cold ? NULL : &cache, limit);
    uint64_t start = now();
    timed = call(&world, f, limit);
    wall = now() - start;
  }
  // Replay with independent schedules at exactly the same initial heat.
  World replay = {0}, instrumented = {0};
  if (profile && !cold)
    prime(&instrumented, root, limit, false, observed, traced_compile);
  Frame f = setup(&replay, root, profile && !cold ? &instrumented : NULL, limit);
  trace_start(profile ? NULL : out);
  Result r = observed(&replay, f, limit);
  int rc = 0;
  World raw = {0};
  if (profile) {
    trace_raw();
    Frame plain = setup(&raw, root, NULL, limit);
    Result logical = observed(&raw, plain, limit);
    if (!same_result(logical, r) || !same_result(timed, r)) {
      fprintf(stderr, "inconsistent profile execution\n");
      rc = 1;
    }
  }
  clear(&raw.arena);
  char *name = yyjson_val_write(get(root, "name"), 0, NULL);
  if (!name)
    abort();
  trace_finish(out, name, mode, r, limit, wall);
  free(name);
  clear(&replay.arena);
  clear(&instrumented.arena);
  clear(&world.arena);
  clear(&cache.arena);
  return rc;
}
static int usage(const char *format, ...) {
  va_list args;
  va_start(args, format);
  vfprintf(stderr, format, args);
  va_end(args);
  fputs("\nUsage\n  guillotine-c-bench --workload PATH [--engine guillotine-c] "
        "[--mode cold|warm] [--warmup N] [--min-samples N] [--max-samples N] "
        "[--target-ms N] [--trace PATH|- | --trace-profile PATH|-]\n", stderr);
  return 2;
}
int main(int argc, char **argv) {
  const char *destination = NULL;
  bool profile = false;
  const char *path = NULL, *mode = "warm", *engine = "guillotine-c";
  long min = 15, max = 200, warm = 20, target = 1500;
  for (int i = 1; i < argc; i += 2) {
    const char *k = argv[i], *v = argv[i + 1];
    long *count = NULL;
    if (!strcmp(k, "--workload"))
      path = v;
    else if (!strcmp(k, "--engine"))
      engine = v;
    else if (!strcmp(k, "--mode"))
      mode = v;
    else if (!strcmp(k, "--trace") || !strcmp(k, "--trace-profile")) {
      bool want_profile = !strcmp(k, "--trace-profile");
      if (destination) {
        if (profile == want_profile)
          return usage("Specify %s only once", k);
        return usage("--trace and --trace-profile are mutually exclusive");
      }
      destination = v;
      profile = want_profile;
    } else if (!strcmp(k, "--warmup"))
      count = &warm;
    else if (!strcmp(k, "--min-samples"))
      count = &min;
    else if (!strcmp(k, "--max-samples"))
      count = &max;
    else if (!strcmp(k, "--target-ms"))
      count = &target;
    else
      return usage("Unknown option '%s'", k);
    if (!v || !*v || !strncmp(v, "--", 2))
      return usage("Missing value for %s", k);
    if (count) {
      char *end;
      errno = 0;
      long x = strtol(v, &end, 10);
      long lower = count == &min || count == &max ? 1 : 0;
      if (errno || *end || end == v || x < lower || x > 10000000)
        return usage("Invalid %s '%s', expected an integer from %ld to 10000000",
                     k, v, lower);
      *count = x;
    }
  }
  bool cold = !strcmp(mode, "cold");
  if (!path)
    return usage("Missing required --workload PATH");
  if (strcmp(engine, "guillotine-c"))
    return usage("Invalid --engine '%s', expected guillotine-c", engine);
  if (!cold && strcmp(mode, "warm"))
    return usage("Invalid --mode '%s', expected cold or warm", mode);
  if (max < min)
    return usage("--min-samples %ld exceeds --max-samples %ld", min, max);
  yyjson_doc *doc = yyjson_read_file(path, 0, NULL, NULL);
  if (!doc) {
    fprintf(stderr, "cannot parse workload %s\n", path);
    return 2;
  }
  J *root = yyjson_doc_get_root(doc);
  Gas limit;
  if (!workload(root, &limit)) {
    fprintf(stderr, "invalid workload %s: check accounts, tx and gas_limit\n", path);
    yyjson_doc_free(doc);
    return 2;
  }
  if (destination) {
    FILE *out = !strcmp(destination, "-") ? stdout : fopen(destination, "w");
    if (!out) {
      perror(destination);
      return 1;
    }
    int rc = run_trace(out, root, mode, cold, profile, limit);
    if (ferror(out))
      rc = 1;
    if (fclose(out))
      rc = 1;
    yyjson_doc_free(doc);
    return rc;
  }
  World cache = {0};
  Result ref = prime(&cache, root, limit, cold, call, compile_code);
  uint64_t *samples = calloc(max, sizeof(*samples));
  if (!samples)
    abort();
  long n = 0;
  uint64_t total = 0;
  for (long i = -warm; i < max; i++) {
    World world = {0};
    Frame frame = setup(&world, root, cold ? NULL : &cache, limit);
    uint64_t start = now();
    Result r = call(&world, frame, limit);
    uint64_t dt = now() - start;
    if (!same_result(r, ref)) {
      fprintf(stderr, "inconsistent execution\n");
      return 1;
    }
    clear(&world.arena);
    if (i >= 0) {
      samples[n++] = dt;
      total += dt;
      if (n >= min && total >= (uint64_t)target * 1000000)
        break;
    }
  }
  qsort(samples, n, sizeof(*samples), cmp);
  char *name = yyjson_val_write(get(root, "name"), 0, NULL);
  if (!name)
    abort();
  printf("{\"status\":\"ok\",\"engine\":\"guillotine-c\",\"mode\":\"%s\","
         "\"workload\":%s,\"success\":%s,\"gas_used\":%lld,\"output_hex\":\"",
         mode, name, ref.status == 1 ? "true" : "false",
         (long long)(limit - ref.gas));
  printhex(ref.output);
  printf("\",\"median_ns\":%.1f,\"mean_ns\":%.2f,\"p95_ns\":%llu,\"samples\":%"
         "ld}\n",
         (samples[n / 2] + samples[(n - 1) / 2]) / 2.0, (double)total / n,
         (unsigned long long)samples[(95 * n - 1) / 100], n);
  free(name);
  free(samples);
  clear(&cache.arena);
  yyjson_doc_free(doc);
  return 0;
}
