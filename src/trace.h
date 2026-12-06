#pragma once
#include "evm.h"

// Only the benchmark links the second, instrumented build of vm.c.
Result traced_invoke(World *, Frame, U, int);
Schedule *traced_compile(Arena *, Bytes, int);
void trace_start(FILE *steps);
void trace_raw(void);
void trace_finish(FILE *, const char *name, const char *mode, Result, Gas limit,
                  uint64_t wall);
