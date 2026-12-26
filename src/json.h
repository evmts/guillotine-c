#pragma once
#include "evm.h"
#include <ctype.h>
#include <yyjson.h>
typedef yyjson_val J;
#define get yyjson_obj_get
#define at yyjson_arr_get
#define str yyjson_get_str
#define countof yyjson_arr_size
static inline U num(J *v) {
  return yyjson_is_uint(v) ? yyjson_get_uint(v) : hex(str(v));
}
#define NUM(v, k) num(get(v, k))
// Validate before calling hex()/decode(), which accept a missing value and
// parse quantities modulo 2^256. Keep the adapters' optional 0x prefix.
static inline bool hex_text(J *v, size_t max_digits, bool allow_empty) {
  const char *s = str(v);
  if (!s || strlen(s) != yyjson_get_len(v))
    return false;
  if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
    s += 2;
  if ((!allow_empty && !*s) || strlen(s) > max_digits)
    return false;
  for (; *s; s++)
    if (!isxdigit((unsigned char)*s))
      return false;
  return true;
}
static inline bool quantity(J *v) {
  return yyjson_is_uint(v) || hex_text(v, 64, false);
}
#define DATA(v, k) decode(&w->arena, str(get(v, k)))
#define EACH(a, i, v)                                                          \
  size_t i, i##_max;                                                           \
  J *v;                                                                        \
  yyjson_arr_foreach(a, i, i##_max, v)
#define OBJECT(a, i, k, v)                                                     \
  size_t i, i##_max;                                                           \
  J *k, *v;                                                                    \
  yyjson_obj_foreach(a, i, i##_max, k, v)
static inline void init_account(World *w, U addr, J *obj) {
  Account *a = account(w, addr);
  a->exists = true;
  a->nonce = NUM(obj, "nonce");
  a->balance = NUM(obj, "balance");
  a->code = DATA(obj, "code");
  J *storage = get(obj, "storage");
  if (yyjson_is_obj(storage)) {
    OBJECT(storage, i, k, v) {
      Slot *s = slot(w, a, num(k));
      s->original = s->v = num(v);
    }
  } else {
    EACH(storage, i, v) {
      Slot *s = slot(w, a, num(at(v, 0)));
      s->original = s->v = num(at(v, 1));
    }
  }
}
static inline Gas calldata_floor(int fork, Bytes data) {
  if (fork < Prague)
    return 0;
  Gas floor = 21000;
  for (size_t i = 0; i < data.n; i++)
    floor += data.p[i] ? 40 : 10;
  return floor;
}
// Call after applying any authorizations, which may change the delegation.
static inline Account *tx_destination(World *w, U to, bool create) {
  Account *a = account(w, to);
  if (!create && w->fork >= Prague && a->code.n == 23 &&
      !memcmp(a->code.p, "\xef\x01\0", 3))
    account(w, load(a->code.p + 3, 20))->warm = true;
  return a;
}
static inline J *storage_keys(J *entry) {
  J *keys = get(entry, "storageKeys");
  return keys ? keys : get(entry, "storage_keys");
}
static inline Gas prepare(World *w, U to, Bytes data, J *list, bool create) {
  int h = w->fork;
  Gas cost = 21000 + (create && h >= Homestead ? 32000 : 0);
  if (h >= Berlin) {
    account(w, w->origin)->warm = true;
    account(w, to)->warm = true;
    for (int i = 1; i <= 17; i++)
      if (pre_id(h, i))
        account(w, i)->warm = true;
    if (h >= Osaka)
      account(w, 256)->warm = true;
    if (h >= Shanghai)
      account(w, w->coinbase)->warm = true;
  }
  for (size_t i = 0; i < data.n; i++)
    cost += data.p[i] ? (h >= Istanbul ? 16 : 68) : 4;
  if (create && h >= Shanghai)
    cost += 2 * ((data.n + 31) / 32);
  EACH(list, i, v) {
    Account *a = account(w, NUM(v, "address"));
    a->warm = true;
    cost += 2400;
    J *keys = storage_keys(v);
    EACH(keys, j, k) {
      slot(w, a, num(k))->warm = true;
      cost += 1900;
    }
  }
  return cost;
}
