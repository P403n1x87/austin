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
from shutil import rmtree
from test.utils import allpythons
from test.utils import austin
from test.utils import austinp
from test.utils import has_frame
from test.utils import requires_sudo
from test.utils import retry_until
from test.utils import run_python
from test.utils import sum_metrics
from test.utils import target
from test.utils import threads
from test.utils import variants
from time import sleep

import pytest
from flaky import flaky


@requires_sudo
@pytest.mark.parametrize(
    "mode,mode_meta", [("-i", "wall"), ("-ci", "cpu"), ("-Ci", "wall"), ("-Cci", "cpu")]
)
@allpythons()
@variants
def test_attach_wall_time(austin, py, mode, mode_meta):
    with run_python(py, target("sleepy.py"), "2") as p:
        sleep(0.5)

        result = austin(mode, "2ms", "-p", str(p.pid))
        assert result.returncode == 0

        ts = threads(result.samples)
        assert len(ts) == 1

        assert has_frame(result.samples, filename="sleepy.py", function="<module>")

        meta = result.metadata

        assert meta["mode"] == mode_meta

        a, _ = sum_metrics(result.samples)
        d = int(meta["duration"])

        assert a <= 1.1 * d


@requires_sudo
@pytest.mark.parametrize("exposure", [1, 2])
@allpythons()
def test_attach_exposure(py, exposure):
    with run_python(py, target("sleepy.py"), "3") as p:
        result = austin(
            "-i",
            "100ms",
            "-x",
            str(exposure),
            "-p",
            str(p.pid),
            expect_fail=True if sys.platform == "win32" else 256 - signal.SIGINT,
        )

        assert has_frame(result.samples, filename="sleepy.py", function="<module>")

        meta = result.metadata

        d = int(meta["duration"]) / 1e6  # seconds

        assert abs(d - exposure) <= 0.5

        p.kill()


@requires_sudo
@allpythons()
def test_where(py):
    with run_python(py, target("sleepy.py"), sleep_after=1) as p:
        result = austin("-w", str(p.pid))
        assert result.returncode == 0

        assert "Process" in result.stdout
        assert "Thread" in result.stdout
        assert "sleepy.py" in result.stdout
        assert "<module>" in result.stdout


@requires_sudo
@allpythons()
def test_where_multiple_times(py):
    n = 10
    with run_python(py, target("sleepy.py"), str(n), sleep_after=1) as p:
        for _ in range(n):
            result = austin("-w", str(p.pid))
            assert result.returncode == 0

            assert "Process" in result.stdout
            assert "Thread" in result.stdout
            assert "sleepy.py" in result.stdout
            assert "<module>" in result.stdout


@flaky
@requires_sudo
@pytest.mark.xfail(platform.system() == "Windows", reason="Does not pass in Windows CI")
@allpythons()
def test_where_multiprocess(py):
    def count(result, word):
        return sum(1 for line in result.stdout.splitlines() if word in line)

    with run_python(py, target("target_mp.py")) as p:
        # The children show up before they reach fact, so wait for the
        # stacks we expect rather than for the processes alone.
        result = retry_until(
            lambda: austin("-Cw", str(p.pid)),
            lambda r: count(r, "Process") >= 3
            and count(r, "fact") == 2
            and count(r, "join") == 1,
            timeout=30,
        )
        assert result.returncode == 0, result.stdout
        assert count(result, "Process") >= 3, result.stdout
        assert count(result, "fact") == 2, result.stdout
        assert count(result, "join") == 1, result.stdout


@pytest.mark.xfail(reason="Fails in CI with some Python versions")
@requires_sudo
@allpythons()
def test_where_kernel_austinp(py):
    with run_python(py, target("sleepy.py"), sleep_after=1) as p:
        result = austinp("-kw", str(p.pid))
        assert result.returncode == 0

        assert "Process" in result.stdout
        assert "Thread" in result.stdout
        assert "sleepy.py" in result.stdout
        assert "<module>" in result.stdout
        assert "libc" in result.stdout
        assert "do_syscall" in result.stdout


@requires_sudo
@allpythons()
def test_attach_thread_names(py):
    with run_python(py, target("target34.py")) as p:
        # A fixed sleep before the one-shot sample raced SecondThread's
        # startup under load (worse on free-threaded builds, where thread
        # creation does more work) -- poll instead, taking a fresh sample
        # each time, until both threads have actually shown up.
        result = retry_until(
            lambda: austin("-i", "1ms", "-p", str(p.pid)),
            lambda r: (
                {t for _, t, _ in threads(r.samples)} == {"MainThread", "SecondThread"}
            ),
        )
        assert result.returncode == 0, result.stderr or result.stdout

        ts = {thread for _, thread, _ in threads(result.samples)}
        assert ts == {"MainThread", "SecondThread"}, ts


