#!/usr/bin/env python3
"""Static QA auditor for InputSwitcher.

Checks:
  1. i18n 1:1 key parity, zero duplicates, placeholder parity, and source key coverage.
  2. QSS / QStringLiteral chained .arg(...) placeholder integrity across src/ui/*.cpp.
  3. Architectural guardrails: no forbidden legacy brand names, no Qt::UniqueConnection lambdas.
  4. Optional (--check-elf): no RPATH/RUNPATH and no hard GPU library deps in .so binaries.
"""

from __future__ import annotations

import argparse
import pathlib
import re
import subprocess
import sys
from typing import Dict, List, Set, Tuple

REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
LOCALE_EN = REPO_ROOT / "data/locale/en-US.ini"
LOCALE_PT = REPO_ROOT / "data/locale/pt-BR.ini"


def parse_ini(path: pathlib.Path) -> Tuple[Dict[str, str], List[Tuple[int, str]]]:
    entries: Dict[str, str] = {}
    dups: List[Tuple[int, str]] = []
    for line_no, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        s = raw.strip()
        if not s or s.startswith("#"):
            continue
        if "=" not in s:
            continue
        key, val = s.split("=", 1)
        key = key.strip()
        if key in entries:
            dups.append((line_no, key))
        entries[key] = val.strip()
    return entries, dups


def extract_placeholders(text: str) -> Set[int]:
    return {int(m) for m in re.findall(r"%([1-9][0-9]*)", text)}


def split_top_level_args(expr: str) -> List[str]:
    args: List[str] = []
    cur: List[str] = []
    depth = 0
    in_str = False
    escape = False
    for ch in expr:
        if in_str:
            cur.append(ch)
            if escape:
                escape = False
            elif ch == "\\":
                escape = True
            elif ch == '"':
                in_str = False
            continue
        if ch == '"':
            in_str = True
            cur.append(ch)
        elif ch in "([{":
            depth += 1
            cur.append(ch)
        elif ch in ")]}":
            depth = max(0, depth - 1)
            cur.append(ch)
        elif ch == "," and depth == 0:
            item = "".join(cur).strip()
            if item:
                args.append(item)
            cur = []
        else:
            cur.append(ch)
    tail = "".join(cur).strip()
    if tail:
        args.append(tail)
    return args


def extract_balanced_paren(src: str, open_idx: int) -> Tuple[str, int]:
    depth = 0
    in_str = False
    escape = False
    for i in range(open_idx, len(src)):
        ch = src[i]
        if in_str:
            if escape:
                escape = False
            elif ch == "\\":
                escape = True
            elif ch == '"':
                in_str = False
            continue
        if ch == '"':
            in_str = True
        elif ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
            if depth == 0:
                return src[open_idx + 1 : i], i
    return "", -1


def audit_i18n() -> List[str]:
    errors: List[str] = []
    en, en_dups = parse_ini(LOCALE_EN)
    pt, pt_dups = parse_ini(LOCALE_PT)

    for ln, k in en_dups:
        errors.append(f"en-US.ini duplicate key '{k}' at line {ln}")
    for ln, k in pt_dups:
        errors.append(f"pt-BR.ini duplicate key '{k}' at line {ln}")

    only_en = sorted(set(en) - set(pt))
    only_pt = sorted(set(pt) - set(en))
    if only_en:
        errors.append(f"Keys only in en-US.ini ({len(only_en)}): {only_en[:10]}")
    if only_pt:
        errors.append(f"Keys only in pt-BR.ini ({len(only_pt)}): {only_pt[:10]}")

    for k in sorted(set(en) & set(pt)):
        pe = extract_placeholders(en[k])
        pp = extract_placeholders(pt[k])
        if pe != pp:
            errors.append(f"Placeholder mismatch for '{k}': en={sorted(pe)} vs pt={sorted(pp)}")

    used_keys: Set[str] = set()
    key_patterns = [
        re.compile(r'i18n::(?:tr|trFmt|cstr)\(\s*"([^"]+)"'),
        re.compile(r'i18n::(?:trPlural|trPluralFmt)\([^,]+,\s*"([^"]+)"\s*,\s*"([^"]+)"'),
    ]
    for p in (REPO_ROOT / "src").rglob("*"):
        if not p.is_file() or p.suffix not in (".cpp", ".hpp", ".h"):
            continue
        txt = p.read_text(encoding="utf-8", errors="ignore")
        for m in key_patterns[0].finditer(txt):
            used_keys.add(m.group(1))
        for m in key_patterns[1].finditer(txt):
            used_keys.add(m.group(1))
            used_keys.add(m.group(2))

    missing_en = sorted(k for k in used_keys if k not in en)
    missing_pt = sorted(k for k in used_keys if k not in pt)
    if missing_en:
        errors.append(f"Source i18n keys missing in en-US.ini ({len(missing_en)}): {missing_en[:15]}")
    if missing_pt:
        errors.append(f"Source i18n keys missing in pt-BR.ini ({len(missing_pt)}): {missing_pt[:15]}")

    print(
        f"[i18n] en-US={len(en)} pt-BR={len(pt)} used={len(used_keys)} "
        f"errors={len(errors)}"
    )
    return errors


