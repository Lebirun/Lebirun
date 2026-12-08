import json
import sys
from pathlib import Path


def main():
    lines_by_file = {}
    kernel = Path("kernel").resolve()

    with open(sys.argv[1], encoding="utf-8") as reports:
        for report in reports:
            for record in json.loads(report)["files"]:
                path = Path(record["file"]).resolve()
                if path.suffix != ".c" or kernel not in path.parents:
                    continue
                lines = lines_by_file.setdefault(path, {})
                for entry in record["lines"]:
                    line = entry["line_number"]
                    lines[line] = lines.get(line, False) or entry["count"] > 0

    covered_files = 0
    covered_lines = 0
    instrumented_lines = 0
    print("Host coverage by kernel C file")
    for path, lines in sorted(lines_by_file.items()):
        covered = sum(lines.values())
        covered_files += covered > 0
        covered_lines += covered
        instrumented_lines += len(lines)
        print(f"  {covered:4}/{len(lines):<4} {path.relative_to(kernel.parent)}")
    print(f"{covered_files}/{sum(1 for _ in kernel.rglob('*.c'))} kernel C files exercised")
    print(f"{covered_lines}/{instrumented_lines} lines exercised in the instrumented files")


if __name__ == "__main__":
    main()
