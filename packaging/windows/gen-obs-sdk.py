#!/usr/bin/env python3
"""Generate an MSVC-compatible OBS SDK (import libs, headers, obsconfig.h, CMake configs)
from an official Windows OBS Studio zip archive and matching OBS source tarball."""

import argparse
import os
import re
import shutil
import subprocess
import tarfile
import tempfile
import zipfile
from pathlib import Path


def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser(description="Generate OBS SDK for Windows cross-compilation")
    p.add_argument("--obs-zip", required=True, help="Path to OBS-Studio-*-Windows-x64.zip")
    p.add_argument("--obs-src-tar", required=True, help="Path to obs-studio-<ver>.tar.gz")
    p.add_argument("--deps-dir", required=True, help="Extracted windows-deps directory")
    p.add_argument("--out-dir", required=True, help="Destination SDK output directory")
    p.add_argument("--major", type=int, required=True)
    p.add_argument("--minor", type=int, required=True)
    p.add_argument("--patch", type=int, required=True)
    p.add_argument("--llvm-readobj", default="llvm-readobj")
    p.add_argument("--llvm-dlltool", default="llvm-dlltool")
    return p.parse_args()


def extract_dll_exports_and_create_lib(
    dll_path: Path,
    lib_out: Path,
    dll_name: str,
    llvm_readobj: str,
    llvm_dlltool: str,
    work_dir: Path,
) -> None:
    proc = subprocess.run(
        [llvm_readobj, "--coff-exports", str(dll_path)],
        check=True,
        capture_output=True,
        text=True,
    )
    exports: list[str] = []
    for line in proc.stdout.splitlines():
        m = re.match(r"^\s*Name:\s*(\S+)\s*$", line)
        if m:
            sym = m.group(1).strip()
            if sym:
                exports.append(sym)
    if not exports:
        raise RuntimeError(f"No exports extracted from {dll_path}")

    def_path = work_dir / f"{lib_out.stem}.def"
    with def_path.open("w", encoding="utf-8", newline="\n") as f:
        f.write(f"LIBRARY {dll_name}\nEXPORTS\n")
        for sym in exports:
            f.write(f"  {sym}\n")

    lib_out.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        [llvm_dlltool, "-m", "i386:x86-64", "-d", str(def_path), "-l", str(lib_out)],
        check=True,
    )
    print(f"[gen-obs-sdk] Generated {lib_out} ({len(exports)} exported symbols)")


def copy_obs_headers(obs_src_tar: Path, include_dir: Path) -> None:
    header_exts = (".h", ".hpp")
    copied = 0
    obs_subdir = include_dir / "obs"
    include_dir.mkdir(parents=True, exist_ok=True)
    obs_subdir.mkdir(parents=True, exist_ok=True)

    with tarfile.open(obs_src_tar, "r:*") as tf:
        members = tf.getmembers()
        if not members:
            raise RuntimeError(f"Empty tarball: {obs_src_tar}")

        for member in members:
            if not member.isfile():
                continue
            parts = Path(member.name).parts
            if len(parts) < 3:
                continue
            # Strip top-level directory (e.g., obs-studio-33.0.3/)
            rel_parts = parts[1:]
            rel_path = Path(*rel_parts)
            if rel_path.suffix.lower() not in header_exts:
                continue

            target_rel: Path | None = None
            extra_obs_rel: Path | None = None

            if rel_parts[0] == "libobs":
                target_rel = Path(*rel_parts[1:])
                extra_obs_rel = target_rel
            elif rel_parts[:2] == ("frontend", "api") and len(rel_parts) == 3:
                if rel_parts[2] in ("obs-frontend-api.h", "obs-frontend-api.hpp"):
                    target_rel = Path(rel_parts[2])
                    extra_obs_rel = target_rel

            if target_rel is None:
                continue

            src_file = tf.extractfile(member)
            if src_file is None:
                continue
            data = src_file.read()

            if target_rel == Path("util/util_uint64.h"):
                text = data.decode("utf-8", errors="replace").replace(
                    "#if defined(_MSC_VER) && defined(_M_X64) && (_MSC_VER >= 1920)",
                    "#if defined(__clang__) && defined(__SIZEOF_INT128__)\n"
                    "\treturn (uint64_t)(((unsigned __int128)num * (unsigned __int128)mul) / (unsigned __int128)div);\n"
                    "#elif defined(_MSC_VER) && defined(_M_X64) && (_MSC_VER >= 1920)",
                )
                data = text.encode("utf-8")

            dst = include_dir / target_rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes(data)

            if extra_obs_rel is not None:
                dst2 = obs_subdir / extra_obs_rel
                dst2.parent.mkdir(parents=True, exist_ok=True)
                dst2.write_bytes(data)
            copied += 1

    print(f"[gen-obs-sdk] Extracted {copied} OBS header files into {include_dir}")


