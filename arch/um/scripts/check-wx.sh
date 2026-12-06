#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# Fail if a loadable segment of a UML binary, or its stack, is both writable
# and executable, or if the binary has no loadable segment or no stack
# header, whose absence can make the stack executable.
#
# usage: check-wx.sh <objdump> <binary>

objdump=$1
bin=$2

headers=$("$objdump" -p "$bin") || exit 1

if ! echo "$headers" | awk '
	$1 == "LOAD" { load = 1; seg = 1; next }
	$1 == "STACK" { stack = 1; seg = 1; next }
	seg && $1 == "filesz" { seg = 0; if ($NF ~ /w/ && $NF ~ /x/) bad = 1 }
	END { exit !(load && stack && !bad) }'; then
	echo "$bin: a segment is writable and executable, or a LOAD or stack header is missing" >&2
	exit 1
fi
