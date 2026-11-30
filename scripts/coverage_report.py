#!/usr/bin/env python3
"""Line and function coverage for the project's own sources, from GCC's gcov.

Usage (after running the tests in a `coverage` build):

    cmake --preset coverage && cmake --build --preset coverage && ctest --preset coverage
    python3 scripts/coverage_report.py [--build build/coverage] [--min 80] [--markdown out.md]

Needs only GCC's `gcov` (GCC 9+ for --json-format). It runs `gcov --json-format --stdout`
on every .gcda file, merges the results (a header line counts as covered if any
translation unit executed it; a template counts as covered if any instantiation ran),
and reports files under include/, src/, apps/ and examples/. Tests and third-party code are
excluded.

Exit status: 0, or 1 if --min is given and total line coverage is below it.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import pathlib
import subprocess
import sys
from collections import defaultdict

ROOT = pathlib.Path(__file__).resolve().parent.parent
INCLUDED_DIRS = ("include/", "src/", "apps/", "examples/")


def run_gcov(gcov: str, gcda: pathlib.Path) -> list[dict]:
    """Returns the JSON documents gcov prints for one .gcda file."""
    result = subprocess.run(
        [gcov, "--json-format", "--stdout", "--object-directory", str(gcda.parent), str(gcda)],
        cwd=gcda.parent,
        capture_output=True,
        text=True,
        check=False,
    )
    if result.returncode != 0:
        print(f"warning: gcov failed for {gcda}: {result.stderr.strip()[:200]}", file=sys.stderr)
        return []
    docs = []
    for line in result.stdout.splitlines():
        line = line.strip()
        if line.startswith("{"):
            docs.append(json.loads(line))
    return docs


def project_relative(path: str, cwd: str) -> str | None:
    """Maps a gcov file path to a repo-relative path, or None if it isn't ours."""
    p = pathlib.Path(path)
    if not p.is_absolute():
        p = pathlib.Path(cwd) / p
    try:
        rel = p.resolve().relative_to(ROOT).as_posix()
    except ValueError:
        return None
    if rel.startswith("build/") or "/_deps/" in rel:
        return None
    return rel if rel.startswith(INCLUDED_DIRS) else None


def collect(build: pathlib.Path, gcov: str):
    gcdas = sorted(build.rglob("*.gcda"))
    if not gcdas:
        sys.exit(f"no .gcda files under {build}: build the coverage preset and run the tests first")
    lines: dict[str, dict[int, bool]] = defaultdict(dict)  # file -> line -> executed
    funcs: dict[str, dict[int, tuple[str, bool]]] = defaultdict(dict)  # file -> start -> (name, ran)
    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as pool:
        for docs in pool.map(lambda g: run_gcov(gcov, g), gcdas):
            for doc in docs:
                cwd = doc.get("current_working_directory", str(build))
                for f in doc.get("files", []):
                    rel = project_relative(f["file"], cwd)
                    if rel is None:
                        continue
                    for ln in f.get("lines", []):
                        n = ln["line_number"]
                        lines[rel][n] = lines[rel].get(n, False) or ln["count"] > 0
                    for fn in f.get("functions", []):
                        start = fn["start_line"]
                        name = fn.get("demangled_name", fn["name"])
                        _, ran = funcs[rel].get(start, (name, False))
                        funcs[rel][start] = (name, ran or fn["execution_count"] > 0)
    return lines, funcs, len(gcdas)


def pct(hit: int, total: int) -> float:
    return 100.0 * hit / total if total else 100.0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--build", default=str(ROOT / "build/coverage"))
    ap.add_argument("--gcov", default=os.environ.get("GCOV", "gcov"))
    ap.add_argument("--min", type=float, default=None, help="fail if total line coverage is lower")
    ap.add_argument("--markdown", default=None, help="also write the table to this file")
    ap.add_argument("--uncovered", nargs="+", default=None, metavar="TEXT",
                    help="list uncovered lines of files whose path contains any of these texts")
    args = ap.parse_args()

    lines, funcs, ngcda = collect(pathlib.Path(args.build).resolve(), args.gcov)

    rows = []
    for rel in sorted(lines):
        lh = sum(lines[rel].values())
        lt = len(lines[rel])
        fh = sum(ran for _, ran in funcs[rel].values())
        ft = len(funcs[rel])
        rows.append((rel, lh, lt, fh, ft))

    tlh = sum(r[1] for r in rows)
    tlt = sum(r[2] for r in rows)
    tfh = sum(r[3] for r in rows)
    tft = sum(r[4] for r in rows)

    table = ["| File | Lines | % | Functions | % |", "|---|---:|---:|---:|---:|"]
    for rel, lh, lt, fh, ft in rows:
        table.append(f"| {rel} | {lh}/{lt} | {pct(lh, lt):.1f} | {fh}/{ft} | {pct(fh, ft):.1f} |")
    table.append(f"| **Total** | **{tlh}/{tlt}** | **{pct(tlh, tlt):.1f}** | "
                 f"**{tfh}/{tft}** | **{pct(tfh, tft):.1f}** |")

    width = max(len(r[0]) for r in rows) if rows else 10
    print(f"{'file':<{width}}  {'lines':>11} {'%':>6}  {'functions':>9} {'%':>6}")
    for rel, lh, lt, fh, ft in rows:
        print(f"{rel:<{width}}  {lh:>5}/{lt:<5} {pct(lh, lt):6.1f}  {fh:>4}/{ft:<4} {pct(fh, ft):6.1f}")
    print(f"{'TOTAL':<{width}}  {tlh:>5}/{tlt:<5} {pct(tlh, tlt):6.1f}  {tfh:>4}/{tft:<4} {pct(tfh, tft):6.1f}")
    print(f"({len(rows)} files from {ngcda} .gcda files)")

    if args.uncovered:
        for rel in sorted(lines):
            if not any(text in rel for text in args.uncovered):
                continue
            missed = sorted(n for n, hit in lines[rel].items() if not hit)
            names = sorted(name for name, ran in funcs[rel].values() if not ran)
            print(f"\n{rel}: uncovered lines {compress(missed)}")
            for name in names:
                print(f"    never called: {name}")

    if args.markdown:
        pathlib.Path(args.markdown).write_text("\n".join(table) + "\n")

    if args.min is not None and pct(tlh, tlt) < args.min:
        print(f"line coverage {pct(tlh, tlt):.1f}% is below --min {args.min}%", file=sys.stderr)
        return 1
    return 0


def compress(numbers: list[int]) -> str:
    """[1,2,3,7,9,10] -> '1-3, 7, 9-10'"""
    out, start, prev = [], None, None
    for n in numbers + [None]:
        if start is not None and (n is None or n != prev + 1):
            out.append(f"{start}-{prev}" if prev != start else f"{start}")
            start = None
        if n is not None and start is None:
            start = n
        prev = n
    return ", ".join(out) if out else "none"


if __name__ == "__main__":
    sys.exit(main())
