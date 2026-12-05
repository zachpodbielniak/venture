#!/usr/bin/env bash
# db-strict-report.sh - Summarize what strict database mode found in a suite run
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# VENTURE #98 step 4 runs every main-loop entry point that can reach the
# database on a fiber. Strict mode (VENTURE_DB_STRICT=log, see
# src/db/venture-database.c) writes one line for each database call a
# main-loop dispatch made on a plain stack:
#
#   STRICT<TAB>source name<TAB>frame frame ...
#
# where a frame is "symbol+0xoffset" when the dynamic linker knows the name
# (exported functions of shared libraries) or "/path/to/object+0xoffset"
# when it does not (everything linked statically into a test binary). This
# script resolves the second kind with addr2line, which reads the function
# names from the binary's symbol table, and groups the reports.
#
# A report is a "request route" when its frames pass through the web
# pipeline (libsoup's server, htmx-glib or venture_web_*): those are
# converted by step 4a, separately. Every other report is a timer or a
# completion, which step 4b/4c converted, and is expected to be none: the
# script exits 1 when there is any, and prints where each came from.
#
# Strict mode also writes a line for a GET route that wrote without being
# declared writing (VENTURE ticket #140; venture_web_writing_gets in
# src/web/venture-web-later.inc):
#
#   UNDECLARED<TAB>GET /pattern
#
# Each is listed with the test binaries that hit it, and any is a failure:
# the route is to be declared, so it takes the writer turn before its
# reads.

set -euo pipefail

