#!/bin/bash -e

EVMONE_VERSION="0.24.0"
EVMONE_SOURCE_COMMIT="2a4decd05b7e088b2da0e1f1924f8968e14e3586"
EVMONE_ROOT="${DEPS_SRC}/evmone-v${EVMONE_VERSION}"

verify_evmone_source() {
  local commit tracked_changes submodules
  commit=$(git -C "${EVMONE_ROOT}" rev-parse HEAD) || return
  if [[ "$commit" != "$EVMONE_SOURCE_COMMIT" ]]; then
    printf 'EVMOne source commit must be %s (found %s)\n' "$EVMONE_SOURCE_COMMIT" "$commit" >&2
    return 1
  fi
  tracked_changes=$(git -C "${EVMONE_ROOT}" status --porcelain=v1 --untracked-files=no --ignore-submodules=none) || return
  if [[ -n "$tracked_changes" ]]; then
    printf 'EVMOne source has modified tracked files\n' >&2
    return 1
  fi
  submodules=$(git -C "${EVMONE_ROOT}" submodule status --recursive) || return
  if grep -Eq '^[-+U]' <<< "$submodules"; then
    printf 'EVMOne submodules must match their recorded commits\n' >&2
    return 1
  fi
  if ! grep -Eq 'EVMC_ABI_VERSION[[:space:]]*=[[:space:]]*19([^0-9]|$)' \
      "${EVMONE_ROOT}/evmc/include/evmc/evmc.h"; then
    printf 'EVMOne requires the vendored EVMC ABI 19 header\n' >&2
    return 1
  fi
}

fetch_evmone() {
  echo "-- Fetching EVMOne..."
  git clone --recurse-submodules --depth 1 --branch "v${EVMONE_VERSION}" https://github.com/ipsilon/evmone "${EVMONE_ROOT}" || return
  verify_evmone_source || return
  echo "-- EVMOne fetched"
}

config_evmone() {
  verify_evmone_source || return
  echo "-- Configuring EVMOne..."
  cmake -S "${EVMONE_ROOT}" -B "${EVMONE_ROOT}/build-tests" \
    -DCMAKE_INSTALL_LIBDIR=lib -DBUILD_SHARED_LIBS=ON -DEVMONE_TOOLS=ON -DEVMONE_TESTING=ON
  cmake --build "${EVMONE_ROOT}/build-tests" --target evmone-unittests --parallel "$(nproc)"
  "${EVMONE_ROOT}/build-tests/bin/evmone-unittests"
  cd "${DEPS_ROOT}"
  echo "-- EVMOne configured"
}

build_evmone() {
  verify_evmone_source || return
  echo "-- Building EVMOne..."
  if [ ! -d "${EVMONE_ROOT}/build" ]; then mkdir "${EVMONE_ROOT}/build"; fi
  cd "${EVMONE_ROOT}/build"
  cmake -DCMAKE_INSTALL_PREFIX="${DEPS_INSTALL}" -DCMAKE_INSTALL_LIBDIR=lib \
    -DBUILD_SHARED_LIBS=OFF -DEVMONE_TOOLS=OFF -DEVMONE_TESTING=OFF ..
  cmake --build . -- -j$(nproc)
  cd "${DEPS_ROOT}"
  echo "-- EVMOne built"
}

install_evmone_osaka() {
  local build="${EVMONE_ROOT}/build"
  local intx_config intx_header blst_archive blst_library headers header
  intx_config=$(sed -n 's/^intx_DIR:PATH=//p' "$build/CMakeCache.txt") || return
  if [[ -z "$intx_config" || "$intx_config" == *$'\n'* ]]; then
    printf 'EVMOne requires exactly one configured intx package\n' >&2
    return 1
  fi
  intx_header="$intx_config/../../../include/intx/intx.hpp"
  blst_archive="$build/deps/src/v0.3.17.tar.gz"
  blst_library="$build/deps/src/blst/libblst.a"
  if ! printf '%s  %s\n' \
      1326cfff3c13b5498d2b41e49411f81834918af80c4f6798bcc845de4727a5f3 "$intx_header" \
      c3fef37b566b67419703b2bbb648e15176276af9a880c22aa8f5f2e8cecc2e4d "$blst_archive" \
      | sha256sum --check --status || [[ ! -s "$blst_library" ]]; then
    printf 'EVMOne Osaka requires the pinned intx header and BLST archive/runtime\n' >&2
    return 1
  fi
  headers=$(git -C "$EVMONE_ROOT" ls-files -- lib/evmone_precompiles) || return
  if [[ -L "${DEPS_INSTALL}/include/intx" || -L "${DEPS_INSTALL}/include/evmone_precompiles" ]]; then
    printf 'Refusing to replace a symlinked Osaka include directory\n' >&2
    return 1
  fi
  while IFS= read -r header; do
    case "$header" in
      *.h|*.hpp)
        install -D -m 0644 "$EVMONE_ROOT/$header" "${DEPS_INSTALL}/include/${header#lib/}" || return
        ;;
    esac
  done <<< "$headers"
  install -D -m 0644 "$intx_header" "${DEPS_INSTALL}/include/intx/intx.hpp" || return
  install -D -m 0644 "$blst_library" "${DEPS_INSTALL}/lib/libblst.a" || return
}

install_evmone() {
  verify_evmone_source || return
  local vendored_evmc="${EVMONE_ROOT}/evmc/include/evmc"
  local installed_evmc="${DEPS_INSTALL:?}/include/evmc"
  local header
  if [[ -L "$installed_evmc" ]]; then
    printf 'Refusing to replace a symlinked EVMC include directory\n' >&2
    return 1
  fi
  echo "-- Installing EVMOne..."
  if [ ! -d "${EVMONE_ROOT}/build" ]; then mkdir "${EVMONE_ROOT}/build"; fi
  cd "${EVMONE_ROOT}/build"
  install_evmone_osaka || return
  cmake --install . || return
  cp -a "$vendored_evmc" "${DEPS_INSTALL}/include/" || return
  cp "${DEPS_INSTALL}/lib/libevmone.a" "${DEPS_INSTALL}/lib/libevmone-core.a" || return
  cp "${DEPS_INSTALL}/lib/libevmone-standalone.a" "${DEPS_INSTALL}/lib/libevmone.a" || return
  # ABI 19 supplies these headers through evmone and has no separate EVMC package.
  for header in "$installed_evmc/"*; do
    if [[ ! -e "$vendored_evmc/${header##*/}" ]]; then
      rm -f -- "$header" || return
    fi
  done
  rm -f -- "${DEPS_INSTALL}/lib/"libevmc*.a "${DEPS_INSTALL}/lib/"libevmc*.so* || return
  rm -rf -- "${DEPS_INSTALL}/lib/cmake/evmc" || return
  cd "${DEPS_ROOT}"
  echo "-- EVMOne installed"
}

clean_evmone() {
  echo "-- Cleaning EVMOne..."
  if [ ! -d "${EVMONE_ROOT}/build" ]; then mkdir "${EVMONE_ROOT}/build"; fi
  cd "${EVMONE_ROOT}/build"
  cmake --build . --target clean
  cd "${DEPS_ROOT}"
  echo "-- EVMOne cleaned"
}

remove_evmone() {
  echo "-- Removing EVMOne..."
  rm -rf "${EVMONE_ROOT}"
  echo "-- EVMOne removed"
}

