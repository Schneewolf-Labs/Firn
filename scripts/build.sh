#!/usr/bin/env bash
# Build, test, and install Firn on Linux and macOS.
#
# Examples:
#   ./scripts/build.sh                # configure and build (Release)
#   ./scripts/build.sh --app          # macOS: build and install Firn.app to /Applications
#   ./scripts/build.sh --install      # build and install per-user (~/.local, plus ~/Applications on macOS)
#   ./scripts/build.sh --system       # build and install system-wide (/usr/local, plus /Applications on macOS)
#   ./scripts/build.sh --test         # build and run unit tests
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
os="$(uname -s)"
build_dir="$root/build"
build_type="Release"
do_test=0
do_install=0
do_app=0
install_prefix=""
app_dir=""
use_sudo=0

usage() {
  cat <<'EOF'
Usage: scripts/build.sh [options]

Options:
  --app               macOS: build and install Firn.app to /Applications
  --app-dir DIR       macOS: build and install Firn.app to DIR (implies --app)
  --install           Build and install per-user (~/.local; also ~/Applications/Firn.app on macOS)
  --system            Build and install system-wide (/usr/local; also /Applications/Firn.app on macOS)
  --prefix DIR        Build and install CLI/files to DIR
  --test              Run unit tests (ctest) after building
  --type TYPE         CMake build type (default: Release)
  --build-dir DIR     Build directory (default: <repo>/build)
  -h, --help          Show this help message
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
    --app)
      do_app=1
      app_dir="/Applications"
      ;;
    --app-dir)
      [ $# -ge 2 ] || { echo "error: --app-dir requires a directory" >&2; exit 1; }
      do_app=1
      app_dir="$2"
      shift
      ;;
    --install)
      do_install=1
      : "${install_prefix:=$HOME/.local}"
      if [ "$os" = "Darwin" ] && [ -z "$app_dir" ]; then
        do_app=1
        app_dir="$HOME/Applications"
      fi
      ;;
    --system)
      do_install=1
      install_prefix="/usr/local"
      use_sudo=1
      if [ "$os" = "Darwin" ] && [ -z "$app_dir" ]; then
        do_app=1
        app_dir="/Applications"
      fi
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

if [ "$do_app" -eq 1 ] && [ "$os" != "Darwin" ]; then
  echo "error: --app / --app-dir is only supported on macOS" >&2
  exit 1
fi

if ! command -v cmake >/dev/null 2>&1; then
  echo "error: cmake is not installed (CMake 3.22+ required)" >&2
  if [ "$os" = "Darwin" ]; then
    echo "hint: brew install cmake sdl2 ninja" >&2
  fi
  exit 1
fi

cmake_args=(-S "$root" -B "$build_dir" "-DCMAKE_BUILD_TYPE=$build_type")
if [ ! -f "$build_dir/CMakeCache.txt" ] && command -v ninja >/dev/null 2>&1; then
  cmake_args+=(-G Ninja)
fi

if ! cmake "${cmake_args[@]}"; then
  if [ "$os" = "Darwin" ]; then
    echo "hint: on macOS, install build dependencies with: brew install cmake sdl2 ninja" >&2
  fi
  exit 1
fi

cmake --build "$build_dir" --parallel

if [ "$do_test" -eq 1 ]; then
  ctest --test-dir "$build_dir" --output-on-failure
fi

if [ "$do_install" -eq 1 ]; then
  install_cmd=(cmake --install "$build_dir" --prefix "$install_prefix")
  if [ "$os" = "Darwin" ]; then
    install_cmd+=(--component Unspecified)
  fi
  if [ "$use_sudo" -eq 1 ] && [ "$(id -u)" -ne 0 ] && [ ! -w "$install_prefix" ]; then
    sudo "${install_cmd[@]}"
  else
    "${install_cmd[@]}"
  fi

  # Refresh desktop entry and icon caches on Linux if available.
  if [ "$os" = "Linux" ]; then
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

if [ "$do_app" -eq 1 ]; then
  app_dest="$app_dir/Firn.app"
  need_sudo=0
  if [ "$(id -u)" -ne 0 ]; then
    if [ -e "$app_dest" ] && [ ! -w "$app_dest" ]; then
      need_sudo=1
    elif [ -d "$app_dir" ] && [ ! -w "$app_dir" ]; then
      need_sudo=1
    elif [ ! -d "$app_dir" ] && [ ! -w "$(dirname "$app_dir")" ]; then
      need_sudo=1
    fi
  fi

  run_app_cmd() {
    if [ "$need_sudo" -eq 1 ]; then
      sudo "$@"
    else
      "$@"
    fi
  }

  run_app_cmd mkdir -p "$app_dir"
  run_app_cmd rm -rf "$app_dest"
  run_app_cmd cmake --install "$build_dir" --prefix "$app_dir" --component Bundle
  run_app_cmd touch "$app_dest"

  lsregister="/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister"
  if [ -x "$lsregister" ]; then
    "$lsregister" -f "$app_dest" 2>/dev/null || true
  fi

  echo "Installed Firn.app to $app_dest"
fi

if [ "$os" = "Darwin" ] && [ "$do_install" -eq 0 ] && [ "$do_app" -eq 0 ]; then
  echo "Built $build_dir/app/Firn.app (run ./scripts/build.sh --app to install to /Applications)"
fi
