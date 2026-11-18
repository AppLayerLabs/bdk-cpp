# NoExp:
# debugging grpc server shutdown crashes
# remove        ###--experimental_allow_proto3_optional
# keep lite for now (TODO: Decide on protoc --cpp_out=lite: when everything is working)

# Define the root proto directory
set(PROTO_ROOT_DIR "${CMAKE_SOURCE_DIR}/proto")

# Provided by Protobuf in deps
find_package(absl CONFIG REQUIRED PATHS "${CMAKE_PREFIX_PATH}" NO_DEFAULT_PATH)

# Use the deps subfolder protoc
find_program(PROTOC_CMD protoc HINTS "${CMAKE_PREFIX_PATH}/bin" NO_DEFAULT_PATH)
if(NOT PROTOC_CMD)
  message(FATAL_ERROR "protoc not found in ${CMAKE_PREFIX_PATH}/bin")
endif()

# Log the values of all relevant variables
message(STATUS "PROTO_ROOT_DIR: ${PROTO_ROOT_DIR}")
message(STATUS "CMAKE_SOURCE_DIR: ${CMAKE_SOURCE_DIR}")
message(STATUS "Using protoc command: ${PROTOC_CMD}")

# Find all .proto files in the proto/ directory recursively and echo them.
file(GLOB_RECURSE PROTO_FILES "${PROTO_ROOT_DIR}/*.proto")
message(STATUS "Proto files found:")
foreach(PROTO_FILE ${PROTO_FILES})
  message(STATUS "  ${PROTO_FILE}")
endforeach()

# Initialize lists to hold generated files
set(PROTO_SOURCES)
set(PROTO_HEADERS)

# ---------------------------------------------------------------------------
# Updated list of generated sources/headers matching your CURRENT tree
# (removed tendermint/services/*, abci/service.proto, pruning/*, etc.)
# Added tendermint/rpc/grpc/types.proto
# ---------------------------------------------------------------------------

# .pb.cc
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/abci/types.pb.cc")
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/blocksync/types.pb.cc")
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/consensus/types.pb.cc")
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/consensus/wal.pb.cc")
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/crypto/keys.pb.cc")
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/crypto/proof.pb.cc")
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/libs/bits/types.pb.cc")
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/mempool/types.pb.cc")
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/p2p/conn.pb.cc")
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/p2p/pex.pb.cc")
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/p2p/types.pb.cc")
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/privval/types.pb.cc")
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/rpc/grpc/types.pb.cc")   # NEW
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/state/types.pb.cc")
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/statesync/types.pb.cc")
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/store/types.pb.cc")
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/types/block.pb.cc")
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/types/canonical.pb.cc")
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/types/events.pb.cc")
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/types/evidence.pb.cc")
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/types/params.pb.cc")
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/types/types.pb.cc")
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/types/validator.pb.cc")
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/tendermint/version/types.pb.cc")
list(APPEND PROTO_SOURCES "${PROTO_ROOT_DIR}/gogoproto/gogo.pb.cc")

# Each command tracks imports through a depfile written by the same protoc
# invocation that generates the C++ pair.
foreach(source IN LISTS PROTO_SOURCES)
  string(REGEX REPLACE "[.]pb[.]cc$" "" schema_base "${source}")
  set(schema "${schema_base}.proto")
  set(header "${schema_base}.pb.h")
  list(APPEND PROTO_HEADERS "${header}")

  file(RELATIVE_PATH schema_path "${PROTO_ROOT_DIR}" "${schema}")
  set(depfile "${CMAKE_CURRENT_BINARY_DIR}/proto-deps/${schema_path}.d")
  get_filename_component(depfile_dir "${depfile}" DIRECTORY)
  file(MAKE_DIRECTORY "${depfile_dir}")

  unset(postprocess_command)
  unset(postprocess_inputs)
  if(schema_path STREQUAL "tendermint/consensus/types.proto")
    set(postprocess_inputs "${PROTO_ROOT_DIR}/tendermint/consensus/fix.sh")
    set(postprocess_command COMMAND bash "${postprocess_inputs}")
  endif()

  add_custom_command(
    OUTPUT "${source}" "${header}"
    COMMAND "${PROTOC_CMD}" "--cpp_out=lite:${PROTO_ROOT_DIR}"
            "--proto_path=${PROTO_ROOT_DIR}" "--dependency_out=${depfile}" "${schema}"
    ${postprocess_command}
    DEPENDS "${schema}" "${PROTOC_CMD}" ${postprocess_inputs}
    DEPFILE "${depfile}"
    VERBATIM
  )
endforeach()

add_library(gen-proto STATIC ${PROTO_SOURCES} ${PROTO_HEADERS})

# Include the proto directories so subsequent includes work during compilation
target_include_directories(gen-proto PUBLIC "${PROTO_ROOT_DIR}")

# Link the proto files against the required libraries (e.g. absl).
target_link_libraries(gen-proto PUBLIC
  absl::check
  absl::absl_log
  protobuf::libprotobuf
)