def write_obsconfig_h(include_dir: Path, major: int, minor: int, patch: int) -> None:
    content = (
        "#pragma once\n\n"
        f'#define OBS_VERSION "{major}.{minor}.{patch}"\n'
        f"#define LIBOBS_API_MAJOR_VER {major}\n"
        f"#define LIBOBS_API_MINOR_VER {minor}\n"
        f"#define LIBOBS_API_PATCH_VER {patch}\n"
        '#define OBS_DATA_PATH "../../data"\n'
        '#define OBS_INSTALL_PREFIX ""\n'
        '#define OBS_PLUGIN_DESTINATION "obs-plugins/64bit"\n'
        "#define HAVE_OBSCONFIG_H 1\n"
    )
    (include_dir / "obsconfig.h").write_text(content, encoding="utf-8")


def write_cmake_configs(out_dir: Path, deps_dir: Path, major: int, minor: int, patch: int) -> None:
    libobs_cmake_dir = out_dir / "lib" / "cmake" / "libobs"
    frontend_cmake_dir = out_dir / "lib" / "cmake" / "obs-frontend-api"
    libobs_cmake_dir.mkdir(parents=True, exist_ok=True)
    frontend_cmake_dir.mkdir(parents=True, exist_ok=True)

    deps_inc = deps_dir.resolve().as_posix() + "/include"
    version_str = f"{major}.{minor}.{patch}"

    libobs_config = f'''get_filename_component(_obs_sdk_root "${{CMAKE_CURRENT_LIST_DIR}}/../../.." ABSOLUTE)
if(NOT TARGET OBS::libobs)
    add_library(OBS::libobs UNKNOWN IMPORTED)
    set_target_properties(OBS::libobs PROPERTIES
        IMPORTED_LOCATION "${{_obs_sdk_root}}/lib/obs.lib"
        INTERFACE_INCLUDE_DIRECTORIES "${{_obs_sdk_root}}/include;${{_obs_sdk_root}}/include/obs;{deps_inc}"
        INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${{_obs_sdk_root}}/include;${{_obs_sdk_root}}/include/obs;{deps_inc}"
        INTERFACE_COMPILE_DEFINITIONS "HAVE_OBSCONFIG_H"
    )
endif()
if(EXISTS "${{_obs_sdk_root}}/lib/w32-pthreads.lib")
    set_property(TARGET OBS::libobs APPEND PROPERTY
        INTERFACE_LINK_LIBRARIES "${{_obs_sdk_root}}/lib/w32-pthreads.lib"
    )
endif()
'''
    (libobs_cmake_dir / "libobsConfig.cmake").write_text(libobs_config, encoding="utf-8")
    (libobs_cmake_dir / "libobsConfigVersion.cmake").write_text(
        f'set(PACKAGE_VERSION "{version_str}")\nset(PACKAGE_VERSION_COMPATIBLE TRUE)\nset(PACKAGE_VERSION_EXACT TRUE)\n',
        encoding="utf-8",
    )

    frontend_config = '''get_filename_component(_obs_sdk_root "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
if(NOT TARGET OBS::libobs)
    find_package(libobs REQUIRED)
endif()
if(NOT TARGET OBS::obs-frontend-api)
    add_library(OBS::obs-frontend-api UNKNOWN IMPORTED)
    set_target_properties(OBS::obs-frontend-api PROPERTIES
        IMPORTED_LOCATION "${_obs_sdk_root}/lib/obs-frontend-api.lib"
        INTERFACE_INCLUDE_DIRECTORIES "${_obs_sdk_root}/include"
        INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_obs_sdk_root}/include"
        INTERFACE_LINK_LIBRARIES "OBS::libobs"
    )
endif()
'''
    (frontend_cmake_dir / "obs-frontend-apiConfig.cmake").write_text(frontend_config, encoding="utf-8")
    (frontend_cmake_dir / "obs-frontend-apiConfigVersion.cmake").write_text(
        f'set(PACKAGE_VERSION "{version_str}")\nset(PACKAGE_VERSION_COMPATIBLE TRUE)\nset(PACKAGE_VERSION_EXACT TRUE)\n',
        encoding="utf-8",
    )


