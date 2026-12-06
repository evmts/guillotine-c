#include "json.h"
#include "trace.h"
#include <errno.h>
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
static Frame setup(World *w, J *root, World *cache) {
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
      dst->schedule = src->schedule;
      dst->heat = src->heat;
    }
  }
  U to = NUM(tx, "to");
  Bytes data = DATA(tx, "input");
  Gas gas = NUM(tx, "gas_limit");
  gas -= prepare(w, to, data, get(tx, "access_list"), false);
  return (Frame){.self = account(w, to),
                 .caller = w->origin,
                 .input = data,
                 .value = NUM(tx, "value"),
                 .gas = gas};
}
static Result settle(World *w, Frame f, Gas limit, Result r) {
  Gas used = limit - r.gas;
  used -= MIN(w->refund, used / 5);
  if (w->fork >= Prague) {
    Gas floor = 21000;
    for (size_t i = 0; i < f.input.n; i++)
      floor += f.input.p[i] ? 40 : 10;
    if (floor > used)
      used = floor;
  }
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
  Frame f = setup(cache, root, NULL);
  Result ref = call(cache, f, limit);
  // Warm runs keep schedules across samples. Give every contract the
  // transaction ran a schedule, then repeat the transaction untimed until
  // each region it executes has reached the compile threshold.
#ifdef FORCE_TIER0
  (void)compile;
#else
  for (int j = 0; j < 1024; j++)
    for (Account *a = cache->accounts[j]; a; a = a->next)
      if (a->heat && !a->schedule)
        a->schedule = compile(&cache->arena, a->code, cache->fork);
#endif
  for (int i = 0; !cold && i < HOT_VISITS; i++) {
    World world = {0};
    Frame frame = setup(&world, root, cache);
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
    Frame f = setup(&world, root, cold ? NULL : &cache);
    uint64_t start = now();
    timed = call(&world, f, limit);
    wall = now() - start;
  }
  // Replay with independent schedules at exactly the same initial heat.
  World replay = {0}, instrumented = {0};
  if (profile && !cold)
    prime(&instrumented, root, limit, false, observed, traced_compile);
  Frame f = setup(&replay, root, profile && !cold ? &instrumented : NULL);
  trace_start(profile ? NULL : out);
  Result r = observed(&replay, f, limit);
  int rc = 0;
  World raw = {0};
  if (profile) {
    trace_raw();
    Frame plain = setup(&raw, root, NULL);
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
int main(int argc, char **argv) {
  const char *destination = NULL;
  bool profile = false;
  const char *path = NULL, *mode = "warm";
  long min = 15, max = 200, warm = 20, target = 1500;
  for (int i = 1; i < argc; i += 2) {
    if (i + 1 >= argc)
      return 2;
    char *k = argv[i], *v = argv[i + 1];
    if (!strcmp(k, "--workload"))
      path = v;
    else if (!strcmp(k, "--trace") || !strcmp(k, "--trace-profile")) {
      if (destination)
        return 2;
      destination = v;
      profile = !strcmp(k, "--trace-profile");
    } else if (!strcmp(k, "--engine")) {
      if (strcmp(v, "guillotine-c"))
        return 2;
    } else if (!strcmp(k, "--mode"))
      mode = v;
    else {
      char *end;
      errno = 0;
      long x = strtol(v, &end, 10);
      if (errno || *end || end == v || x < 0 || x > 10000000)
        return 2;
      if (!strcmp(k, "--warmup"))
        warm = x;
      else if (!strcmp(k, "--min-samples"))
        min = x;
      else if (!strcmp(k, "--max-samples"))
        max = x;
      else if (!strcmp(k, "--target-ms"))
        target = x;
      else
        return 2;
    }
  }
  bool cold = !strcmp(mode, "cold");
  if (!path || (!cold && strcmp(mode, "warm")) || min < 1 || max < min)
    return 2;
  yyjson_doc *doc = yyjson_read_file(path, 0, NULL, NULL);
  if (!doc)
    return 2;
  J *root = yyjson_doc_get_root(doc);
  if (!str(get(root, "name")) || !str(get(root, "hardfork")) ||
      !get(root, "tx") || !get(root, "accounts"))
    return 2;
  const char *fork = str(get(root, "hardfork"));
  if (strcmp(fork, "CANCUN") && strcmp(fork, "OSAKA") && strcmp(fork, "PRAGUE"))
    return 2;
  Gas limit = NUM(get(root, "tx"), "gas_limit");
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
    Frame frame = setup(&world, root, cold ? NULL : &cache);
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
