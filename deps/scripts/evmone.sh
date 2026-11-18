#!/bin/bash -e

EVMONE_VERSION="0.24.0"
EVMONE_ROOT="${DEPS_SRC}/evmone-v${EVMONE_VERSION}"

fetch_evmone() {
  echo "-- Fetching EVMOne..."
  git clone --recurse-submodules --depth 1 --branch "v${EVMONE_VERSION}" https://github.com/ipsilon/evmone "${EVMONE_ROOT}"
  echo "-- EVMOne fetched"
}

config_evmone() {
  echo "-- Configuring EVMOne..."
  cmake -S "${EVMONE_ROOT}" -B "${EVMONE_ROOT}/build-tests" \
    -DCMAKE_INSTALL_LIBDIR=lib -DBUILD_SHARED_LIBS=ON -DEVMONE_TOOLS=ON -DEVMONE_TESTING=ON
  cmake --build "${EVMONE_ROOT}/build-tests" --target evmone-unittests --parallel "$(nproc)"
  "${EVMONE_ROOT}/build-tests/bin/evmone-unittests"
  cd "${DEPS_ROOT}"
  echo "-- EVMOne configured"
}

build_evmone() {
  echo "-- Building EVMOne..."
  if [ ! -d "${EVMONE_ROOT}/build" ]; then mkdir "${EVMONE_ROOT}/build"; fi
  cd "${EVMONE_ROOT}/build"
  cmake -DCMAKE_INSTALL_PREFIX="${DEPS_INSTALL}" -DCMAKE_INSTALL_LIBDIR=lib \
    -DBUILD_SHARED_LIBS=OFF -DEVMONE_TOOLS=OFF -DEVMONE_TESTING=OFF ..
  cmake --build . -- -j$(nproc)
  cd "${DEPS_ROOT}"
  echo "-- EVMOne built"
}

install_evmone() {
  echo "-- Installing EVMOne..."
  if [ ! -d "${EVMONE_ROOT}/build" ]; then mkdir "${EVMONE_ROOT}/build"; fi
  cd "${EVMONE_ROOT}/build"
  cmake --install .
  cp -a "${EVMONE_ROOT}/evmc/include/evmc" "${DEPS_INSTALL}/include/"
  cp "${DEPS_INSTALL}/lib/libevmone.a" "${DEPS_INSTALL}/lib/libevmone-core.a"
  cp "${DEPS_INSTALL}/lib/libevmone-standalone.a" "${DEPS_INSTALL}/lib/libevmone.a"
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

