#!/usr/bin/env bash
#
# scripts/image_size_report.sh - image size report for the reference profiles
#
# The M6 quality gate of docs/archive/MIGRATION_PLAN.md asks for the size of the
# core-only image versus the smart-home (Wi-Fi) image: the core-only profile is
# the smallest complete platform image and the smart-home profile is the
# reference product image. The report reads the ESP-IDF application binaries
# (`hq_platform.bin`) of the profiles built by scripts/check_profiles.sh and
# prints their sizes plus the delta, so a size regression is visible in CI.
#
# The build directories default to build_profiles/ (the gate's default output
# root) and can be pointed elsewhere with HQ_PROFILE_BUILD_DIR, exactly like
# scripts/check_profiles.sh.
#
# Usage:
#   bash scripts/image_size_report.sh
#   HQ_PROFILE_BUILD_DIR=/tmp/profiles bash scripts/image_size_report.sh
#   bash scripts/image_size_report.sh esp_core_only smart_home_wifi
#
# Environment:
#   HQ_PROFILE_BUILD_DIR   - build directory root (default: <repo>/build_profiles)
#   IDF_TARGET             - target suffix of the profile build directories
#                            (default: esp32)
#   HQ_SIZE_BASELINE       - baseline profile (default: esp_core_only)
#   HQ_SIZE_FEATURE        - feature profile (default: smart_home_wifi)
#
# Exit status: 0 when both images exist and the report was printed, 1 when an
# image is missing (the profiles were not built - run a full ESP gate first).

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(dirname "$SCRIPT_DIR")"

BUILD_ROOT="${HQ_PROFILE_BUILD_DIR:-${PROJECT_DIR}/build_profiles}"
BASELINE_PROFILE="${HQ_SIZE_BASELINE:-esp_core_only}"
FEATURE_PROFILE="${HQ_SIZE_FEATURE:-smart_home_wifi}"

if [ "$#" -gt 0 ]; then
  PROFILES=("$@")
else
  PROFILES=("$BASELINE_PROFILE" "$FEATURE_PROFILE")
fi

image_for_profile() {
  local profile=$1 dir image
  dir="${BUILD_ROOT}/${profile}_${IDF_TARGET:-esp32}"
  [ -d "$dir" ] || return 1

  # The root project writes build/<profile>_<target>/hq_platform.bin; fall back
  # to the first application binary for a differently named ESP-IDF project.
  image="${dir}/hq_platform.bin"
  if [ ! -f "$image" ]; then
    image="$(find "$dir" -maxdepth 1 -type f -name '*.bin' | head -n 1)"
  fi
  [ -n "$image" ] || return 1
  printf '%s\n' "$image"
}

size_of() {
  # Size in bytes of a file (portable between GNU stat and BSD stat).
  stat -c '%s' "$1" 2>/dev/null || stat -f '%z' "$1" 2>/dev/null
}

kib_of() {
  awk -v bytes="$1" 'BEGIN { printf "%.1f", bytes / 1024 }'
}

STATUS=0
declare -A SIZES=()

printf 'hq_platform image size report\n'
printf '  build root: %s\n' "$BUILD_ROOT"
printf '  baseline:   %s\n' "$BASELINE_PROFILE"
printf '  feature:    %s\n' "$FEATURE_PROFILE"
printf '\n'
printf '%-22s %-24s %14s %14s\n' 'Profile' 'Image file' 'Size (bytes)' 'Size (KiB)'
printf '%-22s %-24s %14s %14s\n' '----------------------' '------------------------' '--------------' '--------------'

for profile in "${PROFILES[@]}"; do
  image="$(image_for_profile "$profile")" || {
    printf '%-22s %-24s %14s %14s\n' "$profile" '(not built)' '-' '-'
    STATUS=1
    continue
  }

  # Prefer the root project's application binary if several images exist.
  preferred="${BUILD_ROOT}/${profile}_${IDF_TARGET:-esp32}/hq_platform.bin"
  if [ -f "$preferred" ]; then
    image="$preferred"
  fi

  size="$(size_of "$image")"
  SIZES["$profile"]="$size"
  printf '%-22s %-24s %14s %14s\n' \
    "$profile" \
    "${image#"${PROJECT_DIR}/"}" \
    "$size" \
    "$(kib_of "$size")"
done

if [ -n "${SIZES[$BASELINE_PROFILE]:-}" ] && [ -n "${SIZES[$FEATURE_PROFILE]:-}" ]; then
  base="${SIZES[$BASELINE_PROFILE]}"
  feature="${SIZES[$FEATURE_PROFILE]}"
  delta=$((feature - base))
  printf '\n'
  printf 'Delta (%s - %s): %d B (%s KiB, %.2fx)\n' \
    "$FEATURE_PROFILE" "$BASELINE_PROFILE" "$delta" "$(kib_of "$delta")" \
    "$(awk -v a="$feature" -v b="$base" 'BEGIN { printf "%.2f", a / b }')"
fi

if [ "$STATUS" -ne 0 ]; then
  printf '\nwarning: one or more profile images are missing; build them first:\n' >&2
  printf '         IDF_PATH=$IDF_PATH bash scripts/check_profiles.sh\n' >&2
  exit 1
fi

exit 0
