// Count the EVM's own allocations and releases across joined workers. Avoid
// RSS thresholds, which also measure libc's thread and allocator caches.
#include "evm.h"
#include <assert.h>
#include <openssl/ec.h>
#include <pthread.h>
#include <sys/mman.h>

static unsigned mapped, unmapped, keys, points, chunks;
static void *chunk;
void *__real_mmap(void *, size_t, int, int, int, off_t);
void *__wrap_mmap(void *p, size_t n, int prot, int flags, int fd, off_t off) {
  mapped++;
  return __real_mmap(p, n, prot, flags, fd, off);
}
int __real_munmap(void *, size_t);
int __wrap_munmap(void *p, size_t n) {
  unmapped++;
  return __real_munmap(p, n);
}
void *__real_aligned_alloc(size_t, size_t);
void *__wrap_aligned_alloc(size_t alignment, size_t n) {
  assert(!chunk); // This workload fits in the initial 64 KiB chunk.
  chunks++;
  return chunk = __real_aligned_alloc(alignment, n);
}
void __real_free(void *);
void __wrap_free(void *p) {
  if (p == chunk)
    chunk = NULL;
  __real_free(p);
}
EC_KEY *__real_EC_KEY_new_by_curve_name(int);
EC_KEY *__wrap_EC_KEY_new_by_curve_name(int id) {
  keys++;
  return __real_EC_KEY_new_by_curve_name(id);
}
void __real_EC_KEY_free(EC_KEY *);
void __wrap_EC_KEY_free(EC_KEY *key) {
  keys--;
  __real_EC_KEY_free(key);
}
EC_POINT *__real_EC_POINT_new(const EC_GROUP *);
EC_POINT *__wrap_EC_POINT_new(const EC_GROUP *group) {
  points++;
  return __real_EC_POINT_new(group);
}
void __real_EC_POINT_free(EC_POINT *);
void __wrap_EC_POINT_free(EC_POINT *point) {
  points--;
  __real_EC_POINT_free(point);
}
static void *worker(void *arg) {
  (void)arg;
  for (int i = 0; i < 2; i++) {
    World w = {.fork = Osaka};
    Frame f = {.self = account(&w, 300), .code = decode(&w.arena, "00")};
    assert(execute(&w, f).status == 1);
    B input[160] = {0};
    Result r = precompile(&w, 256, SPAN(input, sizeof(input)), 6900);
    assert(r.status == 1 && !r.output.n && !r.gas);
    clear(&w.arena);
    assert(keys == 1 && points == 1 && chunk);
  }
  return NULL;
}
int main(void) {
  for (unsigned i = 1; i <= 16; i++) {
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, worker, NULL));
    assert(!pthread_join(thread, NULL));
    assert(mapped == i && unmapped == i && chunks == i);
    assert(!chunk && !keys && !points);
  }
}
