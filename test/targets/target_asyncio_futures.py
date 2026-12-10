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


async def shielded_work():
    await asyncio.sleep(5)


async def shielder():
    inner = asyncio.create_task(shielded_work(), name="shielded")
    await asyncio.shield(inner)


async def completing_work(n):
    await asyncio.sleep(5 + n)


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
