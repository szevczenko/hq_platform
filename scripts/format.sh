#!/bin/bash
#
# Format (or verify) the hq_platform C sources with clang-format.
#
# The formatting scope is the project-owned sources under src/.  Vendored
# code is deliberately excluded:
#   - third_party/ (not under src/, but listed for clarity),
#   - src/connectivity/hq_mongoose/mongoose.c and src/connectivity/hq_mongoose/mongoose.h (upstream Mongoose),
#   - src/core/hq_osal/esp/littlefs_impl/ (upstream littlefs VFS adapter),
#   - tests/unity (not under src/, but listed for clarity).
#
# Usage:
#   scripts/format.sh            # apply formatting in place (same as --apply)
#   scripts/format.sh --apply    # apply formatting in place
#   scripts/format.sh --check    # verify formatting, exit non-zero on changes
#   scripts/format.sh --help
#
# The clang-format executable can be overridden with CLANG_FORMAT, for example:
#   CLANG_FORMAT=clang-format-14 scripts/format.sh --check
#

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(dirname "$SCRIPT_DIR")"

CLANG_FORMAT="${CLANG_FORMAT:-clang-format}"

mode="apply"
case "${1:-}" in
    ""|--apply)
        mode="apply"
        ;;
    --check)
        mode="check"
        ;;
    -h|--help)
        sed -n '2,25p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
        exit 0
        ;;
    *)
        echo "error: unknown argument '$1' (expected --apply, --check or --help)" >&2
        exit 2
        ;;
esac

if ! command -v "$CLANG_FORMAT" >/dev/null 2>&1; then
    echo "error: '$CLANG_FORMAT' not found; install clang-format or set CLANG_FORMAT" >&2
    exit 2
fi

# Project-owned C sources.  Keep this list in sync with the migration plan:
# everything under src/ except the vendored Mongoose sources and the vendored
# littlefs VFS adapter.
SOURCES=()
while IFS= read -r -d '' file; do
    SOURCES+=("$file")
done < <(
    find "$PROJECT_DIR/src" -type f \( -name '*.c' -o -name '*.h' \) \
        ! -path "$PROJECT_DIR/src/connectivity/hq_mongoose/mongoose.c" \
        ! -path "$PROJECT_DIR/src/connectivity/hq_mongoose/mongoose.h" \
        ! -path "$PROJECT_DIR/src/core/hq_osal/esp/littlefs_impl/*" \
        -print0 | sort -z
)

if [ "${#SOURCES[@]}" -eq 0 ]; then
    echo "error: no source files found under $PROJECT_DIR/src" >&2
    exit 2
fi

if [ "$mode" = "check" ]; then
    status=0
    if ! "$CLANG_FORMAT" --dry-run --Werror "${SOURCES[@]}"; then
        status=1
    fi
    if [ "$status" -eq 0 ]; then
        echo "format: ${#SOURCES[@]} file(s) already formatted"
    else
        echo "format: formatting differences found; run scripts/format.sh --apply" >&2
    fi
    exit "$status"
fi

"$CLANG_FORMAT" -i "${SOURCES[@]}"
echo "format: applied clang-format to ${#SOURCES[@]} file(s)"
