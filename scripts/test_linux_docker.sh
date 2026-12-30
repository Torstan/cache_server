#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO_ROOT=$(cd "$SCRIPT_DIR/.." && pwd)

if ! command -v docker >/dev/null 2>&1; then
  echo "Error: docker is required to run Linux verification ('make test-linux')." >&2
  exit 1
fi
if ! docker info >/dev/null 2>&1; then
  echo "Error: Docker daemon is not running. Start Docker and retry 'make test-linux'." >&2
  exit 1
fi

DOCKERFILE_CONTENT=$(cat <<'EOF'
FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
      ca-certificates \
      clang \
      clang-format \
      clang-tidy \
      cmake \
      libclang-rt-18-dev \
      llvm \
      lsof \
      make \
      ninja-build \
      python3 \
      rsync \
      tcl \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /work
EOF
)

hash_string() {
  if command -v shasum >/dev/null 2>&1; then
    printf '%s' "$1" | shasum -a 256 | cut -c1-12
  elif command -v sha256sum >/dev/null 2>&1; then
    printf '%s' "$1" | sha256sum | cut -c1-12
  else
    printf '%s' "$1" | cksum | awk '{print $1}'
  fi
}

PLATFORM_ARGS=()
PLATFORM_TAG="native"
if [ -n "${LINUX_TEST_PLATFORM:-}" ]; then
  PLATFORM_ARGS=(--platform "${LINUX_TEST_PLATFORM}")
  PLATFORM_TAG=$(printf '%s' "${LINUX_TEST_PLATFORM}" | tr '/:' '--')
fi

IMAGE_HASH=$(hash_string "${DOCKERFILE_CONTENT}:${PLATFORM_TAG}")
IMAGE_TAG="${LINUX_TEST_IMAGE:-cache-server-linux-ci:ubuntu24.04-${PLATFORM_TAG}-${IMAGE_HASH}}"

REPO_HASH=$(hash_string "${REPO_ROOT}")
VOLUME_NAME="${LINUX_TEST_VOLUME:-cache-server-linux-work-${PLATFORM_TAG}-${REPO_HASH}}"
FUZZ_TIME_VAL="${FUZZ_TIME:-20}"

if [ "${LINUX_TEST_CLEAN:-0}" = "1" ]; then
  docker volume rm -f "${VOLUME_NAME}" >/dev/null 2>&1 || true
fi

if [ "${LINUX_TEST_REBUILD:-0}" = "1" ] || ! docker image inspect "${IMAGE_TAG}" >/dev/null 2>&1; then
  echo "[test-linux] Building Ubuntu 24.04 verification image ${IMAGE_TAG}..." >&2
  printf '%s\n' "${DOCKERFILE_CONTENT}" | \
    docker build ${PLATFORM_ARGS[@]+"${PLATFORM_ARGS[@]}"} -t "${IMAGE_TAG}" -
fi

echo "[test-linux] Running Linux Ubuntu 24.04 Clang verification in ${IMAGE_TAG} (volume=${VOLUME_NAME})..." >&2

CONTAINER_NAME="cache-server-linux-$$-$(date +%s)"
cleanup_container() {
  docker rm -f "${CONTAINER_NAME}" >/dev/null 2>&1 || true
}
trap cleanup_container EXIT INT TERM

docker run --rm --init \
  --name "${CONTAINER_NAME}" \
  ${PLATFORM_ARGS[@]+"${PLATFORM_ARGS[@]}"} \
  --cap-add=SYS_PTRACE \
  --security-opt seccomp=unconfined \
  -v "${REPO_ROOT}:/src:ro" \
  -v "${VOLUME_NAME}:/work" \
  -e CC=clang \
  -e CXX=clang++ \
  -e FUZZ_CXX=clang++ \
  -e FUZZ_TIME="${FUZZ_TIME_VAL}" \
  -e TEST_SERIAL="${TEST_SERIAL:-0}" \
  -e LINUX_PARALLEL_JOBS="${LINUX_PARALLEL_JOBS:-}" \
  -e LINT_NO_CACHE="${LINT_NO_CACHE:-0}" \
  "${IMAGE_TAG}" \
  bash -euo pipefail -c '
    mkdir -p /work
    rsync -a --delete \
      --exclude="/build/" \
      --exclude="/build-*/" \
      --exclude="/.git/" \
      --exclude="/.codegraph/" \
      --exclude="/work/" \
      /src/ /work/
    cd /work
    python3 -B scripts/run_test_gate.py --mode=linux
  ' &
DOCKER_PID=$!
wait "${DOCKER_PID}"
