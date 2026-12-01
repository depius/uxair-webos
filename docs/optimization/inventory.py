"""Inventory the requested Git revision. Optional audit tool: lizard 1.17.31."""
import argparse
import collections
import pathlib
import subprocess

import lizard


def git(*args):
    return subprocess.check_output(["git", *args])


def collect(revision):
    rows = []
    functions = []
    includes = collections.Counter()
    for entry in git("ls-tree", "-rlz", revision).split(b"\0"):
        if not entry:
            continue
        meta, name = entry.split(b"\t", 1)
        fields = meta.split()
        path = name.decode()
        suffix = pathlib.PurePosixPath(path).suffix
        data = git("cat-file", "blob", fields[2].decode())
        try:
            source = data.decode("utf8")
        except UnicodeDecodeError:
            source = None
        lines = len(source.splitlines()) if source is not None else None
        area = path.partition("/")[0] if "/" in path else "root"
        nloc = None
        if area == "src" and suffix in {".c", ".cpp", ".h"}:
            result = lizard.analyze_file.analyze_source_code(path, source)
            nloc = result.nloc
            for f in result.function_list:
                functions.append((f.nloc, f.cyclomatic_complexity, path, f.start_line, f.name))
            for line in source.splitlines():
                if line.startswith('#include "'):
                    includes[line.split('"')[1]] += 1
        rows.append((path, len(data), lines, nloc))
    return rows, functions, includes


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("revision")
    parser.add_argument("output", type=pathlib.Path)
    args = parser.parse_args()
    rows, functions, includes = collect(args.revision)
    with args.output.open("w", encoding="utf8", newline="") as out:
        print("path\tblob_bytes\tphysical_lines\tmaintained_cpp_nloc", file=out)
        for row in rows:
            print(*(v if v is not None else "-" for v in row), sep="\t", file=out)
    maintained = [r for r in rows if r[3] is not None]
    print("files, bytes:", len(rows), sum(r[1] for r in rows))
    print("maintained files, lines, NLOC:", len(maintained), sum(r[2] for r in maintained), sum(r[3] for r in maintained))
    print("largest sources:", sorted(maintained, key=lambda r: -r[2])[:6])
    print("largest functions:", sorted(functions, reverse=True)[:6])
    print("highest estimated complexity:", sorted(functions, key=lambda f: -f[1])[:6])
    print("most included local headers:", includes.most_common(8))
