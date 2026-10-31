#!/usr/bin/env python3
"""Fail on a defconfig the Kconfig tree cannot satisfy.

``genconfig`` silently drops every assignment the dependency graph rejects: a
defconfig that asks for ``CONFIG_HQ_MQTT=y`` while ``HQ_NET`` is disabled is
turned into a build without MQTT, without a single diagnostic. The same is true
for a defconfig that enables two options of the same choice — one of them wins
and the other disappears.

This script turns those silent drops into a configuration error naming the
symbol and the dependency it is missing::

    Invalid configuration: tests/config_negative/mqtt_without_net.defconfig
      CONFIG_HQ_MQTT=y was requested but the configuration resolves it to 'n'.
      CONFIG_HQ_MQTT=y depends on HQ_MONGOOSE && HQ_NET; unmet: CONFIG_HQ_NET=n.
      Enable the missing dependency or disable CONFIG_HQ_MQTT.

The forbidden combinations themselves are expressed in the Kconfig tree
(``depends on`` between the symbols, ``choice`` for the exclusive integration
selection), so an interactive ``menuconfig`` cannot produce them either; this
script explains *why* a defconfig cannot be honoured and, through
cmake/configure.cmake, fails the configure step.

The requested values are read from the defconfig itself instead of from
kconfiglib's bookkeeping, because the API for "the value the configuration file
asked for" differs between kconfiglib releases (ESP-IDF ships its own copy).

Usage:
    python3 scripts/validate_config.py Kconfig defconfig/<profile>.defconfig

Exit status: 0 when the defconfig is honoured, 1 when at least one requested
value was dropped.
"""

import argparse
import re
import sys
from pathlib import Path

import kconfiglib

# kconfiglib is a single module up to 14.x and a package from 15 on, with the
# implementation in kconfiglib.core. The expression helpers are identical.
_KCONFIGLIB = getattr(kconfiglib, "core", kconfiglib)

_SET = re.compile(r"^CONFIG_([A-Za-z0-9_]+)=(.*)$")
_UNSET = re.compile(r"^# CONFIG_([A-Za-z0-9_]+) is not set$")


def unquote(value):
    """Unescape a string assignment from a defconfig."""
    if len(value) < 2 or not (value.startswith('"') and value.endswith('"')):
        return value
    return value[1:-1].replace("\\\\", "\\").replace('\\"', '"').replace("\\n", "\n")


def requested_values(defconfig):
    """Values the defconfig asks for explicitly (symbol name -> value)."""
    requested = {}
    for raw in defconfig.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        match = _SET.match(line)
        if match:
            requested[match.group(1)] = unquote(match.group(2))
            continue
        match = _UNSET.match(line)
        if match:
            requested[match.group(1)] = "n"
    return requested


def expression_symbols(expression, collected):
    """Collect the symbols referenced by a Kconfig expression tree."""
    if isinstance(expression, tuple):
        # (AND|OR|NOT|EQUAL|UNEQUAL|..., operand[, operand]): the operator is an
        # int constant, the operands are symbols, tuples or strings.
        for operand in expression[1:]:
            expression_symbols(operand, collected)
    elif not isinstance(expression, str) and hasattr(expression, "name"):
        collected.append(expression)
    return collected


def described(symbol, value=None):
    """``CONFIG_<name>=<value>`` for a symbol in the current configuration."""
    return f"CONFIG_{symbol.name}={symbol.str_value if value is None else value}"


def unmet_lines(symbol, requested):
    """Message lines naming the dependencies `symbol` is missing."""
    unmet = [
        dependency
        for dependency in expression_symbols(symbol.direct_dep, [])
        if dependency.str_value != "y"
    ]
    if not unmet:
        return []
    missing = ", ".join(described(dependency) for dependency in unmet)
    return [
        f"  {described(symbol, requested)} depends on "
        f"{_KCONFIGLIB.expr_str(symbol.direct_dep)}; unmet: {missing}."
    ]


def check_requested_values(config, requested, out):
    """Report every requested value the resolved configuration did not honour."""
    defined = {symbol.name: symbol for symbol in config.unique_defined_syms}

    for name in sorted(requested):
        value = requested[name]
        symbol = defined.get(name)
        if symbol is None:
            # Not part of this Kconfig tree (an ESP-IDF symbol, for example).
            continue
        if symbol.choice is not None:
            # Choice members are checked as a group below.
            continue
        if symbol.str_value == value:
            continue

        message = [
            f"{described(symbol, value)} was requested but the configuration "
            f"resolves it to '{symbol.str_value}'."
        ]
        missing = unmet_lines(symbol, value)
        if missing:
            message.extend(missing)
            message.append(
                f"  Enable the missing dependency or disable CONFIG_{name}.")
        else:
            message.append(
                f"  CONFIG_{name} is not selectable in this configuration.")
        out.append("\n".join(message))


def check_choice_requests(config, requested, out):
    """Report choice options the defconfig asks for without getting them.

    Two failure modes: more than one option requested (the choice keeps one and
    silently drops the rest), and a single requested option that lost because
    its own dependencies are disabled (an integration requested without the
    MQTT client, for example).
    """
    for choice in config.choices:
        if not choice.name:
            continue

        wanted = [
            symbol for symbol in choice.syms
            if requested.get(symbol.name) == "y"
        ]
        if not wanted:
            continue

        kept = choice.selection.name if choice.selection else "none"

        if len(wanted) > 1:
            names = ", ".join(described(symbol, "y") for symbol in wanted)
            options = ", ".join(symbol.name for symbol in choice.syms)
            out.append(
                f"{names} are all requested, but the choice {choice.name} "
                f"allows exactly one option (kept: {kept}).\n"
                f"  Enable exactly one of: {options}."
            )
            continue

        symbol = wanted[0]
        if choice.selection is symbol:
            continue

        message = [
            f"{described(symbol, 'y')} was requested but the choice "
            f"{choice.name} selects {kept} instead."
        ]
        message.extend(unmet_lines(symbol, "y"))
        message.append(
            f"  Enable the missing dependency or select another option of "
            f"{choice.name}.")
        out.append("\n".join(message))


def main(argv):
    parser = argparse.ArgumentParser(description="Validate a defconfig.")
    parser.add_argument("kconfig", type=Path, help="top-level Kconfig file")
    parser.add_argument("defconfig", type=Path, help="defconfig to validate")
    args = parser.parse_args(argv)

    config = kconfiglib.Kconfig(str(args.kconfig))
    config.load_config(str(args.defconfig))
    requested = requested_values(args.defconfig)

    problems = []
    check_requested_values(config, requested, problems)
    check_choice_requests(config, requested, problems)

    if not problems:
        return 0

    print(f"Invalid configuration: {args.defconfig}", file=sys.stderr)
    for problem in problems:
        print(f"  {problem}", file=sys.stderr)
    return 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