def configure_wine_qt_host_tools(deps_dir: Path, out_dir: Path) -> None:
    host_bin = out_dir / "host-tools"
    host_bin.mkdir(parents=True, exist_ok=True)

    tool_map: dict[str, Path] = {}
    for tool_name in ("moc", "uic", "rcc", "syncqt"):
        exe = deps_dir / "bin" / f"{tool_name}.exe"
        if not exe.exists():
            continue
        wrapper = host_bin / tool_name
        wrapper.write_text(
            f'#!/usr/bin/env bash\nexec python3 /usr/local/bin/qt-wine-tool "{exe}" "$@"\n',
            encoding="utf-8",
        )
        wrapper.chmod(0o755)
        tool_map[f"${{_IMPORT_PREFIX}}/bin/{tool_name}.exe"] = wrapper
        tool_map[f"{deps_dir.resolve().as_posix()}/bin/{tool_name}.exe"] = wrapper

    if not tool_map:
        return

    cmake_root = deps_dir / "lib" / "cmake"
    patched = 0
    for cmake_file in cmake_root.glob("Qt6*Tools/Qt6*ToolsTargets*.cmake"):
        text = cmake_file.read_text(encoding="utf-8", errors="replace")
        orig = text
        for old_path, new_wrapper in tool_map.items():
            text = text.replace(old_path, new_wrapper.as_posix())
        if text != orig:
            cmake_file.write_text(text, encoding="utf-8")
            patched += 1

    print(f"[gen-obs-sdk] Configured Wine Qt6 host tool wrappers in {host_bin} ({patched} CMake files updated)")


def main() -> None:
    args = parse_args()
    obs_zip = Path(args.obs_zip)
    obs_src_tar = Path(args.obs_src_tar)
    deps_dir = Path(args.deps_dir)
    out_dir = Path(args.out_dir)

    out_dir.mkdir(parents=True, exist_ok=True)
    lib_dir = out_dir / "lib"
    inc_dir = out_dir / "include"

    with tempfile.TemporaryDirectory() as tmp:
        work_dir = Path(tmp)
        with zipfile.ZipFile(obs_zip, "r") as zf:
            for member_name, lib_name, dll_name in [
                ("bin/64bit/obs.dll", "obs.lib", "obs.dll"),
                ("bin/64bit/obs-frontend-api.dll", "obs-frontend-api.lib", "obs-frontend-api.dll"),
            ]:
                extracted = Path(zf.extract(member_name, work_dir))
                extract_dll_exports_and_create_lib(
                    extracted,
                    lib_dir / lib_name,
                    dll_name,
                    args.llvm_readobj,
                    args.llvm_dlltool,
                    work_dir,
                )

        # Copy optional w32-pthreads.lib if shipped inside deps
        pthreads_candidates = [
            deps_dir / "lib" / "w32-pthreads.lib",
            deps_dir / "lib" / "pthreadVC3.lib",
        ]
        for cand in pthreads_candidates:
            if cand.exists():
                lib_dir.mkdir(parents=True, exist_ok=True)
                shutil.copy2(cand, lib_dir / cand.name)

    copy_obs_headers(obs_src_tar, inc_dir)
    write_obsconfig_h(inc_dir, args.major, args.minor, args.patch)
    write_cmake_configs(out_dir, deps_dir, args.major, args.minor, args.patch)
    configure_wine_qt_host_tools(deps_dir, out_dir)
    print(f"[gen-obs-sdk] OBS {args.major}.{args.minor}.{args.patch} SDK ready at {out_dir}")


if __name__ == "__main__":
    main()
