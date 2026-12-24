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
