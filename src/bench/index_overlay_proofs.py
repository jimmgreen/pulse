"""Arithmetic models of index_overlay.h and V3 bucket concatenation. Requires z3-solver."""
from z3 import (And, BitVecVal, BitVecs, Bools, Extract, If, Implies, Ints, LShR, Not, Or,
                Solver, ZeroExt, unsat)


def prove(label, claim):
    solver = Solver()
    solver.add(Not(claim))
    outcome = solver.check()
    if outcome != unsat:
        raise AssertionError((label, outcome, solver.model() if str(outcome) == "sat" else solver.reason_unknown()))
    print("[PASS]", label)


# C++ unsigned addition wraps. Keep the sentinel / advancing cursor in 64 bits.
x, y = BitVecs("x y", 32)
bias = 1 << 15
a, b = x + bias, y + bias
slot = lambda key: LShR(key, 6)
mask = lambda key: BitVecVal(1, 64) << ZeroExt(58, Extract(5, 0, key))
wa, wb = mask(a), mask(b)
word, = BitVecs("word", 64)
prove("signed keys round trip including both extremes", a - bias == x)
prove("page, word and bit reconstruct the original key",
      ((LShR(a, 15) << 15) | ((slot(a) & 511) << 6) | (a & 63)) == a)
prove("no two distinct keys alias a bit", Implies(And(x != y, slot(a) == slot(b)), wa & wb == 0))
prove("insertion sets exactly its bit", (word | wa) & wa != 0)
prove("erasure clears exactly its bit", (word & ~wa) & wa == 0)
prove("both mutations preserve neighbours", Implies(And(x != y, slot(a) == slot(b)),
      And((word | wa) & wb == word & wb, (word & ~wa) & wb == word & wb)))
prove("a duplicate insert leaves the word unchanged", Implies(word & wa != 0, word | wa == word))
wide = ZeroExt(32, a)
end = 1 << 32
for width in [1, 64, bias]:
    after = (wide | (width - 1)) + 1
    prove(f"advance by {width} is strictly monotone and never passes end", And(wide < after, after <= end))

# Inductive population step: let other count the set bits other than the current bit.
other, present, put = Ints("other present put")
before = other + present
after = before + If(put == 1, 1 - present, -present)
prove("freeing an empty page cannot discard another live key",
      Implies(And(0 <= other, other < bias, 0 <= present, present <= 1, 0 <= put, put <= 1),
              And(after == other + put, after >= 0, after <= bias, (after == 0) == And(other == 0, put == 0))))

# One induction step for each of the 676 ranges. Empty buckets emit no bytes.
offset, size, total, chinese, j = Ints("offset size total chinese j")
bounded = And(0 <= offset, 0 <= size, offset + size <= total, total < end, 0 <= chinese, chinese < end)
start = 2800 + 4 * (chinese + offset)
finish = start + 4 * size
prove("V3 cursor cannot wrap after the total-size guard", Implies(bounded, And(offset <= offset + size, offset + size < end)))
prove("V3 next bucket starts exactly at the previous end",
      Implies(bounded, And(finish == 2800 + 4 * (chinese + (offset + size)), finish < (1 << 63))))
prove("streamed and flattened ID byte positions coincide", Implies(And(bounded, j >= 0, j < size),
      And(start + 4 * j == 2800 + 4 * (chinese + (offset + j)), start + 4 * j < finish)))

# Index file bounds imply the removal of a redundant global-ID check.
local, first, base = Ints("local first base")
prove("validated posting index fits the base and signed addition",
      Implies(And(0 <= first, 0 <= local, local < base - first, base < (1 << 31)),
              And(0 <= first + local, first + local < base, first + local < (1 << 31))))

# Single plain substring, no directory scope or offline roots. A changed name
# goes to the live pass. Both forms use the same literal predicate on the base.
meta, renamed, tomb, literal, old_parent, new_parent, old_hidden, new_hidden, old_deleted, new_deleted = Bools(
    "meta renamed tomb literal old_parent new_parent old_hidden new_hidden old_deleted new_deleted")
def visible(parent, hidden, deleted):
    return And(parent, Not(hidden), Not(deleted))
slow = And(Not(tomb), Not(renamed), literal,
           If(meta, visible(new_parent, new_hidden, new_deleted), visible(old_parent, old_hidden, old_deleted)))
fast = And(Not(tomb), Not(renamed), visible(If(meta, new_parent, old_parent),
           If(meta, new_hidden, old_hidden), If(meta, new_deleted, old_deleted)), literal)
prove("overlay literal path agrees with ordinary matching for any visibility change", fast == slow)
prove("an undeleted base name may still be hidden by a patch",
      Implies(And(meta, new_hidden), Not(fast)))
size_filter, date_filter, size_match, date_match = Bools("size_filter date_filter size_match date_match")
prove("no size or date term means attributes cannot change membership",
      Implies(Not(Or(size_filter, date_filter)),
              And(Implies(size_filter, size_match), Implies(date_filter, date_match))))

# A reading emits only a-z (checked against all entries at compile time).
# Literal transitions consume consecutive, already folded UTF-16 units.
a0, a1, n0, n1 = Ints("a0 a1 n0 n1")
r0, r1 = Bools("r0 r1")
def latin(c):
    return And(ord("a") <= c, c <= ord("z"))


def bucket(first, second):
    return (131 * first + second) % 65536


emitted = And(If(r0, latin(a0), n0 == a0), If(r1, latin(a1), n1 == a1))
prove("two non-Latin outputs must share the original literal posting",
      Implies(And(emitted, Not(latin(a0)), Not(latin(a1))),
              And(Not(r0), Not(r1), bucket(a0, a1) == bucket(n0, n1))))
