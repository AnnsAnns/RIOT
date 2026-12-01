#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 AnnsAnn
# SPDX-License-Identifier: LGPL-2.1-only

set -euo pipefail

riot_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
cd "${riot_dir}"

shards="${SHARDS:-16}"
jobs="${JOBS:-8}"
image="${IMAGE:-riot-nix-ci}"
tool="${CONTAINER_TOOL:-docker}"
result_dir="${RESULT_DIR:-${riot_dir}/nix-ci-results}"
cache_dir="${CACHE_DIR:-${riot_dir}/nix-ci-cache}"

case "${shards}" in
    ''|*[!0-9]*) echo "SHARDS must be a positive integer" >&2; exit 2 ;;
esac
case "${jobs}" in
    ''|*[!0-9]*) echo "JOBS must be a positive integer" >&2; exit 2 ;;
esac
if [ "${shards}" -lt 1 ] || [ "${jobs}" -lt 1 ]; then
    echo "SHARDS and JOBS must be at least 1" >&2
    exit 2
fi

result_dir="$(realpath -m "${result_dir}")"
cache_dir="$(realpath -m "${cache_dir}")"
mkdir -p "${result_dir}" "${cache_dir}"

"${tool}" build \
    --file dist/nix/ci/Dockerfile \
    --build-arg SOURCE_COMMIT="$(git rev-parse HEAD)" \
    --tag "${image}" \
    .

pids=()
names=()
# shellcheck disable=SC2329 # invoked by the trap below
stop_containers() {
    for name in "${names[@]}"; do
        "${tool}" stop "${name}" >/dev/null 2>&1 || true
    done
}
trap 'stop_containers; exit 130' INT TERM

for ((index = 1; index <= shards; index++)); do
    name="riot-nix-ci-$$-${index}"
    names+=("${name}")
    mkdir -p "${result_dir}/shard-${index}" "${cache_dir}/shard-${index}"
    "${tool}" run --rm \
        --name "${name}" \
        --volume "${result_dir}/shard-${index}:/results" \
        --volume "${cache_dir}/shard-${index}:/cache" \
        --env JOBS="${jobs}" \
        "${image}" \
        --shard "${index}/${shards}" "$@" &
    pids+=("$!")
done

status=0
for pid in "${pids[@]}"; do
    if ! wait "${pid}"; then
        status=1
    fi
done
trap - INT TERM

if ! "${tool}" run --rm \
    --volume "${result_dir}:/results" \
    "${image}" \
    --merge-reports --shard-count "${shards}"; then
    status=1
fi

printf '\nCombined report: %s\n' "${result_dir}/report.md"
exit "${status}"
