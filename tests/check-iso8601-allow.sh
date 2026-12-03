#!/usr/bin/env bash
#
# check-iso8601-allow.sh - hand-built ISO 8601 stays on the allow-list
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# g_date_time_format_iso8601() writes a midnight UTC instant as the
# calendar-date spelling T00:00:00Z. JSON that a client reads and writes
# back goes through venture_json_format_instant() instead. A call left in
# src/ has to be named here, with a reason, or this check fails.
#
# An entry is keyed by file and enclosing function, with the number of
# calls that function makes, so moving code needs no edit to the list.
# The enclosing function is found as tools/check-main-loop-waits.sh finds
# it: the last line that starts a definition at column 0 ("-" for none).
# Comments and string literals are not calls.

set -euo pipefail

scratch=""

usage () {
	cat <<'EOF'
Usage: check-iso8601-allow.sh [--root DIR] [--allow FILE]
       check-iso8601-allow.sh --self-test
       check-iso8601-allow.sh -h | --help | --license

Counts the calls of g_date_time_format_iso8601() in each function under
DIR/src and fails (exit 1) when a call is not in the allow-list, or when
an allow-list entry matches no call or has the wrong count.

  --root DIR    the source tree (default: the one this script is in)
  --allow FILE  the allow-list (default: DIR/tests/iso8601-allow-list.txt)
  --self-test   prove what the check refuses and what it accepts
  -h, --help    this text
  --license     the licence

Allow-list lines are tab-separated: path, function, count, reason. Lines
that are empty or start with # are ignored. The reason is required.

Examples:
  bash tests/check-iso8601-allow.sh
  bash tests/check-iso8601-allow.sh --root trees/my-branch
  bash tests/check-iso8601-allow.sh --self-test
EOF
}

license () {
	cat <<'EOF'
check-iso8601-allow.sh is part of VENTURE.
Copyright (C) 2026 Zach Podbielniak

This program is free software: you can redistribute it and/or modify it
under the terms of the GNU Affero General Public License as published by
the Free Software Foundation, either version 3 of the License, or (at your
option) any later version. See LICENSE for the full text.
EOF
}

