#include "evm.h"
#include <assert.h>
int main(void) {
  World w = {.fork = Osaka};
  Account *a = account(&w, 300);
  a->exists = true;
  assert(
      keccak(NULL, 0) ==
      hex("c5d2460186f7233c927e7db2dcc703c0e500b653ca82273b7bfad8045d85a470"));
  assert(create_address(0, 0) ==
         hex("bd770416a3345f91e4b34576cb804a576fa48eb1"));
  assert(divide(~(U)0, ((U)1 << 128) + 1, false) == ((U)1 << 128) - 1);
  assert(modular(~(U)0, ~(U)0, ~(U)0 - 1, true) == 1);
  assert(modular(~(U)0, ~(U)0, ~(U)0 - 1, false) == 2);
  a->code = decode(&w.arena, "60026003016008565b5f5260205ff3");
  for (int i = 0; i < 3; i++) {
    Result r = invoke(&w, (Frame){.self = a, .gas = 100}, 300, 241);
    assert(r.status == 1 && r.output.n == 32 && load(r.output.p, 32) == 5 &&
           r.gas == 66);
  }
  a->code = decode(&w.arena, "600456605b");
  a->schedule = NULL;
  for (int i = 0; i < 2; i++)
    assert(!invoke(&w, (Frame){.self = a, .gas = 100}, 300, 241).status);
  U root = state_root(&w);
  Undo *mark = w.undo;
  Slot *s = slot(&w, a, 17);
  SAVE(&w, s->v);
  s->v = 3;
  assert(root != state_root(&w));
  revert(&w, mark);
  assert(root == state_root(&w));
  for (int id = 1; id <= 17; id++) {
    Result r = precompile(&w, id, (Bytes){0}, 100000);
    assert(r.status == (id <= 8));
  }
  assert(precompile(&w, 256, (Bytes){0}, 6900).status);
  clear(&w.arena);
  puts("unit tests passed");
}
