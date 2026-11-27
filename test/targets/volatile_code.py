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


SRC = "class C_{i:04d}:\n    busy({duration})\n"

n = int(sys.argv[1]) if len(sys.argv) > 1 else 200
duration = float(sys.argv[2]) if len(sys.argv) > 2 else 0.005

for i in range(n):
    exec(
        compile(SRC.format(i=i, duration=duration), f"gen_{i:04d}.py", "exec"),
        {"busy": busy},
    )