@requires_sudo
@allpythons()
def test_attach_thread_names_single(py):
    with run_python(py, target("sleepy.py"), sleep_after=0.5) as p:
        result = austin("-i", "1ms", "-p", str(p.pid))
        assert result.returncode == 0, result.stderr or result.stdout

        ts = {thread for _, thread, _ in threads(result.samples)}
        assert ts == {"MainThread"}, ts


@requires_sudo
@allpythons()
def test_attach_thread_names_transition(py):
    """Attaches while the process is single-threaded (phase 1), then the
    target imports threading and spawns named workers (phase 2).  Verifies
    that Austin resolves the transition from the single-thread "MainThread"
    path to full threading._active lookup."""
    with run_python(py, target("target_thread_names.py")) as p:
        sleep(0.5)

        result = austin("-i", "1ms", "-p", str(p.pid))
        assert result.returncode == 0, result.stderr or result.stdout

        ts = {thread for _, thread, _ in threads(result.samples)}
        assert ts == {"MainThread", "Worker1", "Worker2"}, ts


@pytest.mark.parametrize("prefix", [[], ["unshare", "-p", "-f", "-r"]])
@pytest.mark.skipif(platform.system() != "Linux", reason="Linux only")
@requires_sudo
@allpythons()
def test_attach_container_like(py, tmp_path, prefix):
    """Test in container-like conditions.

    We test that we can still attach Austin to a running process even if we
    don't have access to the binary files to determine the location of the
    symbols. We also test against an interpreter started in a different PID
    namespace to emulate a container as closely as possible.
    """
    if prefix and os.getenv("CI") == "true":
        pytest.xfail("PID namespace case not yet reliable in CI")

    venv_path = tmp_path / ".venv"
    p = run_python(py, "-m", "venv", "--copies", str(venv_path))
    p.wait(30)
    assert 0 == p.returncode, "Virtual environment was created successfully"

    env = os.environ.copy()
    env["LD_LIBRARY_PATH"] = str(venv_path / "lib")
    env["PATH"] = str(venv_path / "bin") + os.pathsep + env["PATH"]
    # Give the target enough lifetime (sleepy.py sleeps `interval` seconds
    # twice) that a successful attach -- which then blocks sampling until
    # the target exits, since "-Cp" has no exposure limit -- has real time
    # left to collect a useful sample, rather than attaching moments before
    # the target's natural death and coming back empty.
    with run_python(
        py, target("sleepy.py"), "10", env=env, prefix=prefix, sleep_after=0.5
    ) as p:
        rmtree(venv_path)

        # With a prefix like "unshare -p -f -r", the PID we attach to is the
        # launcher, not the exec'd Python interpreter -- austin's own "-C"
        # fallback needs that child to have actually forked+exec'd by the
        # time it scans for it. A failed attach returns fast (no child
        # found yet), so retry_until gets several real attempts cheaply;
        # poll instead of trusting a single fixed-delay snapshot.
        result = retry_until(
            lambda: austin("-Cp", str(p.pid)),
            lambda r: has_frame(r.samples, filename="sleepy.py", function="<module>"),
        )
        assert result.returncode == 0, result.stderr or result.stdout

        ts = threads(result.samples)
        assert len(ts) == 1, result.stderr or result.stdout

        assert has_frame(result.samples, filename="sleepy.py", function="<module>")

        meta = result.metadata

        a, _ = sum_metrics(result.samples)
        d = int(meta["duration"])

        assert abs(a - d) <= (a + d) * 0.25


@requires_sudo
@allpythons()
def test_attach_path_metadata(py, tmp_path, monkeypatch):
    # Make sure that Austin cannot get the values from its own environment.
    monkeypatch.delenv("VIRTUAL_ENV", raising=False)
    monkeypatch.delenv("PYTHONPATH", raising=False)

    venv = os.path.join("some", "venv")
    pythonpath = os.pathsep.join(["foo", "bar"])
    # Pad the environment to exercise reading large environment blocks.
    env = dict(
        os.environ,
        VIRTUAL_ENV=venv,
        PYTHONPATH=pythonpath,
        AUSTIN_TEST_PADDING="x" * 16384,
    )

    with run_python(py, target("sleepy.py"), "2", env=env, cwd=tmp_path) as p:
        sleep(0.5)

        result = austin("-i", "10ms", "-p", str(p.pid))
        assert result.returncode == 0

        meta = result.metadata

        assert os.path.samefile(meta["cwd"], tmp_path), meta
        assert meta["venv"] == venv, meta
        assert meta["pythonpath"] == pythonpath, meta


@requires_sudo
@allpythons()
def test_attach_path_metadata_unset(py, monkeypatch):
    monkeypatch.delenv("VIRTUAL_ENV", raising=False)
    monkeypatch.delenv("PYTHONPATH", raising=False)

    with run_python(py, target("sleepy.py"), "2") as p:
        sleep(0.5)

        result = austin("-i", "10ms", "-p", str(p.pid))
        assert result.returncode == 0

        meta = result.metadata

        assert "cwd" in meta, meta
        assert "venv" not in meta, meta
        assert "pythonpath" not in meta, meta
