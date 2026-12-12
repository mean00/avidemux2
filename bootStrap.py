#!/usr/bin/env python3
"""Bootstrapper to build Avidemux components and optional packages using CMake Presets."""

from __future__ import annotations

import argparse
import os
import platform
import re
import shutil
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

RED = "\033[31m"
GREEN = "\033[32m"
RESET = "\033[0m"

DEFAULT_INSTALL_PREFIX = "/usr"
PACKAGES_DIR = "pkgs"
TAIL_LINES = 30

BOOTSTRAP_PRESETS: dict[str, dict[str, bool]] = {
    "release": {"debug": False, "with_ninja": False, "enable_asan": False},
    "debug": {"debug": True, "with_ninja": False, "enable_asan": False},
    "release-ninja": {"debug": False, "with_ninja": True, "enable_asan": False},
    "debug-ninja": {"debug": True, "with_ninja": True, "enable_asan": False},
    "asan": {"debug": False, "with_ninja": False, "enable_asan": True},
    "asan-ninja": {"debug": False, "with_ninja": True, "enable_asan": True},
    "debug-asan": {"debug": True, "with_ninja": False, "enable_asan": True},
    "debug-asan-ninja": {"debug": True, "with_ninja": True, "enable_asan": True},
}


@dataclass(frozen=True)
class Component:
    base: str
    source_rel: str
    preset: str
    extra_defs: tuple[str, ...] = ()


def fail(message: str, log_file: Path | None = None) -> None:
    if log_file and log_file.is_file():
        lines = log_file.read_text(errors="replace").splitlines()
        tail = lines[-TAIL_LINES:]
        if tail:
            print(f"{RED}--- Last {len(tail)} lines of {log_file} ---{RESET}", file=sys.stderr)
            print("\n".join(tail), file=sys.stderr)
    print(f"{RED}** Failed at {message} **{RESET}", file=sys.stderr)
    sys.exit(1)


def validate_prefix(value: str) -> str:
    if not value:
        raise argparse.ArgumentTypeError("Empty path provided for --prefix.")
    if not os.path.isabs(value):
        raise argparse.ArgumentTypeError(f"Expected an absolute path for --prefix={value}.")
    return value.rstrip("/") or "/"


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        prog="bootStrap.bash",
        description="Bootstrap Avidemux build using CMake Presets.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=(
            "Presets apply across all enabled layers in one go:\n"
            "  " + ", ".join(BOOTSTRAP_PRESETS) + "\n\n"
            "The end result will be in the install folder. "
            "You can then copy it to / or whatever."
        ),
    )
    parser.add_argument(
        "--prefix",
        type=validate_prefix,
        default=DEFAULT_INSTALL_PREFIX,
        metavar="DIR",
        help=f"Install to directory DIR (default: {DEFAULT_INSTALL_PREFIX})",
    )

    pkg_group = parser.add_mutually_exclusive_group()
    pkg_group.add_argument("--rpm", action="store_const", const="rpm", dest="packager", help="Create rpm packages")
    pkg_group.add_argument("--deb", action="store_const", const="deb", dest="packager", help="Create deb packages")
    pkg_group.add_argument("--tgz", action="store_const", const="tgz", dest="packager", help="Create tgz packages")

    parser.add_argument("--debug", action="store_true", help="Switch debugging on")
    parser.add_argument("--rebuild", action="store_true", help="Preserve existing build directories")
    parser.add_argument("--with-ninja", action="store_true", help="Build with ninja (default is make)")
    parser.add_argument("--enable-asan", action="store_true", help="Enable Clang/LLVM address sanitizer")
    parser.add_argument("--with-clang", action="store_true", help="Use clang/clang++ as compiler")

    parser.add_argument("--with-core", dest="core", action="store_true", default=True, help="Build core (default)")
    parser.add_argument("--without-core", dest="core", action="store_false", help="Don't build core")
    parser.add_argument("--with-cli", dest="cli", action="store_true", default=True, help="Build cli (default)")
    parser.add_argument("--without-cli", dest="cli", action="store_false", help="Don't build cli")
    parser.add_argument("--with-qt", dest="qt", action="store_true", default=True, help="Build Qt components (default)")
    parser.add_argument("--without-qt", dest="qt", action="store_false", help="Don't build Qt components")
    parser.add_argument("--with-plugins", dest="plugins", action="store_true", default=True, help="Build plugins (default)")
    parser.add_argument("--without-plugins", dest="plugins", action="store_false", help="Don't build plugins")

    qt_group = parser.add_mutually_exclusive_group()
    qt_group.add_argument("--enable-qt4", action="store_const", const="qt4", dest="qt_flavor", help="Try to use Qt4 instead of Qt6")
    qt_group.add_argument("--enable-qt5", action="store_const", const="qt5", dest="qt_flavor", help="Try to use Qt5 instead of Qt6")
    parser.set_defaults(qt_flavor="qt6")

    parser.add_argument(
        "--preset",
        choices=list(BOOTSTRAP_PRESETS),
        metavar="NAME",
        help="Select a build preset across all layers (" + ", ".join(BOOTSTRAP_PRESETS) + ")",
    )
    parser.add_argument(
        "--list-presets",
        action="store_true",
        help="List available build presets and exit",
    )
    parser.add_argument("--with-system-liba52", action="store_true", help="Use system liba52 (a52dec) instead of bundled")
    parser.add_argument("--with-system-libmad", action="store_true", help="Use system libmad instead of bundled")
    parser.add_argument("--with-system-libmp4v2", action="store_true", help="Use system libmp4v2 instead of bundled")

    return parser.parse_args(argv)


