import sys
from pathlib import Path
from test.cunit import SRC
from test.cunit import CModule

HERE = Path(__file__).parent

CFLAGS = ["-g", "-fprofile-arcs", "-ftest-coverage", "-fPIC"]

EXTRA_SOURCES = [
    SRC / "argparse.c",
    SRC / "env.c",
    SRC / "error.c",
    SRC / "events.c",
    SRC / "logging.c",
    SRC / "stack.c",
]

# The C side is a test shim that builds fake str objects for _string_remote. It
# must not share this module's name, or Python would import the shared object.
sys.modules[__name__] = CModule.compile(
    HERE / "py_string_shim", cflags=CFLAGS, extra_sources=EXTRA_SOURCES
)
