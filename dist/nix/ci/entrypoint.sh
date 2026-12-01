#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 AnnsAnn
# SPDX-License-Identifier: LGPL-2.1-only

set -euo pipefail

riot_dir="${RIOT_DIR:-/src/riot}"
flake_dir="${NIX_FLAKE:-/opt/riot-flake}"
result_dir="${RESULT_DIR:-/results}"

mkdir -p "${result_dir}" "${DLCACHE_DIR:-/cache/dlcache}" \
    "${CCACHE_DIR:-/cache/ccache}" "${GIT_CACHE_DIR:-/cache/gitcache}"
cd "${riot_dir}"

export NIX_FLAKE="${flake_dir}"
exec nix develop "${flake_dir}#default" --command \
    python3 "${riot_dir}/dist/nix/ci/run_murdock_builds.py" \
    --riot-dir "${riot_dir}" --result-dir "${result_dir}" "$@"