def run_logged(
    cmd: list[str],
    log_file: Path,
    step_name: str,
    cwd: Path | None = None,
    env: dict[str, str] | None = None,
) -> None:
    with log_file.open("w", encoding="utf-8") as fh:
        proc = subprocess.run(
            cmd,
            cwd=cwd,
            env=env,
            stdout=fh,
            stderr=subprocess.STDOUT,
            text=True,
        )
    if proc.returncode != 0:
        fail(f"{step_name}, result in {log_file}", log_file)


def print_summary(args: argparse.Namespace) -> None:
    qt_label = {"qt4": "Qt4", "qt5": "Qt5", "qt6": "Qt6"}[args.qt_flavor]
    print("Build configuration :")
    print("******************* :")
    print("Build type :")
    print("Debug build" if args.debug else "Release build")
    for enabled, name in (
        (args.core, "Core"),
        (args.qt, qt_label),
        (args.cli, "Cli"),
        (args.plugins, "Plugins"),
    ):
        status = "will be built" if enabled else "will be skipped"
        print(f"    {name} {status}")


def print_presets() -> None:
    print("Available build presets (applied across all layers):")
    for name, opts in BOOTSTRAP_PRESETS.items():
        build_type = "Debug" if opts["debug"] else "Release"
        gen = "Ninja" if opts["with_ninja"] else "Unix Makefiles"
        extra = " + ASAN" if opts["enable_asan"] else ""
        print(f"  {name:<18} - {build_type}, {gen}{extra}")


def apply_preset(args: argparse.Namespace) -> None:
    if not args.preset:
        return
    for key, val in BOOTSTRAP_PRESETS[args.preset].items():
        if val:
            setattr(args, key, True)


def build_components_list(args: argparse.Namespace) -> list[Component]:
    qt_label = {"qt4": "Qt4", "qt5": "Qt5", "qt6": "Qt6"}[args.qt_flavor]
    suffix = "-debug" if args.debug else ""

    extra_plugin_defs: list[str] = []
    if args.with_system_liba52:
        extra_plugin_defs.append("-DUSE_EXTERNAL_LIBA52=true")
    if args.with_system_libmad:
        extra_plugin_defs.append("-DUSE_EXTERNAL_LIBMAD=true")
    if args.with_system_libmp4v2:
        extra_plugin_defs.append("-DUSE_EXTERNAL_MP4V2=true")
    extra_tuple = tuple(extra_plugin_defs)

    components: list[Component] = []
    if args.core:
        preset = ("debug" if args.debug else "release") + ("-ninja" if args.with_ninja else "")
        components.append(Component("buildCore", "avidemux_core", preset))
    if args.qt:
        components.append(Component(f"build{qt_label}", "avidemux/qt4", f"{args.qt_flavor}{suffix}"))
    if args.cli:
        preset = ("debug" if args.debug else "release") + ("-ninja" if args.with_ninja else "")
        components.append(Component("buildCli", "avidemux/cli", preset))
    if args.plugins:
        components.append(Component("buildPluginsCommon", "avidemux_plugins", f"common{suffix}", extra_tuple))
        if args.qt:
            components.append(Component(f"buildPlugins{qt_label}", "avidemux_plugins", f"{args.qt_flavor}{suffix}", extra_tuple))
        if args.cli:
            components.append(Component("buildPluginsCLI", "avidemux_plugins", f"cli{suffix}", extra_tuple))
        components.append(Component("buildPluginsSettings", "avidemux_plugins", f"settings{suffix}", extra_tuple))
    return components


