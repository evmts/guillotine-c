#include <evm.h>

int main(void) {
  World w = {.fork = Osaka};
  Account *a = account(&w, 300);
  a->exists = true;
  a->code = decode(&w.arena, "00");
  Result r = invoke(&w, (Frame){.self = a, .gas = 1}, a->addr, 241);
  clear(&w.arena);
  return r.status != 1 || r.gas != 1;
}
