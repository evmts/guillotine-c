"""Bit-vector model of compile_code's MLOAD/PUSHn/SAR rewrite (python3-z3).

Memory and gas are checked by the real interpreter tests. Here word is the
big-endian 32-byte MLOAD result and shift is the full unsigned immediate.
"""
from z3 import And, BitVecs, Extract, If, LShR, SignExt, Solver, UGE, ULT, sat, unsat


def check(label, condition, expected=unsat):
    solver = Solver()
    solver.set(timeout=15000)
    solver.add(condition)
    result = solver.check()
    if result != expected:
        details = solver.model() if result == sat else solver.reason_unknown()
        raise SystemExit(f"{label}: {result}, expected {expected}: {details}")
    print(f"{label}: {result}")


word, shift = BitVecs("word shift", 256)
high = Extract(255, 192, word)
# The compiler converts the immediate to an i64 shift count before dispatch.
amount = If(UGE(shift, 256), 63, shift - 192)
count = Extract(63, 0, amount)
fused = SignExt(192, high >> count)
reference = word >> shift
guard = UGE(shift, 192)
check("valid C shift count", And(guard, UGE(amount, 64)))
check("fused 64-bit SAR is exact", And(guard, fused != reference))
check("control: admitting 191 loses a bit", And(shift == 191, fused != reference), sat)
logical = SignExt(192, LShR(high, count))
check("control: unsigned high limb", And(guard, ULT(shift, 256), logical != reference), sat)
