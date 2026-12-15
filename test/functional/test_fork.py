# This file is part of "austin" which is released under GPL.
#
# See file LICENCE or go to http://www.gnu.org/licenses/ for full license
# details.
#
# Austin is a Python frame stack sampler for CPython.
#
# Copyright (c) 2022 Gabriele N. Tornetta <phoenix1987@gmail.com>.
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

import os
import platform
import signal
import sys
from pathlib import Path
from test.utils import allpythons
from test.utils import austin
from test.utils import parse_mojo
from test.utils import get_free_port
from test.utils import has_frame
from test.utils import maps
from test.utils import version_in
from test.utils import processes
from test.utils import python
from test.utils import sum_full_metrics
from test.utils import sum_metrics
from test.utils import target
from test.utils import threads
from test.utils import variants
from test.utils import wait_for_port
from threading import Thread
from time import sleep

import pytest


@allpythons()
@variants
def test_fork_wall_time(austin, py):
    result = austin("-i", "2ms", *python(py), target("target34.py"))
    assert version_in(py, result.stderr or result.stdout), (
        result.stderr or result.stdout
    )

    assert len(processes(result.samples)) == 1
    ts = threads(result.samples)
    assert len(ts) == 2

    assert has_frame(
        result.samples, filename="target34.py", function="keep_cpu_busy", line=32
    )
    assert b"Unwanted" not in result.stdout

    meta = result.metadata

    assert meta["mode"] == "wall"

    a, _ = sum_metrics(result.samples)
    d = int(meta["duration"])

    assert 0 < a < 2.1 * d

    if austin == "austinp":
        ms = maps(result.stdout)
        assert len(ms) >= 2, ms
        assert [_ for _ in ms if "python" in _], ms


@allpythons()
@variants
def test_fork_cpu_time_cpu_bound(py, austin):
    result = austin("-ci", "1ms", *python(py), target("target34.py"))
    assert result.returncode == 0, result.stderr or result.stdout

    assert has_frame(
        result.samples, filename="target34.py", function="keep_cpu_busy", line=32
    )
    assert b"Unwanted" not in result.stdout

    meta = result.metadata

    assert meta["mode"] == "cpu"

    a, _ = sum_metrics(result.samples)
    d = int(meta["duration"])

    assert 0 < a < 2.1 * d


@allpythons()
@variants
def test_fork_cpu_time_idle(py, austin):
    result = austin("-ci", "1ms", *python(py), target("sleepy.py"))
    assert result.returncode == 0, result.stderr or result.stdout

    assert has_frame(result.samples, filename="sleepy.py", function="<module>")

    meta = result.metadata

    a, _ = sum_metrics(result.samples)
    d = int(meta["duration"])

    assert a < 1.1 * d


@pytest.mark.parametrize("args", ("-m", "-cm"))
@allpythons()
def test_fork_memory(py, args):
    result = austin(args, "-i", "1ms", *python(py), target("target34.py"))
    assert result.returncode == 0, result.stderr or result.stdout

    # With the GIL disabled, memory deltas are split across running threads,
    # so we expect a warning about possibly inaccurate results.
    assert ("requires Python with the GIL" in result.stderr) == py.endswith("t")

    assert has_frame(result.samples, "target34.py", "keep_cpu_busy", 32)

    meta = result.metadata

    assert meta["mode"] == "memory"

    d = int(meta["duration"])
    assert d > 100000

    ms = [_.metrics.memory for _ in result.samples]
    alloc = sum(_ for _ in ms if _ > 0)
    dealloc = sum(-_ for _ in ms if _ < 0)

    if py.endswith("t"):
        # Free-threaded builds use mimalloc, which might hold on to freed pages,
        # so the RSS is not guaranteed to drop during the run.
        assert alloc
    else:
        assert alloc * dealloc


@allpythons()
def test_fork_output(py, tmp_path: Path):
    datafile = tmp_path / "test_fork_output.austin"

    result = austin(
        "-i", "1ms", "-o", str(datafile), *python(py), target("target34.py")
    )
    assert result.returncode == 0, result.stderr or result.stdout

    assert "Unwanted" in result.stdout

    samples, meta = parse_mojo(datafile.read_bytes())

    assert has_frame(samples, "target34.py", "keep_cpu_busy", 32)

    assert meta["mode"] == "wall"

    a, _ = sum_metrics(samples)
    d = int(meta["duration"])

    assert 0 < 0.9 * d < a < 2.1 * d