# Prints "path<TAB>function<TAB>line" for every call under $1/src.
find_calls () {
	local root="${1}"
	local files=()

	if [[ ! -d "${root}/src" ]]
	then
		echo "check-iso8601-allow: no source directory at ${root}/src" >&2
		return 1
	fi

	mapfile -d '' -t files < <(find "${root}/src" -type f \( -name '*.c' -o -name '*.inc' -o -name '*.h' \) -print0 | sort -z)
	# awk given no file would read standard input instead.
	[[ ${#files[@]} -gt 0 ]] || return 0

	awk -v prefix="${root}/" '
			FNR == 1 {
				function_name = "-"
				in_comment = 0
				path = substr(FILENAME, length(prefix) + 1)
			}
			{
				# Reduce the line to its code: drop comments, which may
				# span lines, and the contents of string and character
				# literals, so that a "/*" inside one opens nothing.
				rest = $0
				code = ""
				while (rest != "") {
					if (in_comment) {
						at = index(rest, "*/")
						if (at == 0)
							break
						rest = substr(rest, at + 2)
						in_comment = 0
						continue
					}
					if (!match(rest, /\/\*|\/\/|"([^"\\]|\\.)*"|\047([^\047\\]|\\.)*\047/)) {
						code = code rest
						break
					}
					token = substr(rest, RSTART, 2)
					code = code substr(rest, 1, RSTART - 1) " "
					rest = substr(rest, RSTART + RLENGTH)
					if (token == "//")
						break
					if (token == "/*")
						in_comment = 1
				}
			}
			# A definition starts at column 0: its name and a "(" on the
			# line, after a return type or not, and no ";" ending it (a
			# declaration). An upper-case name is a macro, not a function.
			code ~ /^[A-Za-z_]/ && code ~ /\(/ && code !~ /;[ \t]*$/ &&
			code !~ /^(typedef|struct|enum|union)[ \t]/ {
				name = code
				sub(/[ \t]*\(.*/, "", name)
				sub(/.*[ \t*]/, "", name)
				if (name ~ /[a-z]/)
					function_name = name
			}
			{
				# One output line per call, two on a line included.
				while (match(code, /g_date_time_format_iso8601[ \t]*\(/)) {
					printf "%s\t%s\t%d\n", path, function_name, FNR
					code = substr(code, RSTART + RLENGTH)
				}
			}
		' "${files[@]}"
}

check () {
	local root="${1}"
	local allow="${2}"
	local status=0
	local calls path function count reason line key
	local total=0
	declare -A expected=()
	declare -A found=()
	declare -A where=()

	if [[ ! -f "${allow}" ]]
	then
		echo "check-iso8601-allow: no allow-list at ${allow}" >&2
		return 1
	fi

	while IFS=$'\t' read -r path function count reason || [[ -n "${path}" ]]
	do
		[[ -z "${path}" || "${path}" == \#* ]] && continue
		key="${path} ${function}"
		if [[ ! "${count}" =~ ^[1-9][0-9]*$ || -z "${reason}" ]]
		then
			echo "check-iso8601-allow: allow entry needs a function, a count and a reason: ${key}" >&2
			status=1
			continue
		fi
		if [[ -n "${expected[${key}]+set}" ]]
		then
			echo "check-iso8601-allow: allow entry listed twice: ${key}" >&2
			status=1
		fi
		expected["${key}"]="${count}"
	done < "${allow}"

	calls="$(find_calls "${root}")" || return 1

	while IFS=$'\t' read -r path function line
	do
		[[ -z "${path}" ]] && continue
		key="${path} ${function}"
		found["${key}"]=$(( ${found["${key}"]:-0} + 1 ))
		where["${key}"]+="${where["${key}"]:+,}${line}"
		total=$(( total + 1 ))
	done <<< "${calls}"

	for key in "${!found[@]}"
	do
		if [[ -z "${expected[${key}]+set}" ]]
		then
			echo "check-iso8601-allow: not allowed: ${key} (line ${where[${key}]})" >&2
			status=1
		elif [[ "${expected[${key}]}" -ne "${found[${key}]}" ]]
		then
			echo "check-iso8601-allow: stale allow entry: ${key} lists ${expected[${key}]} call(s)," \
			     "found ${found[${key}]} (line ${where[${key}]})" >&2
			status=1
		fi
	done

	for key in "${!expected[@]}"
	do
		if [[ -z "${found[${key}]+set}" ]]
		then
			echo "check-iso8601-allow: stale allow entry: ${key} matches no call" >&2
			status=1
		fi
	done

	[[ ${status} -eq 0 ]] || return 1

	echo "ok iso8601 allow-list (${total} calls in ${#expected[@]} functions)"
}

# Runs the check on the scratch tree and compares the outcome: "pass", or
# the text a refusal must contain.
expect () {
	local want="${1}"
	local what="${2}"
	local output
	local got=0

	output="$(check "${scratch}" "${scratch}/allow" 2>&1)" || got=1

	if [[ "${want}" == "pass" && ${got} -eq 0 ]]
	then
		return 0
	fi
	if [[ "${want}" != "pass" && ${got} -ne 0 && "${output}" == *"${want}"* ]]
	then
		return 0
	fi

	printf 'self-test: %s\n%s\n' "${what}" "${output}" >&2
	return 1
}

self_test () {
	local status=0
	local source_text

	scratch="$(mktemp -d)"
	trap 'rm -rf -- "${scratch}"' EXIT
	mkdir -p "${scratch}/src"

	# A comment and a string naming the function are not calls.
	source_text='static gchar *
stamp(
	GDateTime	*when
){
	/* g_date_time_format_iso8601(when)
	   g_date_time_format_iso8601(when) */
	puts("g_date_time_format_iso8601(when) /*");
	return g_date_time_format_iso8601(when);
}'
	printf '%s\n' "${source_text}" > "${scratch}/src/a.c"

	: > "${scratch}/allow"
	expect 'not allowed: src/a.c stamp' "an unlisted call was not refused" || status=1

	printf 'src/a.c\tstamp\t1\tthe test says so\n' > "${scratch}/allow"
	expect pass "a listed call was refused" || status=1

	printf '\n\n\n%s\n' "${source_text}" > "${scratch}/src/a.c"
	expect pass "a call moved down by blank lines was refused" || status=1

	printf 'src/a.c\tstamp\t2\tthe test says so\n' > "${scratch}/allow"
	expect 'lists 2 call(s), found 1' "a wrong count was not refused" || status=1

	printf 'src/a.c\tstamp\t1\tthe test says so\nsrc/gone.c\tgone\t1\tremoved since\n' > "${scratch}/allow"
	expect 'src/gone.c gone matches no call' "a stale entry was not refused" || status=1

	printf 'src/a.c\tstamp\t1\n' > "${scratch}/allow"
	expect 'needs a function, a count and a reason' "an entry without a reason was not refused" || status=1

	[[ ${status} -eq 0 ]] && echo "ok iso8601 allow-list self-test"
	return "${status}"
}

main () {
	local root
	local allow=""
	local self=0

	root="$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"

	while [[ $# -gt 0 ]]
	do
		case "${1}" in
			-h|--help) usage; return 0 ;;
			--license) license; return 0 ;;
			--self-test) self=1; shift ;;
			--root)
				[[ $# -ge 2 ]] || { usage >&2; return 2; }
				root="${2}"; shift 2 ;;
			--allow)
				[[ $# -ge 2 ]] || { usage >&2; return 2; }
				allow="${2}"; shift 2 ;;
			*) usage >&2; return 2 ;;
		esac
	done

	if [[ ${self} -eq 1 ]]
	then
		self_test
		return
	fi

	check "${root}" "${allow:-${root}/tests/iso8601-allow-list.txt}"
}

main "$@"
