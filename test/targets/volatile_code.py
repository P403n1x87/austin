# Create and run many short-lived module and class bodies. Each generated
# module has the same shape, so that its code objects (and their name strings)
# are likely to be allocated at the address of the ones just freed. A profiler
# that caches code objects by address must notice that they have changed.

import sys
from time import monotonic


def busy(duration):
    # Spend the time on many bytecode instructions rather than in a single
    # call, so that consecutive samples rarely have the same top frame and
    # instruction, which would make Austin repeat the previous stack.
    end = monotonic() + duration
    while monotonic() < end:
        for j in range(100):
            j = j * j + j - (j >> 1)


SRC = "class C_{i}:\n    busy({duration})\n"

n = int(sys.argv[1]) if len(sys.argv) > 1 else 200
duration = float(sys.argv[2]) if len(sys.argv) > 2 else 0.005
# The prefix of the generated file names, and the width of their numbers (0
# for no padding, so that the names change length too).
prefix = sys.argv[3] if len(sys.argv) > 3 else "gen_"
width = int(sys.argv[4]) if len(sys.argv) > 4 else 4

for i in range(n):
    num = f"{i:0{width}d}" if width else str(i)
    exec(
        compile(SRC.format(i=num, duration=duration), f"{prefix}{num}.py", "exec"),
        {"busy": busy},
    )
