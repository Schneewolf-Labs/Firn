#!/usr/bin/env bash
# Build, test, and install Firn on Linux and macOS.
#
# Examples:
#   ./scripts/build.sh                # configure and build (Release)
#   ./scripts/build.sh --install      # build and install to ~/.local
#   ./scripts/build.sh --system       # build and install system-wide (/usr/local)
#   ./scripts/build.sh --test         # build and run unit tests
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
build_dir="$root/build"
build_type="Release"
do_test=0
do_install=0
install_prefix=""
use_sudo=0

usage() {
  cat <<'EOF'
Usage: scripts/build.sh [options]

Options:
  --install           Build and install per-user (~/.local)
  --system            Build and install system-wide (/usr/local, uses sudo if needed)
  --prefix DIR        Build and install to DIR
  --test              Run unit tests (ctest) after building
  --type TYPE         CMake build type (default: Release)
  --build-dir DIR     Build directory (default: <repo>/build)
  -h, --help          Show this help message
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
    --install)
      do_install=1
      : "${install_prefix:=$HOME/.local}"
      ;;
    --system)
      do_install=1
      install_prefix="/usr/local"
      use_sudo=1
      ;;
    --prefix)
      [ $# -ge 2 ] || { echo "error: --prefix requires a directory" >&2; exit 1; }
      do_install=1
      install_prefix="$2"
      shift
      ;;
    --test)
      do_test=1
      ;;
    --type)
      [ $# -ge 2 ] || { echo "error: --type requires a value" >&2; exit 1; }
      build_type="$2"
      shift
      ;;
    --build-dir)
      [ $# -ge 2 ] || { echo "error: --build-dir requires a directory" >&2; exit 1; }
      build_dir="$2"
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "error: unknown option: $1" >&2
      usage >&2
      exit 1
      ;;
  esac
  shift
done

if ! command -v cmake >/dev/null 2>&1; then
  echo "error: cmake is not installed (CMake 3.22+ required)" >&2
  exit 1
fi

cmake_args=(-S "$root" -B "$build_dir" "-DCMAKE_BUILD_TYPE=$build_type")
if [ ! -f "$build_dir/CMakeCache.txt" ] && command -v ninja >/dev/null 2>&1; then
  cmake_args+=(-G Ninja)
fi

cmake "${cmake_args[@]}"
cmake --build "$build_dir" --parallel

if [ "$do_test" -eq 1 ]; then
  ctest --test-dir "$build_dir" --output-on-failure
fi

if [ "$do_install" -eq 1 ]; then
  install_cmd=(cmake --install "$build_dir" --prefix "$install_prefix")
  if [ "$use_sudo" -eq 1 ] && [ "$(id -u)" -ne 0 ] && [ ! -w "$install_prefix" ]; then
    sudo "${install_cmd[@]}"
  else
    "${install_cmd[@]}"
  fi

  # Refresh desktop entry and icon caches on Linux if available.
  if [ "$(uname -s)" = "Linux" ]; then
    apps_dir="$install_prefix/share/applications"
    icons_dir="$install_prefix/share/icons/hicolor"
    if command -v update-desktop-database >/dev/null 2>&1 && [ -d "$apps_dir" ]; then
      if [ "$use_sudo" -eq 1 ] && [ "$(id -u)" -ne 0 ] && [ ! -w "$apps_dir" ]; then
        sudo update-desktop-database "$apps_dir" 2>/dev/null || true
      else
        update-desktop-database "$apps_dir" 2>/dev/null || true
      fi
    fi
    if command -v gtk-update-icon-cache >/dev/null 2>&1 && [ -d "$icons_dir" ]; then
      if [ "$use_sudo" -eq 1 ] && [ "$(id -u)" -ne 0 ] && [ ! -w "$icons_dir" ]; then
        sudo gtk-update-icon-cache -f -t "$icons_dir" 2>/dev/null || true
      else
        gtk-update-icon-cache -f -t "$icons_dir" 2>/dev/null || true
      fi
    fi
  fi

  echo "Installed Firn to $install_prefix/bin/firn"
  case ":$PATH:" in
    *":$install_prefix/bin:"*) ;;
    *) echo "Note: $install_prefix/bin is not in your PATH." ;;
  esac
fi
