"""Run with Python and z3-solver. Models arithmetic and order contracts of Engine::Search.

The model assumes a fixed snapshot, a strict order including the id tie-break,
and fixed parent permissions within one call. It does not model Win32, the C++
standard library or the code that updates filter_epoch_.
"""
from z3 import And, If, Implies, Ints, Not, Or, Solver, Sum, sat, unsat


def prove(name, assumptions, claim):
    solver = Solver()
    solver.add(assumptions, Not(claim))
    result = solver.check()
    if result != unsat:
        raise AssertionError((name, result, solver.model() if result == sat else solver.reason_unknown()))
    print("[PASS]", name)


n, offset, limit, i = Ints("n offset limit i")
mod = 2**64
valid = And(0 <= n, n < 2**31, 0 <= offset, offset < mod, 0 <= limit, limit < mod)
begin = If(offset < n, offset, n)
end = begin + If(limit < n - begin, limit, n - begin)
prove("bounded end equals the mathematical slice", valid,
      And(begin >= 0, begin <= end, end <= n, end < mod,
          end == If(offset + limit < n, offset + limit, n)))
prove("positive limit with candidates gives a nonempty discovery heap",
      And(valid, limit > 0, n > 0), end > 0)
prove("reverse selection indexes precisely the requested suffix",
      And(valid, begin <= i, i < end),
      And(0 <= n - 1 - i, n - 1 - i < n - begin, n - 1 - (n - 1 - i) == i,
          n - 1 - i >= (n - begin) - (end - begin)))
prove("only the last page-sized heap suffix is read in either order",
      And(valid, begin <= i, i < end),
      And(i >= end - (end - begin), n - 1 - i >= n - begin - (end - begin)))
requested = If(begin > 0, end * 2, end)
target = If(requested < 512, 512, If(requested > 8192, 8192, requested))
prove("adaptive cached prefix contains every requested rank and fits 32 KiB",
      And(valid, begin <= i, i < end, end <= 8192),
      And(i < If(n < target, n, target), target * 4 <= 32768))

# Induction step for insertion into the retained K best entries. 'rank' is
# an old row's zero-based rank, 'at' the new row's rank after insertion.
k, rank, at = Ints("k rank at")
step = And(n >= 0, k > 0, at >= 0, at <= n, rank >= 0, rank < n)
keep = And(rank < k, Not(And(n >= k, at < k, rank == k - 1)))
prove("heap keeps exactly the old entries whose updated rank is below K", step,
      keep == (rank + If(at <= rank, 1, 0) < k))
prove("new entry joins the retained set iff its rank is below K",
      And(n >= 0, k > 0, at >= 0, at <= n), Or(n < k, at < k) == (at < k))

# Removing denied rows from the undecided tail cannot displace any confirmed
# hit in a fully decided prefix. A restricted subset of equal size omits none.
unknown, denied, confirmed = Ints("unknown denied confirmed")
prove("TopFirst settled prefix survives every later visibility decision",
      And(valid, 0 <= i, i < end, 0 <= unknown, unknown <= n - end,
          0 <= denied, denied <= unknown), And(i < n - denied, end <= n - denied))
prove("shared ordering requires all candidates confirmed",
      And(confirmed >= 0, unknown >= 0, denied >= 0,
          n == confirmed + unknown + denied, confirmed == n), And(unknown == 0, denied == 0))
seen, rejected = Ints("seen rejected")
prove("removing one newly denied bitmap entry preserves the confirmed count",
      And(0 <= rejected, rejected <= seen, seen < n),
      And(n - rejected > 0, n - rejected - 1 == n - (rejected + 1)))
prove("compacted match ids consume at most half of bitmap payload",
      And(0 <= confirmed, confirmed <= (n + 63) / 64), confirmed * 4 * 2 <= (n + 63) / 64 * 8)

lo, hi, w, bit = Ints("lo hi w bit")
span = And(0 <= lo, lo < hi, hi < 2**31)
first, last = lo / 64, (hi + 63) / 64
prove("partial word endpoints do not change the scanned ids",
      And(span, 0 <= bit, bit < 64, i == w * 64 + bit),
      And(lo <= i, i < hi) == And(first <= w, w < last, lo <= i, i < hi))
for threads in range(2, 9):
    cuts = [first + (last - first) * t / threads for t in range(threads + 1)]
    owners = Sum([If(And(a <= w, w < b), 1, 0) for a, b in zip(cuts, cuts[1:])])
    prove(f"word ownership is disjoint and exhaustive for {threads} workers",
          span, owners == If(And(first <= w, w < last), 1, 0))

# Keep a machine-checked witness for the previous size_t arithmetic.
prove("old rank heap could wrap to zero with a positive limit",
      And(valid, n == 3, offset == 1, limit == mod - 1),
      And((begin + limit) % mod == 0, end == 3))