usage () {
	cat <<'EOF'
Usage: db-strict-report.sh DIR
       db-strict-report.sh -h | --help | --license

Reads every DIR/*.strict file a `make strict-check` run left (one per test
binary), resolves the call sites and prints how many reports each kind
had: request routes (step 4a) and everything else (timers and background
completions, step 4b/4c), then every GET route that wrote without being
declared writing. Exits 1 when the second count is not zero, or when any
GET was undeclared.

Examples:
  db-strict-report.sh build/release/strict-results
  make strict-check
EOF
}

license () {
	cat <<'EOF'
db-strict-report.sh - Copyright (C) 2026 Zach Podbielniak
This program is free software: you can redistribute it and/or modify it
under the terms of the GNU Affero General Public License as published by
the Free Software Foundation, either version 3 of the License, or (at
your option) any later version. It is distributed WITHOUT ANY WARRANTY.
See <https://www.gnu.org/licenses/agpl-3.0.html>.
EOF
}

# Resolves one frame to "function library": a shared library's exported
# symbol as the dynamic linker named it, or a static function looked up in
# the object's symbol table. Unresolved frames stay as given. A test
# binary names itself as it was started (build/release/tests/NAME,
# relative), so the object path is looked up from the current directory,
# the tree's root, where `make strict-check` runs this.
#
# The answer is left in RESOLVED[frame] rather than printed: the function
# must run in this shell, not a $(...) subshell, or the cache is lost with
# the subshell and every frame of every report forks addr2line again. A
# full suite leaves over 100000 reports, and that cost hours.
declare -A RESOLVED=()

resolve_frame () {
	if [[ $# -ne 1 ]]
	then
		echo 'resolve_frame() requires 1 positional argument' >&2
		exit 2
	fi

	local frame="${1}"
	local object
	local offset
	local name
	local library='-'

	if [[ -n "${RESOLVED[${frame}]+set}" ]]
	then
		return
	fi
	name="${frame%%+0x*}"
	if [[ "${frame}" == *'('*')' ]]
	then
		library="${frame##*(}"
		library="${library%)}"
	elif [[ -f "${name}" ]]
	then
		object="${name}"
		library="$(basename "${object}")"
		offset="${frame##*+0x}"
		offset="0x${offset%%(*}"
		name="$(addr2line -f -e "${object}" "${offset}" 2>/dev/null | head -n 1)"
		if [[ -z "${name}" || "${name}" == '??' ]]
		then
			name="${frame}"
		fi
	fi
	RESOLVED["${frame}"]="${name} ${library}"
}

main () {
	if [[ $# -ne 1 ]]
	then
		usage >&2
		exit 2
	fi

	case "${1}" in
		-h|--help)
			usage
			exit 0
			;;
		--license)
			license
			exit 0
			;;
	esac

	local dir="${1}"
	local file
	local line
	local rest
	local links
	local source
	local frame
	local name
	local library
	local chain
	local callback
	local test_name
	local key
	local requests=0
	local others=0
	local undeclared=0
	local route
	local -A undeclared_routes=()
	local -A undeclared_tests=()
	local is_request
	local i
	local -a frames=()
	local -a names=()
	local -a libraries=()
	local -A other_sites=()
	local -A other_tests=()
	local -A request_tests=()

	if [[ ! -d "${dir}" ]]
	then
		echo "db-strict-report.sh: ${dir}: no such directory" >&2
		exit 2
	fi

	shopt -s nullglob
	for file in "${dir}"/*.strict
	do
		test_name="$(basename "${file}" .strict)"
		while IFS= read -r line
		do
			if [[ "${line}" == UNDECLARED$'\t'* ]]
			then
				route="${line#UNDECLARED$'\t'}"
				undeclared=$((undeclared + 1))
				undeclared_routes["${route}"]=$(( ${undeclared_routes["${route}"]:-0} + 1 ))
				undeclared_tests["${route}"]="${undeclared_tests["${route}"]:+${undeclared_tests["${route}"]} }${test_name}"
				continue
			fi
			[[ "${line}" == STRICT$'\t'* ]] || continue
			IFS=$'\t' read -r _ source rest <<< "${line}"
			read -r -a frames <<< "${rest}"
			names=()
			libraries=()
			for frame in "${frames[@]}"
			do
				resolve_frame "${frame}"
				read -r name library <<< "${RESOLVED[${frame}]}"
				names+=("${name}")
				libraries+=("${library}")
			done

			# Innermost first. Everything inside the first main-loop
			# dispatch frame is what that dispatch ran; the first frame
			# in there that is not GLib's or libsoup's is its callback.
			is_request=0
			chain=''
			links=0
			callback=''
			for ((i = 0; i < ${#names[@]}; i++))
			do
				name="${names[i]}"
				case "${name}" in
					g_main_dispatch*|g_main_context_dispatch*|g_main_context_iterate*|g_main_context_iteration*|g_main_loop_run*)
						break
						;;
					soup_server*|htmx_*|venture_web_*)
						is_request=1
						;;
				esac
				case "${libraries[i]}" in
					libglib-2.0*|libgobject-2.0*|libgio-2.0*|libsoup-3.0*)
						;;
					*)
						callback="${name}"
						if [[ "${name}" == venture_* && ${links} -lt 4 ]]
						then
							chain+="${chain:+ < }${name}"
							links=$((links + 1))
						fi
						;;
				esac
			done
			if [[ ${is_request} -eq 1 ]]
			then
				requests=$((requests + 1))
				request_tests["${test_name}"]=1
			else
				others=$((others + 1))
				key="${source} :: ${callback:-?} :: ${chain:-no venture frame}"
				other_sites["${key}"]=$(( ${other_sites["${key}"]:-0} + 1 ))
				other_tests["${key}"]="${other_tests["${key}"]:+${other_tests["${key}"]} }${test_name}"
			fi
		done < "${file}"
	done

	echo "strict-check: $((requests + others)) report(s)"
	echo "  request routes (step 4a): ${requests} in ${#request_tests[@]} test binaries"
	echo "  other dispatches: ${others}"
	echo "    (count  source :: dispatched callback :: first VENTURE frames, innermost first)"
	for key in "${!other_sites[@]}"
	do
		printf '    %5d  %s\n             in: %s\n' "${other_sites[${key}]}" "${key}" \
			"$(tr ' ' '\n' <<< "${other_tests[${key}]}" | sort -u | head -n 5 | tr '\n' ' ')"
	done
	echo "  undeclared writing GETs: ${undeclared} in ${#undeclared_routes[@]} route(s)"
	if [[ ${undeclared} -ne 0 ]]
	then
		echo "    (count  route: add each to venture_web_writing_gets, src/web/venture-web-later.inc)"
		for route in "${!undeclared_routes[@]}"
		do
			printf '    %5d  %s\n             in: %s\n' "${undeclared_routes[${route}]}" "${route}" \
				"$(tr ' ' '\n' <<< "${undeclared_tests[${route}]}" | sort -u | head -n 5 | tr '\n' ' ')"
		done
	fi
	if [[ ${others} -ne 0 || ${undeclared} -ne 0 ]]
	then
		exit 1
	fi
}

main "$@"
