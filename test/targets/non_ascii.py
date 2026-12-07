# Run code whose file, function, class and thread names are not ASCII, so that
# a profiler has to decode every kind of str object: compact ASCII, and
# compact latin-1 (1 byte per character), UCS-2 (2 bytes) and UCS-4 (4 bytes).

import threading
from time import monotonic


def busy(duration):
    end = monotonic() + duration
    while monotonic() < end:
        for j in range(100):
            j = j * j + j - (j >> 1)


SRC = """
def función():  # latin-1
    busy(DURATION)

def 函数():  # UCS-2
    función()

class Clé:  # latin-1 qualname
    def método(self):
        函数()
"""

# The file name has a character outside the BMP, so it is stored as UCS-4.
namespace = {"busy": busy, "DURATION": 1.0}
exec(compile(SRC, "módulo_函数_🐍.py", "exec"), namespace)

# Undecodable bytes in file names are decoded to lone surrogates, which UTF-8
# can't represent.
surrogate = {"busy": busy}
exec(compile("def reemplazo():\n    busy(0.5)\n", "bad_\udcff.py", "exec"), surrogate)

thread = threading.Thread(target=namespace["Clé"]().método, name="hilo_ñ")
thread.start()
namespace["函数"]()
surrogate["reemplazo"]()
thread.join()