# Support for multiprocess is attach-like and seems to suffer from the same
# issues as attach tests on Windows.
@pytest.mark.xfail(platform.system() == "Windows", reason="Does not pass in Windows CI")
@allpythons()
def test_fork_multiprocess(py):
    result = austin("-Ci", "1ms", *python(py), target("target_mp.py"))
    assert result.returncode == 0, result.stderr or result.stdout

    ps = processes(result.samples)
    assert len(ps) >= 3, ps

    meta = result.metadata
    assert meta["multiprocess"] == "on", meta
    assert meta["mode"] == "wall", meta

    assert has_frame(result.samples, "target_mp.py", "do")
    assert has_frame(result.samples, "target_mp.py", "fact", 31)


@allpythons()
def test_fork_full_metrics(py):
    result = austin("-i", "10ms", "-f", *python(py), target("target34.py"))
    assert version_in(py, result.stderr or result.stdout), (
        result.stderr or result.stdout
    )

    assert len(processes(result.samples)) == 1
    ts = threads(result.samples)
    assert len(ts) == 2, ts

    assert has_frame(result.samples, "target34.py", "keep_cpu_busy", 32)
    assert b"Unwanted" not in result.stdout

    meta = result.metadata

    assert meta["mode"] == "full"

    wall, cpu, alloc, dealloc = sum_full_metrics(result.samples)
    d = int(meta["duration"])

    assert 0 < 0.9 * d < wall < 2.1 * d
    assert 0 < cpu <= wall
    if py.endswith("t"):
        # Free-threaded builds use mimalloc, which might hold on to freed pages,
        # so the RSS is not guaranteed to drop during the run.
        assert alloc
    else:
        assert alloc * dealloc


@pytest.mark.parametrize("exposure", (1, 2))
@pytest.mark.parametrize("children", ([], ["-C"]))
@allpythons()
def test_fork_exposure(py, exposure, children):
    result = austin(
        "-i",
        "100ms",
        *children,
        "-x",
        str(exposure),
        *python(py),
        target("sleepy.py"),
        "1",
        expect_fail=True if sys.platform == "win32" else 256 - signal.SIGINT,
    )

    assert has_frame(result.samples, "sleepy.py", "<module>")

    meta = result.metadata

    assert meta["mode"] == "wall"

    d = int(meta["duration"]) / 1e6  # seconds
    assert abs(d - exposure) <= 0.5


@variants
@allpythons(min=(3, 11))
def test_qualnames(py, austin):
    result = austin("-i", "1ms", *python(py), target("qualnames.py"))
    assert version_in(py, result.stderr or result.stdout), (
        result.stderr or result.stdout
    )

    assert len(processes(result.samples)) == 1
    ts = threads(result.samples)
    assert len(ts) == 1

    assert has_frame(result.samples, "qualnames.py", "Foo.run")
    assert has_frame(result.samples, "qualnames.py", "Bar.run")