def audit_qss_arg_chains() -> List[str]:
    errors: List[str] = []
    checked = 0
    for p in sorted((REPO_ROOT / "src/ui").rglob("*.cpp")):
        txt = p.read_text(encoding="utf-8", errors="ignore")
        pos = 0
        while True:
            idx = txt.find("QStringLiteral(", pos)
            if idx == -1:
                break
            open_idx = idx + len("QStringLiteral")
            lit_body, close_idx = extract_balanced_paren(txt, open_idx)
            if close_idx == -1:
                pos = idx + 15
                continue
            pos = close_idx + 1

            # Check only stylesheet-like literals (contain CSS braces and colons)
            if "{" not in lit_body or "}" not in lit_body or ":" not in lit_body:
                continue

            phs = sorted(extract_placeholders(lit_body))
            if not phs:
                continue

            arg_counts: List[int] = []
            cursor = close_idx + 1
            while True:
                ws_m = re.match(r"\s*\.arg\(", txt[cursor:])
                if not ws_m:
                    break
                arg_open = cursor + ws_m.end() - 1
                arg_body, arg_close = extract_balanced_paren(txt, arg_open)
                if arg_close == -1:
                    break
                args = split_top_level_args(arg_body)
                arg_counts.append(len(args))
                cursor = arg_close + 1

            if not arg_counts:
                continue

            checked += 1
            line_no = txt.count("\n", 0, idx) + 1
            total_args = sum(arg_counts)
            # Qt 6 supports variadic QString::arg(Args&&...) >9 args; enforce exact contiguous %1..%N.
            expected = list(range(1, total_args + 1))
            if phs != expected:
                errors.append(
                    f"{p.relative_to(REPO_ROOT)}:{line_no} QSS placeholders {phs} != expected {expected}"
                )

    print(f"[qss ] checked={checked} errors={len(errors)}")
    return errors


def audit_guardrails() -> List[str]:
    errors: List[str] = []
    _legacy_tokens = ("".join(("v", "Mix")), "".join(("OBS", "Mix")))
    brand_re = re.compile(r"\b(?:" + "|".join(_legacy_tokens) + r")\b", re.IGNORECASE)
    brand_hits = 0
    unique_hits = 0
    for root_name in ("src", "data"):
        root = REPO_ROOT / root_name
        if not root.exists():
            continue
        for p in sorted(root.rglob("*")):
            if not p.is_file() or p.suffix not in (".cpp", ".hpp", ".h", ".c", ".ini"):
                continue
            txt = p.read_text(encoding="utf-8", errors="ignore")
            for ln, line in enumerate(txt.splitlines(), 1):
                if brand_re.search(line):
                    brand_hits += 1
                    errors.append(
                        f"Forbidden legacy brand in {p.relative_to(REPO_ROOT)}:{ln}: {line.strip()[:80]}"
                    )
                if p.suffix in (".cpp", ".hpp") and "UniqueConnection" in line and "[" in line:
                    unique_hits += 1
                    errors.append(
                        f"Qt::UniqueConnection with lambda suspect in {p.relative_to(REPO_ROOT)}:{ln}"
                    )

    print(f"[rule] brand_hits={brand_hits} unique_lambda_hits={unique_hits}")
    return errors


def audit_elf() -> List[str]:
    errors: List[str] = []
    candidates = [
        REPO_ROOT / "build-obs33/obs-inputswitcher.so",
        REPO_ROOT / "build-obs32/obs-inputswitcher.so",
        pathlib.Path.home()
        / ".var/app/com.obsproject.Studio/config/obs-studio/plugins/obs-inputswitcher/bin/64bit/obs-inputswitcher.so",
        pathlib.Path.home()
        / ".local/share/flatpak/runtime/com.obsproject.Studio.Plugin.InputSwitcher/x86_64/stable/active/files/lib/obs-modules/plugins/obs-inputswitcher.so",
    ]
    checked = 0
    for so in candidates:
        if not so.is_file():
            continue
        checked += 1
        out = subprocess.check_output(["readelf", "-d", str(so)], text=True, errors="ignore")
        # Build-tree binaries may have RPATH; enforce strict zero RPATH/RUNPATH on installed binaries.
        is_installed = not str(so).startswith(str(REPO_ROOT / "build-"))
        for line in out.splitlines():
            if is_installed and re.search(r"\b(RPATH|RUNPATH)\b", line):
                errors.append(f"Forbidden RPATH/RUNPATH in {so}: {line.strip()}")
            if "NEEDED" in line and re.search(r"nvidia-ml|pdh\.dll", line, re.IGNORECASE):
                errors.append(f"Unexpected hard GPU library dependency in {so}: {line.strip()}")

    print(f"[elf ] checked={checked} errors={len(errors)}")
    return errors


def main() -> int:
    parser = argparse.ArgumentParser(description="Static QA auditor for InputSwitcher")
    parser.add_argument("--check-elf", action="store_true", help="Inspect built/installed .so ELF headers")
    args = parser.parse_args()

    all_errors: List[str] = []
    all_errors.extend(audit_i18n())
    all_errors.extend(audit_qss_arg_chains())
    all_errors.extend(audit_guardrails())
    if args.check_elf:
        all_errors.extend(audit_elf())

    if all_errors:
        print("\nFAIL — Issues found:")
        for e in all_errors:
            print(f"  - {e}")
        return 1

    print("\nPASS — All static QA checks passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
