# SPDX-FileCopyrightText: 2026 AnnsAnn
# SPDX-License-Identifier: LGPL-2.1-only

FROM docker.io/nixos/nix:latest

ENV NIX_CONFIG="experimental-features = nix-command flakes" \
    NIX_FLAKE=/opt/riot-flake \
    RIOT_DIR=/src/riot \
    RESULT_DIR=/results \
    DLCACHE_DIR=/cache/dlcache \
    CCACHE_DIR=/cache/ccache

# Keep the flake separate from the writable build tree. Without a .git
# directory, nested `nix develop` calls would otherwise copy build artifacts
# into the Nix store every time the source tree changes.
# Copy only flake inputs needed by the development shells before the expensive
# prefetch. Application and runner changes can then reuse this image layer.
COPY flake.nix flake.lock /opt/riot-flake/
COPY dist/nix/toolchains.nix dist/nix/vera.nix dist/nix/git-cache.nix \
    /opt/riot-flake/dist/nix/
COPY dist/nix/python /opt/riot-flake/dist/nix/python

# Realize the default development shell while building the image. Target
# shells reuse most of these packages and are entered automatically per build.
RUN nix develop /opt/riot-flake#default --command true
# RIOT's Murdock helper and several build scripts use /bin/bash explicitly.
RUN nix develop /opt/riot-flake#default --command \
    bash -c 'ln -sf "$(command -v bash)" /bin/bash'

ARG SOURCE_COMMIT=unknown
ENV SOURCE_COMMIT=${SOURCE_COMMIT} \
    GIT_CACHE_DIR=/cache/gitcache
COPY . /opt/riot-flake
RUN mkdir -p /src /results /cache/dlcache /cache/ccache /cache/gitcache \
    && cp -a /opt/riot-flake /src/riot
COPY dist/nix/ci/entrypoint.sh /usr/local/bin/riot-nix-ci
RUN chmod 0755 /usr/local/bin/riot-nix-ci \
    /src/riot/dist/nix/ci/dwq-localjob \
    /src/riot/dist/nix/ci/run_murdock_builds.py

WORKDIR /src/riot
ENTRYPOINT ["/usr/local/bin/riot-nix-ci"]
