#pragma once
#include <gmp.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef unsigned _BitInt(256) U;
typedef _BitInt(256) I;
typedef union {
  U x;
  uint64_t limbs[4];
} uint256_t;
typedef uint8_t B;
typedef int64_t Gas;
typedef struct {
  B *p;
  size_t n;
} Bytes;
#define MASK (((U)1 << 160) - 1)
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define SPAN(p, n) ((Bytes){p, n})
enum Fork {
  Frontier,
  Homestead,
  Tangerine,
  Spurious,
  Byzantium,
  Constantinople,
  Petersburg,
  Istanbul,
  Berlin,
  London,
  Paris,
  Shanghai,
  Cancun,
  Prague,
  Osaka
};
typedef struct Chunk Chunk;
typedef struct {
  Chunk *head;
} Arena;
void *alloc(Arena *, size_t);
void clear(Arena *);
Bytes dupbytes(Arena *, const void *, size_t);
U load(const B *, size_t);
void store(B *, U);
U keccak(const void *, size_t);
U hex(const char *);
Bytes decode(Arena *, const char *);
void printhex(Bytes);
int clz(U);
U divide(U, U, bool);
U modular(U, U, U, bool);
typedef struct Slot {
  U k, v, original, transient;
  bool warm;
} Slot;
typedef struct Schedule Schedule;
typedef struct Account {
  U addr, balance, nonce;
  Bytes code;
  Slot **table;
  size_t cap, count;
  bool exists, warm, created, destroyed, touched, seen;
  Schedule *schedule;
  struct Account *next;
} Account;
typedef struct Undo Undo;
typedef struct {
  Arena arena;
  Account *accounts[1024];
  Undo *journal;
  size_t undo, journal_capacity, log_capacity;
  struct Scratch *spare;
  int fork;
  U origin, price, coinbase, time, number, random, limit, chain, base, blobbase,
      *hashes;
  size_t nhashes;
  U (*block_hash)(void *, uint64_t);
  void *host;
  Gas refund;
  Bytes logs;
} World;
Account *account(World *, U);
Slot *slot(World *, Account *, U);
void save(World *, void *, size_t);
#define SAVE(w, x) save(w, &(x), sizeof(x))
void revert(World *, size_t);
typedef struct {
  Account *self;
  U caller, value;
  Bytes code, input;
  Gas gas;
  int depth;
  bool readonly;
  Schedule *schedule;
} Frame;
typedef struct {
  int status;
  Gas gas;
  Bytes output;
} Result;
Result execute(World *, Frame);
Result invoke(World *, Frame, U, int);
int pre_id(int, U);
Result precompile(World *, int, Bytes, Gas);
U recover(const B *, int, U, U);
U state_root(World *);
U create_address(U, U);
Bytes rlp(Arena *, Bytes, bool);
Bytes integer(Arena *, U);
Bytes concat(Arena *, Bytes *, size_t);
Schedule *compile_code(Arena *, Bytes, int);
