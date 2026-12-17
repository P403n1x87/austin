# This file is part of "austin" which is released under GPL.
#
# See file LICENCE or go to http://www.gnu.org/licenses/ for full license
# details.
#
# Austin is a Python frame stack sampler for CPython.
#
# Copyright (c) 2026 Gabriele N. Tornetta <phoenix1987@gmail.com>.
# All rights reserved.
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
# You should have received a copy of the GNU General Public License
# along with this program.  If not, see <http://www.gnu.org/licenses/>.

# Unnamed tasks and a named one. Their names are written to the file given as
# the second argument only after sampling, as get_name() turns counters into str.

import asyncio
import json
import socket
import sys

# Port to connect to once the tasks are running ("-" for none); see
# run_python_when_ready in test/utils.py.
READY_PORT = int(sys.argv[1]) if len(sys.argv) > 1 and sys.argv[1] != "-" else None
NAMES_FILE = sys.argv[2] if len(sys.argv) > 2 else None


async def unnamed_alpha():
    await asyncio.sleep(1000)


async def unnamed_beta():
    await asyncio.sleep(1000)


async def unnamed_gamma():
    await asyncio.sleep(1000)


async def named_delta():
    await asyncio.sleep(1000)


async def main():
    tasks = {
        f.__name__: asyncio.create_task(f())
        for f in (unnamed_alpha, unnamed_beta, unnamed_gamma)
    }
    named = asyncio.create_task(named_delta(), name="delta")

    if READY_PORT is not None:
        socket.create_connection(("127.0.0.1", READY_PORT)).close()

    await asyncio.sleep(1 if READY_PORT is None else 300)

    # Asking for the names turns the counters into str objects, so only now.
    names = {k: t.get_name() for k, t in tasks.items()}
    names[named_delta.__name__] = named.get_name()
    if NAMES_FILE is not None:
        with open(NAMES_FILE, "w") as f:
            json.dump(names, f)

    for t in (*tasks.values(), named):
        t.cancel()


if __name__ == "__main__":
    asyncio.run(main())
