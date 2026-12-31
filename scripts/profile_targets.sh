#!/usr/bin/env bash
# Sourceable helpers for selecting ESP-IDF targets from a defconfig.

profile_idf_targets() {
  local defconfig=$1
  local targets

  [ -f "$defconfig" ] || return 1

  targets="$(
    sed -n 's/^[[:space:]]*#[[:space:]]*hq-idf-targets:[[:space:]]*//p' "$defconfig" |
      awk '{ for (i = 1; i <= NF; i++) print $i }'
  )"

  if [ -z "$targets" ]; then
    targets="${IDF_TARGET:-esp32}"
  fi

  printf '%s\n' "$targets"
}

# Prints the defconfig that an ESP-IDF project of this repository pins with
# `set(HQ_DEFCONFIG "${HQ_REPO_ROOT}/...")`; fails when there is none.
project_defconfig() {
  local project_dir=$1 repo_root=$2
  local relative

  [ -f "$project_dir/CMakeLists.txt" ] || return 1

  relative="$(
    sed -n 's|^[[:space:]]*set(HQ_DEFCONFIG[[:space:]]*"${HQ_REPO_ROOT}/\([^"]*\)").*|\1|p' \
      "$project_dir/CMakeLists.txt" | head -n 1
  )"
  [ -n "$relative" ] && [ -f "$repo_root/$relative" ] || return 1

  printf '%s\n' "$repo_root/$relative"
}
