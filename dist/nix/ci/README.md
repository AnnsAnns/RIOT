# Nix full-build CI container

This directory packages RIOT's Nix development environments in a container and
runs the existing `dist/tools/compile_test/compile_like_murdock.py` build
script. The CI host only needs Docker or Podman; it does not need Nix.

The default run builds **every application for every supported board** with the
GNU toolchain, then builds the additional LLVM board matrix listed in
`.murdock`. Boards marked as having insufficient memory are still compiled with
Murdock's `RIOTNOLINK=1` behavior rather than skipped. This full nightly-style
run needs substantial CPU time, memory, disk space, and network access. Build
failures do not stop the run. An `x86_64` Linux host is required for the full
matrix because several vendor toolchains are only available for that platform.

## Build the image

Run these commands from the repository root on the `nix_ci_test` branch:

```sh
docker build \
    --file dist/nix/ci/Dockerfile \
    --build-arg SOURCE_COMMIT="$(git rev-parse HEAD)" \
    --tag riot-nix-ci \
    .
```

The image realizes the default Nix development shell during the build. The
resulting image is large (about 22 GB for the tested `x86_64` configuration);
allow additional space for downloads, compiler caches, and results. Keep the
`SOURCE_COMMIT` argument so the report identifies the tested source even though
the Git metadata is excluded from the container build context.

## Run the full build

```sh
mkdir -p nix-ci-results nix-ci-cache
docker run --rm \
    --name riot-nix-ci \
    --volume "$PWD/nix-ci-results:/results" \
    --volume "$PWD/nix-ci-cache:/cache" \
    --env JOBS="$(nproc)" \
    riot-nix-ci
```

The cache volume is optional but recommended. It preserves downloaded package
sources, git-cache-rs repositories, and compiler cache data between runs. The
container exits successfully only if the compile script and all recorded builds
succeed. A failed build still
produces a complete report.

Podman accepts the same commands; replace `docker` with `podman`.

## Parallel full build on a 128-core server

Run the parallel wrapper from the repository root:

```sh
./dist/nix/ci/run_sharded.sh
```

It defaults to **16 containers with `JOBS=8` each**, using up to 128 cores.
Applications are distributed deterministically in round-robin order. Every
container has an independent source tree, build directory, result directory,
and cache. The container image layers are shared.

Override the defaults or use Podman when needed:

```sh
SHARDS=32 JOBS=4 ./dist/nix/ci/run_sharded.sh
CONTAINER_TOOL=podman SHARDS=16 JOBS=8 ./dist/nix/ci/run_sharded.sh
```

For useful CPU utilization, keep `SHARDS * JOBS` close to the available core
count. Static sharding cannot perfectly balance application build times.
Additional runner arguments are forwarded to every shard, for example:

```sh
./dist/nix/ci/run_sharded.sh --toolchain gnu --no-nightly
```

The wrapper builds the image, starts all shards, waits for them, and writes a
merged top-level report. Individual reports remain in `nix-ci-results/shard-N/`.
Use a separate `RESULT_DIR` or `CACHE_DIR` to change the output locations.

## Reports

The results directory contains:

- `report.md`: summary, run metadata, and tables of every passed, failed, and
  skipped application/board combination, with links to individual logs.
- `report.json`: the same results and metadata in machine-readable form.
- `results.jsonl`: one completed result per line, flushed while the build runs
  so partial results remain available if the container is stopped.
- `output.txt`: complete output from both `compile_like_murdock.py` runs, with
  banners separating the GNU and LLVM sections.
- `logs/`: output for each individual application/board/toolchain build. Failed
  build logs contain the complete compiler output.

The report includes the source commit, SHA-256 hash of `flake.lock`, Nix version,
exact command, duration, and compile-script exit code. The full log and unmatched
runner output are retained to diagnose failures outside an individual build.

## Smaller runs and other options

Pass options after the image name. For example, first check the setup with one
application and board:

```sh
docker run --rm \
    --volume "$PWD/nix-ci-results:/results" \
    --volume "$PWD/nix-ci-cache:/cache" \
    --env JOBS="$(nproc)" \
    riot-nix-ci \
    --apps examples/basic/hello-world --boards native64
```

Build selected applications or boards:

```sh
docker run --rm \
    --volume "$PWD/nix-ci-results:/results" \
    riot-nix-ci \
    --apps examples/basic/hello-world tests/sys/shell \
    --boards native64 samr21-xpro
```

Run only the GNU or additional Murdock LLVM matrix, or disable nightly mode:

```sh
docker run --rm -v "$PWD/nix-ci-results:/results" riot-nix-ci --toolchain gnu
docker run --rm -v "$PWD/nix-ci-results:/results" riot-nix-ci --toolchain llvm
docker run --rm -v "$PWD/nix-ci-results:/results" riot-nix-ci --no-nightly
```

When `--boards` is supplied explicitly, the same board list is used for every
selected toolchain. Otherwise GNU uses all boards and LLVM uses
`TEST_BOARDS_LLVM_COMPILE` from `.murdock`.

`JOBS` controls parallelism inside each compilation and defaults to 4. The
`NIGHTLY=0` environment variable has the same effect as `--no-nightly`.
`RESULT_DIR`, `RIOT_DIR`, and `NIX_FLAKE` default to `/results`, `/src/riot`, and
`/opt/riot-flake` respectively.

## Implementation notes

The container enters the default Nix shell to provide Python and the base tools.
The runner sets `BUILD_IN_NIX=1` for the actual build, so every make invocation
uses RIOT's automatic `NIX_ENV` selection and enters the appropriate target Nix
shell. The pristine flake is separate from the writable source tree to prevent
build artifacts from changing the flake source hash between builds.

Murdock's `dwq-localjob` command is replaced by a small local shim that executes
the requested native test command directly. Native test failures are propagated
as failed jobs. No distributed queue, Redis server, or hardware test worker is
required. Cross-compilation is performed, but tests on physical boards are not
run.
