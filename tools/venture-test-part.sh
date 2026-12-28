#!/usr/bin/env bash
# venture-test-part.sh - Run one part of a test binary, or check its parts.
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Part K of N runs the cases K, K+N, K+2N... of the binary's own list, so a
# new case needs no entry anywhere. A case /a runs together with /a/b, and
# counts once, because GLib runs both for -p /a.
#
# Usage: venture-test-part.sh run <binary> <part> <parts>
#        venture-test-part.sh check <binary> <log>...
#
# check compares the cases that the logs report with the binary's own list,
# and fails when one is missing or was run twice.

set -euo pipefail

list_cases () {
    # Newer GLib prints each path as a TAP comment, older GLib bare.
    "${1}" -l | sed -n 's|^\(# \)\{0,1\}\(/.*\)$|\2|p'
}

cases_that_no_other_case_runs () {
    awk '{ listed[$0] = 1; path[NR] = $0 }
        END {
            for (i = 1; i <= NR; i++) {
                above = path[i]
                runs_with_another = 0
                while (sub("/[^/]*$", "", above) && above != "")
                    if (above in listed) runs_with_another = 1
                if (!runs_with_another) print path[i]
            }
        }'
}

run_part () {
    local binary="${1}"
    local part="${2}"
    local parts="${3}"
    local cases
    local -a selected=()

    cases="$(list_cases "${binary}")"
    mapfile -t selected < <(cases_that_no_other_case_runs <<< "${cases}" \
        | awk -v part="${part}" -v parts="${parts}" \
            '(NR - 1) % parts == part - 1 { print "-p"; print }')
    if [[ ${#selected[@]} -eq 0 ]]
    then
        echo "venture-test-part: ${binary} has no case for part ${part} of ${parts}"
        exit 1
    fi
    exec "${binary}" --tap "${selected[@]}"
}

check_parts () {
    local binary="${1}"
    local difference
    local listed
    local reported

    shift
    listed="$(list_cases "${binary}" | sort)"
    reported="$(sed -n 's|^\(not \)\{0,1\}ok [0-9]* \(/[^ ]*\).*|\2|p' "${@}" | sort)"
    if ! difference="$(diff <(echo "${listed}") <(echo "${reported}"))"
    then
        echo "venture-test-part: the parts of ${binary} did not run each case once"
        echo '(<: listed but not run, >: run twice or not listed)'
        echo "${difference}"
        exit 1
    fi
}

main () {
    if [[ $# -eq 4 && "${1}" == run ]]
    then
        run_part "${2}" "${3}" "${4}"
    elif [[ $# -ge 3 && "${1}" == check ]]
    then
        shift
        check_parts "${@}"
    else
        echo 'venture-test-part.sh run <binary> <part> <parts>'
        echo 'venture-test-part.sh check <binary> <log>...'
        exit 1
    fi
}

main "${@}"
