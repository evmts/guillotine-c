"""Check the four binary stack rewrites for an arbitrary word operation.

The spec stores every word in one array. The fused model keeps TOP in a
separate register, so the initial memory slot at sp is unconstrained.
These are model proofs. The C tests check the execution and arithmetic.
"""
from z3 import (And, Array, BitVecs, BitVecSort, Function, If, Ints, IntSort,
                Or, Solver, Store, sat, unsat)


sp, depth, i = Ints("sp depth i")
word = BitVecSort(256)
op = Function("op", word, word, word)
top, imm = BitVecs("top imm", 256)
mem = Array("mem", IntSort(), word)
full = Store(mem, sp, top)


def push(stack, at, value):
    return Store(stack, at + 1, value), at + 1


def swap(stack, at, n):
    return Store(Store(stack, at, stack[at - n]), at - n, stack[at]), at


def check(label, guard, plain, fused, expect=unsat):
    # Complete the unfused sequence by popping both operands and pushing
    # their result. Compare every live position, including the new TOP.
    stack, at = plain
    expected = Store(stack, at - 1, op(stack[at], stack[at - 1]))
    slots, last, value = fused
    solver = Solver()
    solver.set(timeout=15000)
    solver.add(sp >= 0, sp < 1024, guard, i >= 0, i < at,
               Or(last != at - 1, If(i == last, value, slots[i]) != expected[i]))
    result = solver.check()
    if result != expect:
        raise AssertionError((label, result, solver.model() if result == sat else solver.reason_unknown()))
    print(label, result)


room = sp < 1023
indexed = And(depth >= 1, depth <= 16)
pushed = push(full, sp, imm)
check("PUSH + OP", room, pushed, (mem, sp, op(imm, top)))
check("PUSH + SWAP1 + OP", room, swap(*pushed, 1), (mem, sp, op(top, imm)))
selected = If(depth == 1, top, mem[sp + 1 - depth])
check("DUP + OP", And(indexed, room, depth <= sp + 1),
      push(full, sp, full[sp + 1 - depth]), (mem, sp, op(selected, top)))

swapped = swap(full, sp, depth)
guard = And(indexed, depth <= sp)
stored = Store(mem, sp - depth, top)
value = op(mem[sp - depth], stored[sp - 1])
check("SWAP + OP", guard, swapped, (stored, sp - 1, value))
check("control: lost write-back", guard, swapped, (mem, sp - 1, value), sat)
check("control: wrong operand order", room, pushed, (mem, sp, op(top, imm)), sat)
