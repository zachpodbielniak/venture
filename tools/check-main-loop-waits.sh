#!/usr/bin/env bash
# check-main-loop-waits.sh - Fail on a main loop run in place outside the allow-list
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# VENTURE's main loop must never be run from inside one of its own
# dispatches. A request handler that waited for an answer by calling
# g_main_context_iteration() or g_main_loop_run() kept the read workers'
# gate shut (src/core/venture-parallel.c lets go only from the outermost
# loop), held every waiter beneath it until it finished, and left libsoup's
# listener accepting nobody: with tsmctl pushing with ?wait=1 every half
# hour, every record GET hung for a minute at a time (ticket #98).
#
# A handler that has to wait answers from a fiber and waits with
# venture_fiber_wait_begin() (src/core/venture-fiber.c) instead. What is
# left -- the process's own loop, worker threads' loops, command-line
# tools, and the calls not yet converted -- is named in
# tools/main-loop-waits.allow, one function per line with the reason it may
# run a loop. This check makes a new one a build failure rather than a
# production stall, and an entry that no longer matches anything a failure
# too, so the list cannot quietly outlive what it excuses.
#
# A call is matched by its enclosing function (the last line that starts a
# definition at column 0, as every function in src/ is written; "-" for
# none), so moving
# code within a function needs no edit here. Comments are not calls.

set -euo pipefail

usage () {
	cat <<'EOF'
Usage: check-main-loop-waits.sh [--root DIR] [--allow FILE]
       check-main-loop-waits.sh --self-test
       check-main-loop-waits.sh -h | --help | --license

Lists every call of g_main_context_iteration() or g_main_loop_run() under
DIR/src and fails (exit 1) when one is not in the allow-list, or when an
allow-list entry matches no call.

  --root DIR    the source tree (default: the one this script is in)
  --allow FILE  the allow-list (default: DIR/tools/main-loop-waits.allow)
  --self-test   prove that a new call, and a stale entry, each fail
  -h, --help    this text
  --license     the licence

Allow-list lines are tab-separated: path, function, reason. Lines that are
empty or start with # are ignored. The reason is required.

Examples:
  bash tools/check-main-loop-waits.sh
  bash tools/check-main-loop-waits.sh --root trees/my-branch
  bash tools/check-main-loop-waits.sh --self-test
EOF
}

license () {
	cat <<'EOF'
check-main-loop-waits.sh is part of VENTURE.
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
	local file

	while IFS= read -r -d '' file
	do
		awk -v path="${file#"${root}"/}" '
			BEGIN { function_name = "-" }
			# A definition starts at column 0: its name and a "(" on the
			# line, after a return type or not, and no ";" ending it (a
			# declaration). An upper-case name is a macro, not a function.
			/^[A-Za-z_]/ && /\(/ && !/;[ \t]*$/ && !/^(typedef|struct|enum|union)[ \t]/ {
				name = $0
				sub(/[ \t]*\(.*/, "", name)
				sub(/.*[ \t*]/, "", name)
				if (name ~ /[a-z]/)
					function_name = name
			}
			{
				code = $0
				# Comment lines, and comments on a code line, are not calls.
				if (code ~ /^[ \t]*(\*|\/\*|\/\/)/)
					next
				gsub(/\/\*.*\*\//, "", code)
				if (code ~ /g_main_context_iteration[ \t]*\(/ || code ~ /g_main_loop_run[ \t]*\(/)
					printf "%s\t%s\t%d\n", path, function_name, NR
			}
		' "${file}"
	done < <(find "${root}/src" -type f \( -name '*.c' -o -name '*.inc' -o -name '*.h' \) -print0 | sort -z)
}

check () {
	local root="${1}"
	local allow="${2}"
	local status=0
	local path function line reason key
	declare -A allowed=()
	declare -A used=()

	if [[ ! -f "${allow}" ]]
	then
		echo "check-main-loop-waits: no allow-list at ${allow}" >&2
		return 1
	fi

	while IFS=$'\t' read -r path function reason
	do
		[[ -z "${path}" || "${path}" == \#* ]] && continue
		if [[ -z "${function:-}" || -z "${reason:-}" ]]
		then
			echo "check-main-loop-waits: ${allow}: '${path}' needs a function and a reason" >&2
			status=1
			continue
		fi
		allowed["${path}	${function}"]="${reason}"
	done < "${allow}"

	while IFS=$'\t' read -r path function line
	do
		key="${path}	${function}"
		if [[ -n "${allowed[${key}]+set}" ]]
		then
			used["${key}"]=1
		else
			echo "check-main-loop-waits: ${path}:${line}: ${function}() runs a main loop in place" >&2
			status=1
		fi
	done < <(find_calls "${root}")

	for key in "${!allowed[@]}"
	do
		if [[ -z "${used[${key}]+set}" ]]
		then
			echo "check-main-loop-waits: allow-list entry matches no call: ${key/	/ }" >&2
			status=1
		fi
	done

	if [[ ${status} -ne 0 ]]
	then
		echo "check-main-loop-waits: a handler that must wait answers from a fiber and uses" \
		     "venture_fiber_wait_begin() (src/core/venture-fiber.c); anything else needs an" \
		     "entry with its reason in ${allow#"${root}"/}" >&2
		return 1
	fi

	echo "  WAITS   no main loop runs in place outside ${allow#"${root}"/} (${#allowed[@]} entries)"
	return 0
}

self_test () {
	local scratch
	local status=0

	scratch="$(mktemp -d)"
	# shellcheck disable=SC2064 # expand now: the path is fixed
	trap "rm -rf '${scratch}'" RETURN

	mkdir -p "${scratch}/src" "${scratch}/tools"
	printf 'static void\nallowed_wait(void)\n{\n\tg_main_loop_run(loop);\n}\n' > "${scratch}/src/a.c"
	printf 'src/a.c\tallowed_wait\tthe test says so\n' > "${scratch}/tools/main-loop-waits.allow"

	if ! check "${scratch}" "${scratch}/tools/main-loop-waits.allow" > /dev/null 2>&1
	then
		echo "self-test: an allowed call was refused" >&2
		status=1
	fi

	printf 'static void\nhandler(void)\n{\n\t/* g_main_context_iteration(NULL, TRUE) */\n\twhile (TRUE)\n\t\tg_main_context_iteration (NULL, TRUE);\n}\n' > "${scratch}/src/b.c"
	if check "${scratch}" "${scratch}/tools/main-loop-waits.allow" > /dev/null 2>&1
	then
		echo "self-test: a new call was not refused" >&2
		status=1
	fi

	rm "${scratch}/src/b.c"
	printf 'src/gone.c\tgone\tremoved since\n' >> "${scratch}/tools/main-loop-waits.allow"
	if check "${scratch}" "${scratch}/tools/main-loop-waits.allow" > /dev/null 2>&1
	then
		echo "self-test: a stale entry was not refused" >&2
		status=1
	fi

	printf 'src/a.c\tallowed_wait\n' > "${scratch}/tools/main-loop-waits.allow"
	if check "${scratch}" "${scratch}/tools/main-loop-waits.allow" > /dev/null 2>&1
	then
		echo "self-test: an entry without a reason was not refused" >&2
		status=1
	fi

	[[ ${status} -eq 0 ]] && echo "  WAITS   self-test passed"
	return "${status}"
}

main () {
	local root
	local allow=""
	local self=0

	# CDPATH cleared: with it set, cd prints the directory it found, and
	# root became two lines -- "no allow-list at" a path with a newline.
	root="$(CDPATH='' cd -- "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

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

	check "${root}" "${allow:-${root}/tools/main-loop-waits.allow}"
}

main "$@"
