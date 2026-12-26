#!/bin/bash -e

COMETBFT_VERSION="0.38.19-keccak256"
# v${COMETBFT_VERSION} is a branch and can move, so the exact commit is fetched.
COMETBFT_SOURCE_COMMIT="681cc457f30c903d9a23a99839c2871eed4e4495"
COMETBFT_ROOT="${DEPS_SRC}/cometbft"

verify_cometbft_source() {
  local commit tracked_changes
  commit=$(git -C "${COMETBFT_ROOT}" rev-parse HEAD) || return
  if [[ "$commit" != "$COMETBFT_SOURCE_COMMIT" ]]; then
    printf 'CometBFT source commit must be %s (found %s)\n' "$COMETBFT_SOURCE_COMMIT" "$commit" >&2
    return 1
  fi
  tracked_changes=$(git -C "${COMETBFT_ROOT}" status --porcelain=v1 --untracked-files=no) || return
  if [[ -n "$tracked_changes" ]]; then
    printf 'CometBFT source has modified tracked files\n' >&2
    return 1
  fi
}

download_cometbft() {
  git -c init.defaultBranch=main init --quiet "${COMETBFT_ROOT}" || return
  git -C "${COMETBFT_ROOT}" remote add origin https://github.com/applayerlabs/cometbft || return
  git -C "${COMETBFT_ROOT}" fetch --depth 1 origin "${COMETBFT_SOURCE_COMMIT}" || return
  git -C "${COMETBFT_ROOT}" checkout --quiet --detach FETCH_HEAD || return
  verify_cometbft_source || return
}

fetch_cometbft() {
  echo "-- Fetching CometBFT..."
  # Like git clone, refuse to reuse a directory that has something in it.
  if [[ -n "$(ls -A "${COMETBFT_ROOT}" 2>/dev/null)" ]]; then
    printf 'CometBFT source directory already exists and is not empty: %s\n' "${COMETBFT_ROOT}" >&2
    return 1
  fi
  # Like git clone, remove the new directory when the download fails.
  if ! download_cometbft; then
    rm -rf "${COMETBFT_ROOT}"
    return 1
  fi
  echo "-- Fetched CometBFT"
}

build_cometbft() {
  verify_cometbft_source || return
  echo "-- Building CometBFT..."
  cd "${COMETBFT_ROOT}"
  make build
  cd "${DEPS_ROOT}"
  echo "-- Built CometBFT"
}

install_cometbft() {
  verify_cometbft_source || return
  echo "-- Installing CometBFT..."
  if [ ! -d "${DEPS_INSTALL}/bin" ]; then mkdir -p "${DEPS_INSTALL}/bin"; fi
  cp "${COMETBFT_ROOT}/build/cometbft" "${DEPS_INSTALL}/bin/cometbft-bdk"
  echo "-- Installed CometBFT"
}

clean_cometbft() {
  echo "-- Cleaning CometBFT..."
  cd "${COMETBFT_ROOT}"
  rm -rf "${COMETBFT_ROOT}/build"
  cd "${DEPS_ROOT}"
  echo "-- Cleaned CometBFT"
}

remove_cometbft() {
  echo "-- Removing CometBFT..."
  rm -rf "${COMETBFT_ROOT}"
  echo "-- Removed CometBFT"
}

