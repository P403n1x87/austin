import typing as t
from collections import Counter
from io import BytesIO
from itertools import chain

import numpy as np
from austin.events import AustinFrame
from austin.events import AustinSample
from austin.format.mojo import MojoStreamReader
from pyrometry.flamegraph import FlameGraph
from pyrometry.stats import hotelling_paired_test

Stack = tuple[str, float]  # (stack frames, metric)


class AustinFlameGraph(FlameGraph):
    def to_list(self, domain: list) -> list:
        return [self(v) for v in domain]

    @classmethod
    def from_list(cls, stacks: t.List[Stack]) -> "AustinFlameGraph":
        return sum((cls({stack: metric}) for stack, metric in stacks), cls())

    @classmethod
    def from_mojo(cls, data: bytes) -> "AustinFlameGraph":
        # Thread samples, plus task time: every task report's time goes to the
        # task's previous position, whose frames it carries, and every sample
        # its thread was running a task at goes to that task's latest frames
        # too. The reader works report times out from the samples, and counts
        # each report once.
        fg = cls()
        latest: t.Dict[int, str] = {}

        def stack(frames: t.Iterable[AustinFrame]) -> str:
            return ";".join(
                _serialize(
                    f.filename, f.function, f.line, f.line_end, f.column, f.column_end
                )
                for f in frames
            )

        for e in MojoStreamReader(BytesIO(data)):
            if not isinstance(e, AustinSample):
                continue

            if e.frames:
                fg += cls({stack(e.frames): e.metrics.time})

            for report in e.task_reports:
                if report.previous and report.elapsed:
                    fg += cls({"TASK;" + stack(report.previous): report.elapsed})
                if report.frames:
                    latest[report.task_id] = "TASK;" + stack(report.frames)
                else:
                    latest.pop(report.task_id, None)

            if e.running_task in latest and e.metrics.time:
                fg += cls({latest[t.cast(int, e.running_task)]: e.metrics.time})

        return fg


def _serialize(filename, function, line, line_end, column, column_end) -> str:
    return ":".join(
        str(_) for _ in (filename, function, line, line_end, column, column_end)
    )


def line_level(fg: AustinFlameGraph) -> AustinFlameGraph:
    # Frames equal up to line_end and columns are equivalent (paper, §2)
    out = AustinFlameGraph()
    for k, v in fg.items():
        key = ";".join(frame.rsplit(":", 3)[0] for frame in k.split(";"))
        out[key] = out(key) + v
    return out


def compare(
    x: t.List[AustinFlameGraph],
    y: t.List[AustinFlameGraph],
    threshold: float,
    margin: float,
    alpha: float,
) -> t.Optional[t.Tuple[float, t.List[t.Tuple[str, float]]]]:
    """Paired Hotelling T² test on the stack shares of the runs x[i] and y[i].

    Returns the p-value and the (stack, share shift) pairs whose simultaneous
    interval excludes 0 and whose shift exceeds the margin. See G. Tornetta,
    "On the Algebraic Properties of Flame Graphs", §3 (arXiv:2301.08941).
    """
    n = len(x)
    xs = [fg / (fg.norm() or 1) for fg in map(line_level, x)]
    ys = [fg / (fg.norm() or 1) for fg in map(line_level, y)]

    c: t.Counter[str] = Counter()
    for fg in chain(xs, ys):
        c.update(fg.supp())
    total = sum(chain(xs, ys), AustinFlameGraph())

    # The largest frequent stacks; the rest are pooled into an "other" stack,
    # which is left out. The intervals widen quickly as p approaches n.
    domain = [k for k, v in c.items() if v >= threshold]
    domain = sorted(domain, key=total, reverse=True)[: max(1, n // 3)]

    # Nothing to compare, e.g. no stack shows up in enough runs.
    if not domain:
        return None

    X = np.array([a.to_list(domain) for a in xs])
    Y = np.array([b.to_list(domain) for b in ys])
    try:
        mean, _, p_value, excludes_zero = hotelling_paired_test(Y, X, p_v=alpha)
    except np.linalg.LinAlgError:  # singular covariance, e.g. constant shares
        return None

    shifts = [
        (k, m) for k, m, e in zip(domain, mean, excludes_zero) if e and abs(m) > margin
    ]

    return float(p_value), sorted(shifts, key=lambda s: -abs(s[1]))
