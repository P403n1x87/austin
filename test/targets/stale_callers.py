# Call the same blocking function from two callers in turns. The callers have
# the same shape, so the frames above them are likely to be at the same
# addresses, and sit on the same instructions, under either of them. A sampler
# that tells repeated stacks apart by their top frame alone keeps reporting the
# caller it saw first.

import sys
from time import sleep


def leaf(d):
    sleep(d)


def middle(d):
    leaf(d)


def run(fn, d):
    fn(d)


def caller_a(fn, *args):
    fn(*args)


def caller_b(fn, *args):
    fn(*args)


mode = sys.argv[1] if len(sys.argv) > 1 else "parent"
n = int(sys.argv[2]) if len(sys.argv) > 2 else 20
d = float(sys.argv[3]) if len(sys.argv) > 3 else 0.05

for i in range(n):
    caller = caller_b if i % 2 else caller_a
    if mode == "parent":
        # leaf is the top frame under either caller.
        args = (leaf, d)
    elif mode == "grandparent":
        # So are middle and leaf, at the same instructions.
        args = (middle, d)
    else:
        # run is the top frame under caller_a, and the caller of leaf, at the
        # same instruction, under caller_b.
        args = (run, sleep if caller is caller_a else leaf, d)
    caller(*args)