@pytest.mark.parametrize(
    "prefix,width",
    [
        ("gen_", 4),
        # Long names are compared by their tail, and unpadded numbers make
        # recycled names change length.
        ("gen_" + "x" * 300 + "_", 0),
    ],
    ids=["short", "long"],
)
@variants
@allpythons()
def test_fork_volatile_code(py, austin, prefix, width):
    # Module and class bodies are freed once they have run, and new ones are
    # likely to reuse their addresses. Check that frames for recycled code
    # objects are not reported with the names of the ones they replaced.
    n = 50
    result = austin(
        "-i",
        "1ms",
        *python(py),
        target("volatile_code.py"),
        str(n),
        "0.02",
        prefix,
        str(width),
    )
    assert version_in(py, result.stderr or result.stdout), (
        result.stderr or result.stdout
    )

    seen = set()
    total = 0
    mismatches = []
    for sample in result.samples:
        if not sample.frames:
            continue

        ids = set()
        gen = []
        bad = False
        for frame in sample.frames:
            filename = Path(frame.filename).name
            if not (filename.startswith(prefix) and filename.endswith(".py")):
                continue
            gen.append((filename[-20:], frame.function))
            file_id = filename.removeprefix(prefix).removesuffix(".py")
            if frame.function == "<module>":
                ids.add(file_id)
            elif frame.function.startswith("C_"):
                ids.add(frame.function[2:])
                bad |= frame.function[2:] != file_id

        if not ids:
            continue

        total += 1
        if bad or len(ids) > 1:
            mismatches.append(gen)
        seen |= ids

    # The odd sample might be taken while the stack is changing, and before
    # 3.12 a recycled entry might be reported with its old names until its
    # strings are next checked (see CODE_STRING_CHECK_PERIOD), which is much
    # shorter than an iteration. Entries that stay stale cause many more.
    assert len(mismatches) <= total * 15 // 100, (
        len(mismatches),
        total,
        mismatches[:5],
    )

    # Guard against stale entries that are consistently wrong, e.g. always
    # reporting the first generated module.
    assert len(seen) > n // 2, (len(seen), total, result.metadata)


@pytest.mark.parametrize("mode", ["parent", "grandparent", "partial"])
@variants
@allpythons()
def test_fork_stale_callers(py, austin, mode):
    # A function that blocks on the same instruction is called by two callers
    # in turns. Check that repeated stacks are not reported with the callers
    # of an earlier call.
    n = 30
    result = austin(
        "-i", "1ms", *python(py), target("stale_callers.py"), mode, str(n), "0.04"
    )
    assert version_in(py, result.stderr or result.stdout), (
        result.stderr or result.stdout
    )

    # The samples of the target's only thread, in the order they were taken.
    keys = []
    for sample in result.samples:
        names = {
            f.function
            for f in (sample.frames or ())
            if Path(f.filename).name == "stale_callers.py"
        }
        callers = names & {"caller_a", "caller_b"}
        if len(callers) == 1 and names & {"leaf", "run"}:
            keys.append(("leaf" in names, callers.pop()))

    # Enough samples for runs of at least 3 per call (austinp samples slowly).
    counts = {k: keys.count(k) for k in set(keys)}
    assert len(keys) >= n * 5, counts

    if mode == "partial":
        # Only caller_b calls leaf.
        wrong = counts.get((True, "caller_a"), 0) + counts.get((False, "caller_b"), 0)
        assert wrong <= len(keys) * 5 // 100, counts

    # Each call should show up as a run of samples with its caller. Ignore the
    # odd sample taken while the stack is changing.
    runs = []
    for k in keys:
        if runs and runs[-1][0] == k:
            runs[-1][1] += 1
        else:
            runs.append([k, 1])
    calls = []
    for k, length in runs:
        if length >= 3 and (not calls or calls[-1] != k):
            calls.append(k)
    assert len(calls) >= n * 3 // 4, (len(calls), counts)


@variants
@allpythons()
def test_fork_non_ascii_names(py, austin):
    # The names in the target cover every kind of str object: latin-1 (1 byte
    # per character), UCS-2 (2 bytes) and UCS-4 (4 bytes, the file name).
    result = austin("-i", "1ms", *python(py), target("non_ascii.py"))
    assert version_in(py, result.stderr or result.stdout), (
        result.stderr or result.stdout
    )

    # Python 3.10 has no co_qualname, so methods are reported by name only.
    has_qualnames = tuple(int(_) for _ in py.rstrip("t").split(".")) >= (3, 11)
    method = "Clé.método" if has_qualnames else "método"

    names = {
        (Path(f.filename).name, f.function)
        for s in result.samples
        for f in (s.frames or ())
    }
    for function in ("función", "函数", method):
        assert has_frame(result.samples, "módulo_函数_🐍.py", function), sorted(names)

    # Lone surrogates can't be encoded as UTF-8, so they become U+FFFD.
    assert has_frame(result.samples, "bad_�.py", "reemplazo"), sorted(names)

    ts = {thread for _, thread, _ in threads(result.samples)}
    assert "hilo_ñ" in ts, ts


