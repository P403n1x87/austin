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

# Tasks awaited through a plain Future rather than directly. From CPython
# 3.14.11 and 3.15.3, the tasks that shield() and as_completed() wrap (and
# gather(), see target_asyncio.py) record that Future as their waiter, and the
# Future records the task awaiting it, so the waiting task is only reachable
# through it.

import asyncio
import socket
import sys

# When run by the test suite, the first argument is the port of a socket to
# connect to once every task is suspended in its sleep; the target then stays
# in that state until it is killed, instead of finishing on its own schedule
# (see run_python_when_ready in test/utils.py). Run without arguments, it
# behaves as a plain script.
READY_PORT = int(sys.argv[1]) if len(sys.argv) > 1 else None


def notify_ready():
    if READY_PORT is not None:
        socket.create_connection(("127.0.0.1", READY_PORT)).close()


HOLD = 0 if READY_PORT is None else 300

# shielded_work and both completing_work tasks are the last to start, after
# shielder and collector have already suspended on the Futures wrapping them.
sleepers = 0


async def sleep_then_notify(delay):
    global sleepers

    sleepers += 1
    if sleepers == 3:
        notify_ready()

    await asyncio.sleep(delay + HOLD)


async def shielded_work():
    await sleep_then_notify(5)


async def shielder():
    inner = asyncio.create_task(shielded_work(), name="shielded")
    await asyncio.shield(inner)


async def completing_work(n):
    await sleep_then_notify(5 + n)


async def collector():
    tasks = [
        asyncio.create_task(completing_work(i), name=f"completing-{i}")
        for i in range(2)
    ]
    async for t in asyncio.as_completed(tasks):
        await t


async def main():
    await asyncio.gather(
        asyncio.create_task(shielder(), name="shielder"),
        asyncio.create_task(collector(), name="collector"),
    )


if __name__ == "__main__":
    asyncio.run(main())
