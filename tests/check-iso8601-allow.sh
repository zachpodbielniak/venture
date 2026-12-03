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

set -euo pipefail

root="$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
allow="${root}/tests/iso8601-allow-list.txt"

declare -A reason_for=()
declare -A seen=()
fail=0

if [[ ! -f "${allow}" ]]
then
	printf 'missing %s\n' "${allow}" >&2
	exit 1
fi

while IFS=$'\t' read -r site reason || [[ -n "${site}" ]]
do
	if [[ -z "${site}" || "${site}" == \#* ]]
	then
		continue
	fi

	if [[ -z "${reason}" ]]
	then
		printf 'allow entry has no reason: %s\n' "${site}" >&2
		exit 1
	fi

	reason_for["${site}"]="${reason}"
done < "${allow}"

while IFS= read -r hit
do
	file="${hit%%:*}"
	rest="${hit#*:}"
	line="${rest%%:*}"
	rel="${file#"${root}/"}"
	site="${rel}:${line}"
	seen["${site}"]=1

	if [[ -z "${reason_for[${site}]+x}" ]]
	then
		printf 'not allowed: %s\n' "${site}" >&2
		fail=1
	fi
done < <(grep -n -F 'g_date_time_format_iso8601(' -r "${root}/src" --include='*.c' --include='*.h' --include='*.inc' || true)

for site in "${!reason_for[@]}"
do
	if [[ -z "${seen[${site}]+x}" ]]
	then
		printf 'stale allow entry: %s\n' "${site}" >&2
		fail=1
	fi
done

if [[ "${fail}" -ne 0 ]]
then
	exit 1
fi

printf 'ok iso8601 allow-list (%s sites)\n' "${#reason_for[@]}"
