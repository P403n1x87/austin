# Run as python3 scripts/validation.py from the repository root directory.
# Ensure dependencies from requirements-val.txt are installed.
#
# The `--merge` mode uses only the standard library, so it can run in a
# reporting job without the heavy validation dependencies installed.

import codecs
import os
import re
import sys
import typing as t
from argparse import ArgumentParser
from dataclasses import dataclass
from pathlib import Path

# Make the repo root importable so `test.utils` resolves when the script is
# invoked as `python scripts/validation.py` from the repo root.
sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

for _stream in (sys.stdout, sys.stderr):
    if hasattr(_stream, "reconfigure"):
        _stream.reconfigure(encoding="utf-8")


def tee(data: bytes, output: str) -> bytes:
    Path(output.replace(" ", "_").replace(".", "_").lower()).with_suffix(
        ".mojo"
    ).write_bytes(data)
    return data


@dataclass
class Scenario:
    title: str
    variant: str
    args: tuple[str, ...]

    def run(self, austin, i: int):
        from stats import AustinFlameGraph

        try:
            data = austin(*self.args, convert=False).stdout
            if data:
                return AustinFlameGraph.from_mojo(
                    tee(data, f"{self.title}-{austin.version}-{i}")
                )
        except Exception as e:
            print(
                f"WARNING: run {i} of scenario {self.title!r} with {austin} "
                f"failed: {e}",
                file=sys.stderr,
            )
        return None


_NOT_APPLICABLE = object()


def validate(scenario: Scenario, runs: int, margin: float, alpha: float) -> t.Any:
    import common
    from stats import compare

    builds = (
        common.get_base(variant_name=scenario.variant),
        common.get_dev(variant_name=scenario.variant),
    )

    # Run the builds in ABBA order, so that drift on the runner cancels out
    # when the i-th runs are compared in pairs.
    base_results: t.Dict[int, t.Any] = {}
    dev_results: t.Dict[int, t.Any] = {}
    for i in range(runs):
        for b in (0, 1) if i % 2 == 0 else (1, 0):
            fg = scenario.run(builds[b], i)
            if fg is not None:
                (base_results, dev_results)[b][i] = fg

    if not base_results:
        # We might be testing a new feature that is not available from the base
        # version. We still collect dev data above so that the .mojo profiles
        # are available as artifacts for manual validation.
        return _NOT_APPLICABLE

    pairs = sorted(set(base_results) & set(dev_results))
    if len(pairs) < 2:
        return 0.0, [("no paired runs", float("nan"))]

    # Keep the stacks that show up in at least half of the runs
    result = compare(
        [base_results[i] for i in pairs],
        [dev_results[i] for i in pairs],
        threshold=len(pairs),
        margin=margin,
        alpha=alpha,
    )
    return _NOT_APPLICABLE if result is None else result


def _shift(shifts: t.List[t.Tuple[str, float]]) -> str:
    # The largest shift, with the innermost frames that tell callers apart
    stack, delta = shifts[0]
    frames = [re.split(r"[/\\]", f)[-1] for f in stack.split(";")[-3:]]
    return f"{delta * 100:+.2f} pp at `{';'.join(frames)}`"


def generate_markdown_report(
    python_version: str,
    failures: t.List[t.Tuple[Scenario, t.Any]],
    skipped: t.List[Scenario],
    path: Path,
) -> None:
    output = f"### Python {python_version}\n\n"

    if not failures:
        output += "✨ All scenarios validated successfully! ✨"
    else:
        output += "🔴 The following scenarios did not pass data validation:\n\n"
        output += "| Scenario | p-value | Largest share shift |\n"
        output += "|----------|---------|---------------------|\n"
        for scenario, (p, shifts) in failures:
            output += f"| {scenario.title} | {p:.2g} | {_shift(shifts)} |\n"

    if skipped:
        output += (
            "\n\n⚪ The following scenarios were skipped"
            " (no data to compare; PR profiles collected for manual validation):\n\n"
        )
        for scenario in skipped:
            output += f"- {scenario.title}\n"

    path.write_text(output, encoding="utf-8")


# ---------------------------------------------------------------------------
# Merge mode — stdlib only
# ---------------------------------------------------------------------------

_RESULT_FILENAME_RE = re.compile(
    r"^results-(?P<platform>[^-]+)-(?P<arch>[^-]+)-(?P<python>[^-]+)$"
)


def _parse_result_filename(path: Path) -> t.Tuple[str, str, str]:
    m = _RESULT_FILENAME_RE.match(path.stem)
    if m is None:
        raise ValueError(
            f"unexpected result filename {path.name!r}; expected "
            f"results-{{platform}}-{{arch}}-{{python_version}}.txt"
        )
    return m["platform"], m["arch"], m["python"]


def _version_key(v: str) -> t.Tuple[int, ...]:
    return tuple(int(p) for p in re.findall(r"\d+", v))


def merge_reports(files: t.Iterable[Path], output: Path) -> None:
    """Combine per-job validation reports into a single markdown report
    grouped by platform + architecture.

    Each input file is expected to be named
    ``results-{platform}-{arch}-{python_version}.txt`` and to contain a
    ``### Python X.Y`` heading at the top (as emitted by
    :func:`generate_markdown_report`).
    """
    groups: t.Dict[t.Tuple[str, str], t.List[t.Tuple[str, Path]]] = {}
    for f in files:
        platform, arch, python_version = _parse_result_filename(f)
        groups.setdefault((platform, arch), []).append((python_version, f))

    parts: t.List[str] = ["## Austin Data Validation\n"]
    for platform, arch in sorted(groups):
        entries = sorted(groups[(platform, arch)], key=lambda e: _version_key(e[0]))
        parts.append(f"\n### {platform.capitalize()} ({arch})\n")
        for _, path in entries:
            # Demote the per-Python-version headings emitted by
            # generate_markdown_report so they nest under the platform/arch
            # section.
            content = re.sub(r"(?m)^### ", "#### ", path.read_text(encoding="utf-8"))
            parts.append("\n" + content.rstrip() + "\n")

    output.write_text("".join(parts), encoding="utf-8")


