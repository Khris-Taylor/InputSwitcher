#!/usr/bin/env python3
"""Run a Windows Qt6 host tool (moc.exe / uic.exe / rcc.exe) cleanly under Wine
from CMake AUTOMOC / AUTOUIC / AUTORCC, converting Linux paths & @response files."""

import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path


def to_wine_path(val: str) -> str:
    if val.startswith("/") and Path(val.split("\0")[0]).anchor == "/":
        return "Z:" + val
    return val


def rewrite_arg(arg: str, temp_files: list[str]) -> str:
    if arg.startswith("@"):
        orig_path = Path(arg[1:])
        if orig_path.exists():
            lines = orig_path.read_text(encoding="utf-8", errors="replace").splitlines()
            new_lines: list[str] = []
            for line in lines:
                s = line.strip()
                if s.startswith("-I") and len(s) > 2 and s[2] == "/":
                    new_lines.append("-I" + to_wine_path(s[2:]))
                elif s.startswith("-o") and len(s) > 2 and s[2] == "/":
                    new_lines.append("-o" + to_wine_path(s[2:]))
                elif s.startswith("--output-dep-file-name="):
                    _, rest = s.split("=", 1)
                    new_lines.append("--output-dep-file-name=" + to_wine_path(rest))
                elif s.startswith("/"):
                    new_lines.append(to_wine_path(s))
                else:
                    new_lines.append(s)
            fd, tmp_name = tempfile.mkstemp(prefix="qt_rsp_", suffix=".rsp")
            with os.fdopen(fd, "w", encoding="utf-8", newline="\n") as f:
                f.write("\n".join(new_lines) + "\n")
            temp_files.append(tmp_name)
            return "@" + to_wine_path(tmp_name)
        return arg

    # Handle attached prefixes like -I/opt/... or -o/work/...
    m = re.match(r"^(--?[A-Za-z0-9_-]+=|-[IoFb])(/.*)$", arg)
    if m:
        return m.group(1) + to_wine_path(m.group(2))
    if arg.startswith("/"):
        return to_wine_path(arg)
    return arg


def main() -> int:
    if len(sys.argv) < 2:
        sys.stderr.write("Usage: qt-wine-tool <path/to/tool.exe> [args...]\n")
        return 2

    exe_path = Path(sys.argv[1])
    raw_args = sys.argv[2:]
    temp_files: list[str] = []

    try:
        wine_args = [rewrite_arg(a, temp_files) for a in raw_args]
        env = os.environ.copy()
        env.setdefault("WINEDEBUG", "-all")
        runtime_dir = "/tmp/wine-runtime"
        os.makedirs(runtime_dir, exist_ok=True)
        os.chmod(runtime_dir, 0o700)
        env["XDG_RUNTIME_DIR"] = runtime_dir
        bin_win = to_wine_path(str(exe_path.parent)).replace("/", "\\")
        env["WINEPATH"] = bin_win

        proc = subprocess.run(["wine", str(exe_path), *wine_args], env=env)
        return proc.returncode
    finally:
        for t in temp_files:
            try:
                os.unlink(t)
            except OSError:
                pass


if __name__ == "__main__":
    raise SystemExit(main())
