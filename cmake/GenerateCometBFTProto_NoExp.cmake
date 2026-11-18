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

# Protoc writes one prerequisite per continuation line without escaping spaces.
# Read those paths as a list here so CMake can quote them for each generator.
function(proto_input_dependencies schema output)
  set(descriptor ".bdk-proto-dependency-scan.pb")
  set(manifest ".bdk-proto-dependency-scan.d")
  execute_process(
    COMMAND "${PROTOC_CMD}" "--proto_path=${PROTO_ROOT_DIR}"
            "--descriptor_set_out=${descriptor}" "--dependency_out=${manifest}" "${schema}"
    WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
    RESULT_VARIABLE result
  )
  if(NOT result STREQUAL "0")
    message(FATAL_ERROR "Cannot determine protobuf dependencies for ${schema}: ${result}")
  endif()

  file(READ "${CMAKE_CURRENT_BINARY_DIR}/${manifest}" contents)
  set(prefix "${descriptor}: ")
  string(FIND "${contents}" "${prefix}" prefix_position)
  if(NOT prefix_position EQUAL 0)
    message(FATAL_ERROR "Unexpected protobuf dependency manifest for ${schema}")
  endif()
  string(LENGTH "${prefix}" prefix_length)
  string(SUBSTRING "${contents}" "${prefix_length}" -1 inputs)
  string(REPLACE "\\\n " ";" inputs "${inputs}")
  foreach(input IN LISTS inputs)
    if(NOT IS_ABSOLUTE "${input}" OR NOT EXISTS "${input}")
      message(FATAL_ERROR "Invalid protobuf dependency for ${schema}: ${input}")
    endif()
  endforeach()
  set("${output}" "${inputs}" PARENT_SCOPE)
endfunction()

set(proto_configure_inputs)
foreach(source IN LISTS PROTO_SOURCES)
  string(REGEX REPLACE "[.]pb[.]cc$" "" schema_base "${source}")
  set(schema "${schema_base}.proto")
  set(header "${schema_base}.pb.h")
  list(APPEND PROTO_HEADERS "${header}")

  file(RELATIVE_PATH schema_path "${PROTO_ROOT_DIR}" "${schema}")
  proto_input_dependencies("${schema}" input_dependencies)
  list(APPEND proto_configure_inputs ${input_dependencies})

  unset(postprocess_command)
  unset(postprocess_inputs)
  if(schema_path STREQUAL "tendermint/consensus/types.proto")
    set(postprocess_inputs "${PROTO_ROOT_DIR}/tendermint/consensus/fix.sh")
    set(postprocess_command COMMAND bash "${postprocess_inputs}")
  endif()

  add_custom_command(
    OUTPUT "${source}" "${header}"
    COMMAND "${PROTOC_CMD}" "--cpp_out=lite:${PROTO_ROOT_DIR}"
            "--proto_path=${PROTO_ROOT_DIR}" "${schema}"
    ${postprocess_command}
    DEPENDS "${schema}" "${PROTOC_CMD}" ${input_dependencies} ${postprocess_inputs}
    VERBATIM
  )
endforeach()
list(REMOVE_DUPLICATES proto_configure_inputs)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${proto_configure_inputs} "${PROTOC_CMD}")

add_library(gen-proto STATIC ${PROTO_SOURCES} ${PROTO_HEADERS})

# Include the proto directories so subsequent includes work during compilation
target_include_directories(gen-proto PUBLIC "${PROTO_ROOT_DIR}")

# Link the proto files against the required libraries (e.g. absl).
target_link_libraries(gen-proto PUBLIC
  absl::check
  absl::absl_log
  protobuf::libprotobuf
)