# ---------------------------------------------------------------------------
# Run mode
# ---------------------------------------------------------------------------


def _build_scenarios(python_version: str) -> t.List[Scenario]:
    from test.utils import python, target

    py = python(python_version)

    return [
        Scenario(
            "Wall time",
            "austin",
            ("-i", "500", *py, target("target34.py")),
        ),
        Scenario(
            "CPU time",
            "austin",
            ("-ci", "500", *py, target("target34.py")),
        ),
        Scenario(
            "Wall time [multiprocessing]",
            "austin",
            ("-Ci", "500", *py, target("target_mp.py")),
        ),
        Scenario(
            "CPU time [multiprocessing]",
            "austin",
            ("-Cci", "500", *py, target("target_mp.py")),
        ),
        Scenario(
            "Native wall time",
            "austin",
            ("-ni", "1ms", *py, target("target34.py")),
        ),
        Scenario(
            "Native CPU time",
            "austin",
            ("-nci", "1ms", *py, target("target34.py")),
        ),
        Scenario(
            "Wall time [asyncio]",
            "austin",
            ("-i", "500", *py, target("target_asyncio.py")),
        ),
        Scenario(
            "CPU time [asyncio]",
            "austin",
            ("-ci", "500", *py, target("target_asyncio_cpu.py")),
        ),
        Scenario(
            "Wall time [asyncio multiloop]",
            "austin",
            ("-i", "500", *py, target("target_asyncio_multiloop.py")),
        ),
        Scenario(
            "CPU time [asyncio multiloop]",
            "austin",
            ("-ci", "500", *py, target("target_asyncio_multiloop.py")),
        ),
    ]


def main(opts) -> None:
    python_version = os.getenv("AUSTIN_TESTS_PYTHON_VERSIONS")
    if python_version is None:
        major, minor = sys.version_info[:2]
        python_version = f"{major}.{minor}"

    scenarios = _build_scenarios(python_version)

    print("# Austin Data Validation\n")

    failures: t.List[t.Tuple[Scenario, t.Any]] = []
    skipped: t.List[Scenario] = []
    scenarios = [s for s in scenarios if opts.k is None or opts.k.search(s.title)]

    # One discarded run of each build, so that the first pair has warm caches
    if scenarios:
        import common

        for get in (common.get_base, common.get_dev):
            try:
                get(variant_name=scenarios[0].variant)(
                    *scenarios[0].args, convert=False
                )
            except Exception:
                pass

    for scenario in scenarios:
        print(f"Validating {scenario.title} ...", flush=True, file=sys.stderr, end=" ")

        result = validate(scenario, opts.n, opts.margin / 100, opts.p_value)
        if result is _NOT_APPLICABLE:
            skipped.append(scenario)
            print(
                "⚪ (not applicable — no data to compare; PR profiles collected)",
                file=sys.stderr,
            )
            continue

        # Fail if the T² test is significant and some stack shifts by more
        # than the margin, with an interval that excludes 0
        result_icon = "✅"
        if result[0] < opts.p_value and result[1]:
            failures.append((scenario, result))
            result_icon = "❌"

        print(result_icon, file=sys.stderr)

    if opts.report:
        generate_markdown_report(python_version, failures, skipped, opts.report)

    if failures:
        print("💥 The following scenarios failed to validate:\n")

        for scenario, (p, shifts) in failures:
            print(f"- {scenario.title} [p={p:.2g}, {_shift(shifts)}]")

        exit(1)

    print(f"✨ 🍰 ✨ All {len(scenarios)} scenarios validated successfully!")


if __name__ == "__main__":
    argp = ArgumentParser()

    argp.add_argument(
        "--merge",
        nargs="+",
        type=Path,
        metavar="FILE",
        default=None,
        help="Merge per-job validation reports (produced with --report) into a "
        "single markdown report grouped by platform + architecture. Expects "
        "input files named results-{platform}-{arch}-{python_version}.txt.",
    )

    argp.add_argument(
        "--output",
        type=Path,
        default=None,
        help="Output path for --merge mode.",
    )

    argp.add_argument(
        "-k",
        type=re.compile,
        help="Run data validation scenarios that match the given regular expression",
    )

    argp.add_argument(
        "-n",
        type=int,
        default=30,
        help="Number of profiles to collect",
    )

    argp.add_argument(
        "-i",
        "--ignore-errors",
        action="store_true",
        help="Ignore encoding errors",
    )

    argp.add_argument(
        "-p",
        "--p-value",
        type=float,
        default=0.001,
        help="p-value threshold",
    )

    argp.add_argument(
        "-m",
        "--margin",
        type=float,
        default=0.5,
        help="Smallest shift in a stack's share of the total time, in percentage "
        "points, that counts as a difference",
    )

    argp.add_argument(
        "-r",
        "--report",
        type=Path,
        help="Path to store the validation report",
    )

    opts = argp.parse_args()

    if opts.merge is not None:
        if opts.output is None:
            argp.error("--merge requires --output")
        merge_reports(opts.merge, opts.output)
        sys.exit(0)

    if opts.ignore_errors:
        codecs.register_error("strict", codecs.ignore_errors)

    main(opts)