@allpythons()
def test_fork_thread_names(py):
    result = austin("-i", "1ms", *python(py), target("target34.py"))
    assert result.returncode == 0, result.stderr or result.stdout

    ts = {thread for _, thread, _ in threads(result.samples)}
    assert ts == {"MainThread", "SecondThread"}, ts


@allpythons()
def test_fork_thread_names_single(py):
    result = austin("-i", "1ms", *python(py), target("sleepy.py"))
    assert result.returncode == 0, result.stderr or result.stdout

    ts = {thread for _, thread, _ in threads(result.samples)}
    assert ts == {"MainThread"}, ts


@allpythons()
def test_fork_thread_names_transition(py):
    """Starts single-threaded (no threading module), then imports threading and
    spawns named workers.  Verifies the NAME_NO_THREADING → NAME_RESOLVED
    transition: the main thread should be "MainThread" from the single-thread
    path, and the workers should be resolved via threading._active."""
    result = austin("-i", "1ms", *python(py), target("target_thread_names.py"))
    assert result.returncode == 0, result.stderr or result.stdout

    ts = {thread for _, thread, _ in threads(result.samples)}
    assert ts == {"MainThread", "Worker1", "Worker2"}, ts


@allpythons()
def test_no_logging(py, monkeypatch):
    monkeypatch.setenv("AUSTIN_NO_LOGGING", "1")
    result = austin("-i", "1ms", *python(py), target("target34.py"))
    assert has_frame(result.samples, "target34.py", "keep_cpu_busy", 32)
    assert result.returncode == 0, result.stderr or result.stdout


@allpythons()
def test_max_page_size(py, monkeypatch):
    monkeypatch.setenv("AUSTIN_PAGE_SIZE_CAP", "1024")
    result = austin("-i", "1ms", *python(py), target("target34.py"))
    assert has_frame(result.samples, "target34.py", "keep_cpu_busy", 32)
    assert result.returncode == 0, result.stderr or result.stdout


@pytest.mark.skipif(sys.platform == "win32", reason="Terminate signal not supported")
@allpythons()
def test_fork_term_signal(py):
    austin.args = ("-i", "10ms", *python(py), target("sleepy.py"), "5")
    austin.expect_fail = True if sys.platform == "win32" else 256 - signal.SIGTERM

    duration = 1
    with austin as result:
        sleep(duration)
        result.terminate()

    meta = result.metadata

    assert int(meta["duration"])


@pytest.mark.skipif(sys.platform == "win32", reason="Interrupt signal not supported")
@allpythons()
def test_fork_int_signal(py):
    austin.args = ("-i", "10ms", *python(py), target("sleepy.py"), "5")
    austin.expect_fail = True if sys.platform == "win32" else 256 - signal.SIGINT

    duration = 1
    with austin as result:
        sleep(duration)
        os.kill(result.pid, signal.SIGINT)

    meta = result.metadata

    assert int(meta["duration"])


@pytest.mark.skipif(sys.platform == "win32", reason="UNIX only")
@pytest.mark.parametrize("children", ([], ["-C"]))
@allpythons()
@variants
def test_fork_exec(austin, py, children):
    port = get_free_port()

    # target_exec.py blocks on accept() until we connect -- the connection
    # itself is what lets it proceed to exec(), so there's no fixed delay
    # to guess and nothing to race against austin's own initial attach.
    # This runs in the background because austin(...) below is a single
    # blocking call for the whole capture.
    trigger = Thread(target=wait_for_port, args=("localhost", port))
    trigger.start()

    result = austin(
        "-i", "1ms", *children, *python(py), target("target_exec.py"), str(port)
    )
    trigger.join()

    assert version_in(py, result.stderr or result.stdout), (
        result.stderr or result.stdout
    )

    assert len(processes(result.samples)) == 1
    ts = threads(result.samples)
    assert len(ts) == 2

    assert has_frame(
        result.samples, filename="target34.py", function="keep_cpu_busy", line=32
    )
    assert b"Unwanted" not in result.stdout

    meta = result.metadata

    assert meta["mode"] == "wall"

    a, _ = sum_metrics(result.samples)
    d = int(meta["duration"])

    assert 0 < a < 2.1 * d

    if austin == "austinp":
        ms = maps(result.stdout)
        assert len(ms) >= 2, ms
        assert [_ for _ in ms if "python" in _], ms
