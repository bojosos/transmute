#!/usr/bin/env bash
# Install Clang on the Ubuntu runner. llvm.sh already refreshes the APT indexes.
set -euo pipefail

# The preconfigured Microsoft product feed is unrelated to these builds.
# A transient 403 there otherwise aborts llvm.sh's apt-get update. Temporarily
# set aside just that feed on hosted runners, retaining all signature checks.
feeds=()
restore_feeds() {
    for feed in "${feeds[@]}"; do
        sudo mv -- "$feed.transmute-disabled" "$feed"
    done
}
trap restore_feeds EXIT
if [[ ${RUNNER_ENVIRONMENT:-} == github-hosted ]]; then
    for feed in /etc/apt/sources.list.d/microsoft-prod.{list,sources}; do
        if [[ -f $feed && ! -e $feed.transmute-disabled ]] && grep -Fq 'packages.microsoft.com/ubuntu/' "$feed"; then
            sudo mv -- "$feed" "$feed.transmute-disabled"
            feeds+=("$feed")
        fi
    done
fi

wget -q --tries=3 -O "$RUNNER_TEMP/llvm.sh" https://apt.llvm.org/llvm.sh
sudo bash "$RUNNER_TEMP/llvm.sh" 21
