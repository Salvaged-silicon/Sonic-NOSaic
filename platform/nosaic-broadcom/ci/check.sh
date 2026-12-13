#!/bin/bash
# Fast checks for this project's own files: no SDK, no build, a few seconds.
# CI's "check" job runs exactly this; run it locally before pushing.
#   platform/nosaic-broadcom/ci/check.sh
#
# Covers what CI can't otherwise see until the code is on the switch: shell
# scripts that busybox or bash would refuse, platform Python that would
# fail to import under pmon, the device JSON, and the nbi-build tool.
set -uo pipefail
cd "$(dirname "$0")/../../.."          # repo root
P=platform/nosaic-broadcom
DEVS=(device/cisco/x86_64-cisco_n3172tq-r0 device/arista/x86_64-arista_7050tx_64-r0)
rc=0
bad() { echo "::error::$*"; rc=1; }

# Shell scripts, by interpreter. The switch runs busybox ash, which is close
# to dash, so dash -n stands in for it.
sh_files=(); bash_files=()
for f in $(git ls-files "$P/tools" "$P/kernel-modules" "${DEVS[@]}"); do
    case "$(head -1 "$f")" in
        '#!'*bash*) bash_files+=("$f") ;;
        '#!'*sh*)   sh_files+=("$f") ;;
    esac
done
for f in "${bash_files[@]}"; do bash -n "$f" || bad "bash syntax: $f"; done
for f in "${sh_files[@]}"; do dash -n "$f" || bad "sh syntax: $f"; done
echo "shell syntax: ${#sh_files[@]} sh, ${#bash_files[@]} bash"

# shellcheck: errors fail the check; warnings are listed but don't (the
# scripts predate this check and target busybox, where some warnings
# don't apply).
if command -v shellcheck >/dev/null; then
    n=$(shellcheck -S warning -f gcc "${sh_files[@]}" "${bash_files[@]}" | wc -l)
    if shellcheck -S error "${sh_files[@]}" "${bash_files[@]}"; then
        echo "shellcheck: no errors; $n warnings (not enforced)"
    else
        bad "shellcheck found errors"
    fi
else
    echo "shellcheck: not installed, skipped"
fi

# Platform Python (sonic_platform, plugins): must at least compile.
py=$(git ls-files "${DEVS[@]}" | grep '\.py$')
if [ -n "$py" ]; then
    python3 -m py_compile $py || bad "platform Python doesn't compile"
    echo "python: $(echo "$py" | wc -l) files compile"
fi

# Device JSON (platform.json, pmon_daemon_control.json, ...).
for f in $(git ls-files "${DEVS[@]}" | grep '\.json$'); do
    python3 -m json.tool "$f" >/dev/null || bad "invalid JSON: $f"
done

# nbi-build (Go).
if command -v go >/dev/null; then
    (cd "$P/tools/nbi-build" && go vet ./... && go build -o /dev/null .) || bad "nbi-build: go vet/build failed"
    echo "nbi-build: vet and build ok"
else
    echo "go: not installed, nbi-build skipped"
fi

# Lab-only files hold real addresses; they must never be tracked.
for f in "$P/tools/lab/lab.env" "$P/tools/sonic-userspace/cfg_db.local.txt"; do
    git ls-files --error-unmatch "$f" >/dev/null 2>&1 && bad "$f is tracked; it holds lab addresses"
done
# The 7050TX-64's wiring is read off the vendor's software per switch and,
# as in NOSaic, never shipped: its generated files must stay untracked.
A=device/arista/x86_64-arista_7050tx_64-r0
for f in "$A/platform.json" "$A/Arista-7050TX-64/port_config.ini" \
         "$P/tools/sonic-userspace/cfg_db-a7050tx64.txt" \
         $(git ls-files "$A/Arista-7050TX-64" | grep '\.config\.bcm$'); do
    git ls-files --error-unmatch "$f" >/dev/null 2>&1 && bad "$f is tracked; it is generated vendor-derived wiring"
done

[ $rc = 0 ] && echo "CHECK: OK" || echo "CHECK: FAILED"
exit $rc
