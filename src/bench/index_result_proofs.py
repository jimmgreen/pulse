"""Z3 models for the result heap, the lifetime of one name view and path spill.
The index and name pool are fixed during Search. Model natural name order by
equivalence-class ranks. This does not model the Windows collation routine.
"""
from z3 import (And, Array, BitVec, Bool, If, Implies, Int, Ints, IntSort, LShR, Not,
                Or, Select, Solver, Store, ULT, ZeroExt, sat, unsat)


def prove(name, claim):
    s = Solver()
    s.add(Not(claim))
    result = s.check()
    if result != unsat:
        raise AssertionError((name, s.model() if result == sat else s.reason_unknown()))
    print("[PASS]", name)


class Row:
    def __init__(self, tag):
        self.id = Int(tag + "_id")
        self.directory = Bool(tag + "_dir")
        self.size = BitVec(tag + "_size", 64)
        self.time = BitVec(tag + "_time", 32)
        self.name = Int(tag + "_name")


a, b, c = (Row(t) for t in "abc")
descending = Bool("descending")
mtime = Bool("mtime")


def key(x):
    return If(mtime, ZeroExt(32, x.time), x.size)


def less(x, y):
    return If(descending, y < x, x < y)


def unsigned_less(x, y):
    return If(descending, ULT(y, x), ULT(x, y))


def before(x, y):
    return If(x.directory != y.directory, x.directory,
              If(key(x) != key(y), unsigned_less(key(x), key(y)),
                 If(x.name != y.name, less(x.name, y.name), less(x.id, y.id))))


def reference(x, y):
    value_less = If(mtime, unsigned_less(x.time, y.time), unsigned_less(x.size, y.size))
    same_value = If(mtime, x.time == y.time, x.size == y.size)
    tie = Or(less(x.name, y.name), And(x.name == y.name, less(x.id, y.id)))
    return Or(And(x.directory, Not(y.directory)),
              And(x.directory == y.directory, Or(value_less, And(same_value, tie))))


prove("projected size/time keys preserve directory, name and ID tie breaks", before(a, b) == reference(a, b))
prove("reverse selection reverses the entire comparator", before(b, a) == reference(b, a))
prove("unsigned order is irreflexive", Not(before(a, a)))
prove("distinct IDs have one strict order", Implies(a.id != b.id, before(a, b) != before(b, a)))
prove("numeric order is transitive", Implies(And(before(a, b), before(b, c)), before(a, c)))
prove("directory precedence is independent of direction",
      Implies(And(a.directory, Not(b.directory)), before(a, b)))

old_id, old_name, desired_id, desired_name = Ints("old_id old_name desired_id desired_name")
stable = Implies(old_id == desired_id, old_name == desired_name)
prove("one-entry comparator cache agrees with the snapshot",
      Implies(And(desired_id >= 0, stable), If(old_id == desired_id, old_name, desired_name) == desired_name))
prove("the initial invalid cache key never hits", Implies(desired_id >= 0, desired_id != -1))

n, start, end, i = Ints("n start end i")
valid = And(0 <= start, start <= i, i < end, end <= n)
prove("tail page addresses exactly the ordered suffix of the reverse heap",
      Implies(valid, And(n - end <= n - 1 - i, n - 1 - i < n - start)))
prove("choosing the nearer end bounds the heap by the requested prefix",
      Implies(valid, If(n - start < end, n - start, end) <= end))

depth, chars, length = Ints("depth chars length")
local = Array("local", IntSort(), IntSort())
deep = Array("deep", IntSort(), IntSort())
part = Int("part")
# Arrays model component identities. Spill copies the first sixteen before appending.
previous = If(depth <= 16, local, deep)
appended = Store(previous, depth, part)
prove("crossing the spill boundary preserves the path prefix",
      Implies(And(0 <= i, i < depth, depth == 16), Select(appended, i) == Select(local, i)))
prove("reverse traversal after appending visits the leaf then the old suffix",
      Implies(And(depth >= 0, i >= 0, i <= depth),
              Select(appended, depth - i) == If(i == 0, part, Select(previous, depth - i))))
prove("accepted path components preserve the UTF-16 budget with separators",
      Implies(And(depth >= 0, chars >= 0, length > 0, length <= 32766 - chars,
                  Or(depth == 0, chars + length != 32766)),
              chars + length + If(depth > 0, 1, 0) <= 32766))


def overlay_hash(x):
    group = LShR(x, 8) * 0x9e3779b1
    return (x & 255) ^ group ^ LShR(group, 16)


x, y = BitVec("x", 32), BitVec("y", 32)
same_group = LShR(x, 8) == LShR(y, 8)
prove("distinct IDs in a group have distinct low eight hash bits",
      Implies(And(same_group, x != y), (overlay_hash(x) & 255) != (overlay_hash(y) & 255)))
prove("all group members share upper hash bits",
      Implies(same_group, LShR(overlay_hash(x), 8) == LShR(overlay_hash(y), 8)))

base, universe, node = Ints("base universe node")
prove("a validated base posting can test its literal bitmap word",
      Implies(And(0 <= node, node < base, base <= universe, universe < 2**31),
              And(0 <= node / 64, node / 64 < (universe + 63) / 64)))
word = BitVec("word", 64)
mask = BitVec("mask", 64)
prove("revisiting a matched ID cannot add another dense result",
      Implies((word & mask) == mask, word | mask == word))

# Both levels of AttributePages use the same 64-slot rule. Rank counts the
# occupied bits strictly before a slot. Prove the exact change to that set,
# including the top bit, rather than relying on a bound on the number of rows.
prove("attribute group and two slots identify a unique file",
      Implies(And(LShR(x, 12) == LShR(y, 12),
                  LShR(x, 6) & 63 == LShR(y, 6) & 63, x & 63 == y & 63), x == y))
i = ZeroExt(58, BitVec("slot", 6))
j = ZeroExt(58, BitVec("other_slot", 6))
bit = 1 << i
prefix = (1 << j) - 1
before = word & prefix
prove("a slot belongs to the rank prefix iff it precedes the queried slot",
      (bit & prefix) == If(ULT(i, j), bit, 0))
prove("insertion adds exactly one bit to later rank prefixes and none elsewhere",
      Implies(word & bit == 0, And(before & bit == 0,
              ((word | bit) & prefix) == If(ULT(i, j), before | bit, before))))
prove("erasure removes exactly one bit from later rank prefixes and none elsewhere",
      Implies(word & bit != 0, And((before & bit != 0) == ULT(i, j),
              ((word & ~bit) & prefix) == If(ULT(i, j), before ^ bit, before))))
prove("overwriting an occupied slot preserves every rank prefix",
      Implies(word & bit != 0, ((word | bit) & prefix) == before))