def process_component(
    comp: Component,
    src_top: Path,
    build_top: Path,
    fakeroot_dir: Path,
    args: argparse.Namespace,
    common_defs: list[str],
    base_env: dict[str, str],
) -> None:
    base_name = comp.base
    if args.debug:
        base_name += "_debug"
    if args.enable_asan:
        base_name += "_asan"

    build_dir = build_top / base_name
    source_dir = src_top / comp.source_rel
    generator = "Ninja" if args.with_ninja else "Unix Makefiles"

    print(
        f'{GREEN}{base_name}: Building in "{build_dir}" from "{source_dir}" '
        f"with preset=<{comp.preset}>, generator=<{generator}>{RESET}"
    )

    if not args.rebuild and build_dir.exists():
        shutil.rmtree(build_dir)
    build_dir.mkdir(parents=True, exist_ok=True)

    cmake_cmd = [
        "cmake",
        "--preset",
        comp.preset,
        "-S",
        str(source_dir),
        "-B",
        str(build_dir),
        *common_defs,
        *comp.extra_defs,
    ]
    if args.with_ninja:
        cmake_cmd.extend(["-G", "Ninja"])

    print(f"   {base_name}: CMake configure started...")
    run_logged(cmake_cmd, build_dir / "cmake.log", f"cmake ({base_name})", cwd=source_dir, env=base_env)

    print(f"   {base_name}: Build started...")
    build_cmd = ["cmake", "--build", str(build_dir), "--parallel"]
    run_logged(build_cmd, build_dir / "build.log", f"build ({base_name})", env=base_env)

    if args.packager:
        pkg_env = {**base_env, "DESTDIR": str(fakeroot_dir / "tmp")}
        pkg_cmd = ["cmake", "--build", str(build_dir), "--target", "package"]
        run_logged(pkg_cmd, build_dir / "package.log", f"packaging ({base_name})", env=pkg_env)

    print(f"   {base_name}: Install started...")
    install_env = {**base_env, "DESTDIR": str(fakeroot_dir)}
    install_cmd = ["cmake", "--install", str(build_dir)]
    run_logged(install_cmd, build_dir / "install.log", f"install ({base_name})", env=install_env)
    print("   Done")


def find_packages(build_top: Path, ext: str) -> list[Path]:
    return [
        p
        for p in build_top.rglob(f"*.{ext}")
        if p.is_file()
        and "_CPack_Packages" not in p.parts
        and "cpa" not in p.name.lower()
        and PACKAGES_DIR not in p.parts
    ]


def main(argv: list[str] | None = None) -> int:
    args = parse_args(sys.argv[1:] if argv is None else argv)
    if args.list_presets:
        print_presets()
        return 0
    apply_preset(args)

    src_top = Path(__file__).resolve().parent

    print_summary(args)
    print("** BootStrapping avidemux **")

    build_top = Path.cwd()
    if " " in str(build_top):
        print(f'The build directory path "{build_top}" contains one or more spaces.', file=sys.stderr)
        print("This is unsupported by FFmpeg configure.", file=sys.stderr)
        fail("build prerequisites")

    fakeroot_dir = build_top / "install"
    print(f'Build top dir : "{build_top}"')
    print(f'Fake installation directory : "{fakeroot_dir}"')

    pkg_ext = {"rpm": "rpm", "deb": "deb", "tgz": "tar.gz"}.get(args.packager)
    if pkg_ext:
        if fakeroot_dir.exists():
            shutil.rmtree(fakeroot_dir)
        fakeroot_dir.mkdir(parents=True, exist_ok=True)
        print("Cleaning packages")
        for old_pkg in find_packages(build_top, pkg_ext):
            old_pkg.unlink()

    base_env = os.environ.copy()
    base_env["QT_SELECT"] = {"qt4": "4", "qt5": "5", "qt6": "qt6"}[args.qt_flavor]

    common_defs = [
        f"-DCMAKE_INSTALL_PREFIX={args.prefix}",
        f"-DFAKEROOT={fakeroot_dir}",
    ]
    if args.packager:
        common_defs.append(f"-DAVIDEMUX_PACKAGER={args.packager}")
    if args.debug:
        common_defs.extend(["-DVERBOSE=1", "-DCMAKE_BUILD_TYPE=Debug"])
    if args.enable_asan:
        common_defs.append("-DASAN=True")
    if args.with_clang:
        clang = shutil.which("clang") or "/usr/bin/clang"
        clangxx = shutil.which("clang++") or "/usr/bin/clang++"
        common_defs.extend([f"-DCMAKE_C_COMPILER={clang}", f"-DCMAKE_CXX_COMPILER={clangxx}"])
    if re.match(r"^i\d86$", platform.machine()):
        common_defs.append("-DAE_LAVCODEC_BUILD_QUIRK=true")

    for comp in build_components_list(args):
        process_component(comp, src_top, build_top, fakeroot_dir, args, common_defs, base_env)

    print("** Packaging **")
    if not pkg_ext:
        print("No packaging")
    else:
        print(f"{GREEN}Preparing packages{RESET}")
        pkg_dir = build_top / PACKAGES_DIR
        if pkg_dir.exists():
            shutil.rmtree(pkg_dir)
        pkg_dir.mkdir(parents=True, exist_ok=True)
        for pkg in find_packages(build_top, pkg_ext):
            shutil.copy2(pkg, pkg_dir / pkg.name)
        print(f"** {PACKAGES_DIR} directory ready **")
        for item in sorted(pkg_dir.iterdir()):
            print(f"  {item.name}")

    print("** ALL DONE **")
    if not pkg_ext:
        print(f'** Copy the folder "{fakeroot_dir}" to your favorite location, i.e. sudo cp -R install/usr/* /usr/ **')
    else:
        print(f"** Installable packages are in the {PACKAGES_DIR} folder **")
    return 0


if __name__ == "__main__":
    sys.exit(main())
