cmake_minimum_required(VERSION 4.3.2)
cmake_policy(VERSION 4.3.2)

project(quicperf VERSION 0.1.2 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

option(QUICPERF_NATIVE "Build quicperf-controlled code for the local CPU" ON)
option(QUICPERF_LTO "Enable link-time optimization for release builds" ON)

if(QUICPERF_LTO)
  set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
endif()

option(BUILD_PICOPERF "Build picoquic benchmark" ON)
option(BUILD_TCPPERF "Build TCP+TLS benchmark" ON)
option(BUILD_TQUICPERF "Build TQUIC benchmark" ON)
option(BUILD_XQUICPERF "Build XQUIC benchmark" ON)
option(BUILD_NOQPERF "Build noq benchmark" ON)
option(BUILD_TESTING "Build the C++ unit tests" ON)

add_custom_target(quicperf_audit_cpp_io_boundary ALL
  COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tools/audit-cpp-io-boundary.sh"
  WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
  COMMENT "Auditing that measured QUIC UDP I/O is owned by the shared C++ NetworkHub"
  VERBATIM
)

find_package(Threads REQUIRED)

include("${CMAKE_CURRENT_SOURCE_DIR}/.depos.cmake")

set(QUICPERF_DEPOFILES)

function(quicperf_require_depofile name)
  list(APPEND QUICPERF_DEPOFILES "${CMAKE_CURRENT_SOURCE_DIR}/depofiles/${name}.DepoFile")
  set(QUICPERF_DEPOFILES "${QUICPERF_DEPOFILES}" PARENT_SCOPE)
endfunction()

if(BUILD_PICOPERF)
  quicperf_require_depofile(openssl)
  quicperf_require_depofile(picotls)
  quicperf_require_depofile(picoquic)
  quicperf_require_depofile(liburing)
endif()

if(BUILD_TCPPERF)
  quicperf_require_depofile(boringssl)
endif()

if(BUILD_TQUICPERF)
  quicperf_require_depofile(tquic)
  quicperf_require_depofile(liburing)
endif()

if(BUILD_XQUICPERF)
  quicperf_require_depofile(xquic)
  quicperf_require_depofile(liburing)
endif()

if(BUILD_NOQPERF)
  quicperf_require_depofile(boringssl)
  quicperf_require_depofile(liburing)
endif()

if(BUILD_TESTING)
  quicperf_require_depofile(boringssl)
  quicperf_require_depofile(liburing)
endif()

if(QUICPERF_DEPOFILES)
  list(REMOVE_DUPLICATES QUICPERF_DEPOFILES)
  depos_depend(FILES ${QUICPERF_DEPOFILES})
endif()

function(quicperf_target target_name compile_define)
  add_executable(${target_name} perf.cpp)
  target_compile_definitions(${target_name} PRIVATE ${compile_define})
  target_compile_features(${target_name} PRIVATE cxx_std_20)
  set(native_flags)
  if(QUICPERF_NATIVE)
    list(APPEND native_flags -march=native)
  endif()
  target_compile_options(${target_name} PRIVATE
    $<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang>:-O3;${native_flags};-Wall;-Wextra;-Wno-unused-parameter>
  )
  target_link_libraries(${target_name} PRIVATE Threads::Threads)
endfunction()

if(BUILD_PICOPERF)
  quicperf_target(picoperf PICOPERF)
  target_sources(picoperf PRIVATE perf.picoquic_seed.c)
  target_include_directories(picoperf PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/.depos/.root/downloads/picoquic/release/master-88da9a4/src/picoquic"
  )
  depos_link(picoperf PRIVATE picoquic liburing)
  target_link_libraries(picoperf PRIVATE dl)
endif()

if(BUILD_TCPPERF)
  quicperf_target(tcpperf TCPPERF)
  depos_link(tcpperf PRIVATE boringssl)
endif()

if(BUILD_TQUICPERF)
  quicperf_target(tquicperf TQUICPERF)
  depos_link(tquicperf PRIVATE tquic::tquic liburing)
endif()

if(BUILD_XQUICPERF)
  quicperf_target(xquicperf XQUICPERF)
  target_link_options(xquicperf PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wl,--wrap=SSL_CTX_new>)
  depos_link(xquicperf PRIVATE xquic::xquic liburing)
endif()

if(BUILD_NOQPERF)
  find_program(CARGO_EXECUTABLE cargo REQUIRED)
  set(QUICPERF_RUST_PACKET_FFI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/rust-packet-ffi")
  set(QUICPERF_RUST_PACKET_FFI_LIB "${QUICPERF_RUST_PACKET_FFI_DIR}/target/release/libquicperf_rust_packet_ffi.a")
  set(QUICPERF_RUSTFLAGS "-C opt-level=3")
  if(QUICPERF_NATIVE)
    string(APPEND QUICPERF_RUSTFLAGS " -C target-cpu=native")
  endif()
  set(QUICPERF_RUST_CARGO_ENV CARGO_PROFILE_RELEASE_CODEGEN_UNITS=1)
  if(QUICPERF_LTO)
    list(APPEND QUICPERF_RUST_CARGO_ENV CARGO_PROFILE_RELEASE_LTO=fat)
  endif()
  add_custom_command(
    OUTPUT "${QUICPERF_RUST_PACKET_FFI_LIB}"
    COMMAND ${CMAKE_COMMAND} -E env
      ${QUICPERF_RUST_CARGO_ENV}
      "RUSTFLAGS=${QUICPERF_RUSTFLAGS}"
      "${CARGO_EXECUTABLE}" build --release --manifest-path "${QUICPERF_RUST_PACKET_FFI_DIR}/Cargo.toml"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    DEPENDS
      "${QUICPERF_RUST_PACKET_FFI_DIR}/Cargo.toml"
      "${QUICPERF_RUST_PACKET_FFI_DIR}/src/lib.rs"
      "${QUICPERF_RUST_PACKET_FFI_DIR}/include/quicperf_rust_packet_ffi.h"
    VERBATIM
  )
  add_custom_target(quicperf_rust_packet_ffi_build DEPENDS "${QUICPERF_RUST_PACKET_FFI_LIB}")
  add_library(quicperf_rust_packet_ffi STATIC IMPORTED GLOBAL)
  set_target_properties(quicperf_rust_packet_ffi PROPERTIES
    IMPORTED_LOCATION "${QUICPERF_RUST_PACKET_FFI_LIB}"
    INTERFACE_INCLUDE_DIRECTORIES "${QUICPERF_RUST_PACKET_FFI_DIR}/include"
  )
  add_dependencies(quicperf_rust_packet_ffi quicperf_rust_packet_ffi_build)
endif()

function(quicperf_rust_packet_target target_name compile_define)
  quicperf_target(${target_name} ${compile_define})
  add_dependencies(${target_name} quicperf_rust_packet_ffi_build)
  target_link_libraries(${target_name} PRIVATE quicperf_rust_packet_ffi dl pthread m)
  depos_link(${target_name} PRIVATE boringssl liburing)
endfunction()

if(BUILD_NOQPERF)
  quicperf_rust_packet_target(noqperf NOQPERF)
endif()

if(BUILD_TESTING)
  enable_testing()
  add_executable(networkhub_paths_test tests/networkhub_paths_test.cpp)
  target_compile_features(networkhub_paths_test PRIVATE cxx_std_20)
  # perf.benchmark.h defines static configuration this test does not use.
  target_compile_options(networkhub_paths_test PRIVATE -Wall -Wextra -Wno-unused-parameter
    -Wno-unused-variable -Wno-unused-function)
  target_link_libraries(networkhub_paths_test PRIVATE Threads::Threads)
  depos_link(networkhub_paths_test PRIVATE boringssl liburing)
  add_test(NAME networkhub_paths COMMAND networkhub_paths_test)
  if(BUILD_NOQPERF)
    add_test(NAME rust_packet_ffi COMMAND "${CARGO_EXECUTABLE}" test --offline
      --manifest-path "${CMAKE_CURRENT_SOURCE_DIR}/rust-packet-ffi/Cargo.toml")
    set_tests_properties(rust_packet_ffi PROPERTIES TIMEOUT 900)
  endif()
  if(TARGET picoperf)
    # Bad measurement settings stop the run before any traffic.
    add_test(NAME measure_mode_rejects_unknown COMMAND picoperf client syscall loopback download)
    set_tests_properties(measure_mode_rejects_unknown PROPERTIES TIMEOUT 10
      ENVIRONMENT "QUICPERF_MEASURE_MODE=bogus"
      PASS_REGULAR_EXPRESSION "QUICPERF_MEASURE_MODE must be work or duration")
    add_test(NAME duration_mode_requires_duration COMMAND picoperf client syscall loopback download)
    set_tests_properties(duration_mode_requires_duration PROPERTIES TIMEOUT 10
      ENVIRONMENT "QUICPERF_MEASURE_MODE=duration"
      PASS_REGULAR_EXPRESSION "requires QUICPERF_TARGET_DURATION_MS")
    add_test(NAME tls_verify_mode_rejects_unknown COMMAND picoperf client syscall loopback download)
    set_tests_properties(tls_verify_mode_rejects_unknown PROPERTIES TIMEOUT 10
      ENVIRONMENT "QUICPERF_TLS_VERIFY_MODE=strict"
      PASS_REGULAR_EXPRESSION "QUICPERF_TLS_VERIFY_MODE must be disabled, peer or chain")
    # A value that cannot be parsed stops the run; it never becomes the default.
    foreach(QUICPERF_BAD_ENV IN ITEMS
        "integer|QUICPERF_TEST_BYTES=1e6|QUICPERF_TEST_BYTES must be an unsigned integer"
        "flag|QUICPERF_PICOQUIC_BDP_SEED=maybe|QUICPERF_PICOQUIC_BDP_SEED must be 0 or 1"
        "window_profile|QUICPERF_WINDOW_PROFILE=huge|QUICPERF_WINDOW_PROFILE must be"
        "congestion_profile|QUICPERF_CONGESTION_PROFILE=bbr2|QUICPERF_CONGESTION_PROFILE must be")
      string(REPLACE "|" ";" QUICPERF_BAD_ENV "${QUICPERF_BAD_ENV}")
      list(GET QUICPERF_BAD_ENV 0 QUICPERF_BAD_ENV_NAME)
      list(GET QUICPERF_BAD_ENV 1 QUICPERF_BAD_ENV_SETTING)
      list(GET QUICPERF_BAD_ENV 2 QUICPERF_BAD_ENV_MESSAGE)
      add_test(NAME env_rejects_bad_${QUICPERF_BAD_ENV_NAME} COMMAND picoperf client syscall loopback download)
      set_tests_properties(env_rejects_bad_${QUICPERF_BAD_ENV_NAME} PROPERTIES TIMEOUT 10
        ENVIRONMENT "${QUICPERF_BAD_ENV_SETTING}"
        PASS_REGULAR_EXPRESSION "${QUICPERF_BAD_ENV_MESSAGE}")
    endforeach()
  endif()
  # Multipath: each QUIC adapter carries a download on two paths; tcpperf, which
  # has no multipath, reports the row as unsupported and never runs it single-path.
  foreach(QUICPERF_MULTIPATH_TARGET IN ITEMS picoperf noqperf xquicperf tquicperf)
    if(TARGET ${QUICPERF_MULTIPATH_TARGET})
      add_test(NAME multipath_${QUICPERF_MULTIPATH_TARGET}
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/multipath_test.sh $<TARGET_FILE:${QUICPERF_MULTIPATH_TARGET}>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
      set_tests_properties(multipath_${QUICPERF_MULTIPATH_TARGET} PROPERTIES TIMEOUT 120)
      add_test(NAME multipath_3paths_2threads_${QUICPERF_MULTIPATH_TARGET}
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/multipath_test.sh $<TARGET_FILE:${QUICPERF_MULTIPATH_TARGET}>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
      set_tests_properties(multipath_3paths_2threads_${QUICPERF_MULTIPATH_TARGET} PROPERTIES TIMEOUT 120
        ENVIRONMENT "QUICPERF_PATHS=3;QUICPERF_CLIENT_THREADS=2")
    endif()
  endforeach()
  # DATAGRAMs start with the measured window, after the paths settle.
  foreach(QUICPERF_MULTIPATH_TARGET IN ITEMS picoperf noqperf xquicperf tquicperf)
    if(TARGET ${QUICPERF_MULTIPATH_TARGET})
      add_test(NAME multipath_datagram_${QUICPERF_MULTIPATH_TARGET}
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/multipath_datagram_test.sh $<TARGET_FILE:${QUICPERF_MULTIPATH_TARGET}>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
      set_tests_properties(multipath_datagram_${QUICPERF_MULTIPATH_TARGET} PROPERTIES TIMEOUT 60)
    endif()
  endforeach()
  # The multipath gate counts the duration window, not the drain after it.
  foreach(QUICPERF_MULTIPATH_TARGET IN ITEMS picoperf noqperf xquicperf tquicperf)
    if(TARGET ${QUICPERF_MULTIPATH_TARGET})
      add_test(NAME multipath_window_${QUICPERF_MULTIPATH_TARGET}
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/multipath_window_test.sh $<TARGET_FILE:${QUICPERF_MULTIPATH_TARGET}>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
      set_tests_properties(multipath_window_${QUICPERF_MULTIPATH_TARGET} PROPERTIES TIMEOUT 60)
    endif()
  endforeach()
  if(TARGET tcpperf)
    foreach(QUICPERF_ROLE IN ITEMS client server)
      add_test(NAME multipath_unsupported_${QUICPERF_ROLE}_tcpperf COMMAND tcpperf ${QUICPERF_ROLE} syscall loopback download
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
      set_tests_properties(multipath_unsupported_${QUICPERF_ROLE}_tcpperf PROPERTIES TIMEOUT 10
        ENVIRONMENT "QUICPERF_PATHS=2"
        PASS_REGULAR_EXPRESSION "status=unsupported reason=requires_multipath_adapter")
    endforeach()
  endif()
  if(TARGET picoperf)
    foreach(QUICPERF_CONNECT_SCENARIO IN ITEMS connect resumed_connect)
      add_test(NAME ${QUICPERF_CONNECT_SCENARIO}_one_thread_picoperf COMMAND picoperf client syscall loopback ${QUICPERF_CONNECT_SCENARIO}
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
      set_tests_properties(${QUICPERF_CONNECT_SCENARIO}_one_thread_picoperf PROPERTIES TIMEOUT 10
        ENVIRONMENT "QUICPERF_CLIENT_THREADS=2"
        PASS_REGULAR_EXPRESSION "status=unsupported reason=requires_one_client_thread")
    endforeach()
    add_test(NAME multipath_not_wired_picoperf COMMAND picoperf client syscall loopback idle_footprint
      WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(multipath_not_wired_picoperf PROPERTIES TIMEOUT 10
      ENVIRONMENT "QUICPERF_PATHS=2;QUICPERF_CLIENT_BASE_PORT=45000;QUICPERF_CLIENT_THREADS=4"
      PASS_REGULAR_EXPRESSION "status=unsupported reason=multipath_not_wired_for_scenario")
    add_test(NAME multipath_zero_paths_picoperf COMMAND picoperf client syscall loopback download
      WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(multipath_zero_paths_picoperf PROPERTIES TIMEOUT 10
      ENVIRONMENT "QUICPERF_PATHS=0"
      PASS_REGULAR_EXPRESSION "QUICPERF_PATHS must be in \\[1, 8\\]")
    # The client binds 1 address or one per path; the server has 1.
    foreach(QUICPERF_ADDRESS_CASE IN ITEMS
        "client|QUICPERF_LOCAL_ADDRESS=::1,::1,::1|3 and 1"
        "server|QUICPERF_LOCAL_ADDRESS=::1,::1|1 and 2"
        "server|QUICPERF_REMOTE_ADDRESS=::1,::1,::1|3 and 1")
      string(REPLACE "|" ";" QUICPERF_ADDRESS_CASE "${QUICPERF_ADDRESS_CASE}")
      list(GET QUICPERF_ADDRESS_CASE 0 QUICPERF_ADDRESS_ROLE)
      list(GET QUICPERF_ADDRESS_CASE 1 QUICPERF_ADDRESS_SETTING)
      list(GET QUICPERF_ADDRESS_CASE 2 QUICPERF_ADDRESS_COUNTS)
      string(REGEX REPLACE "[^a-zA-Z0-9]+" "_" QUICPERF_ADDRESS_NAME "${QUICPERF_ADDRESS_ROLE}_${QUICPERF_ADDRESS_SETTING}")
      add_test(NAME multipath_address_count_${QUICPERF_ADDRESS_NAME} COMMAND picoperf ${QUICPERF_ADDRESS_ROLE} syscall loopback download
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
      set_tests_properties(multipath_address_count_${QUICPERF_ADDRESS_NAME} PROPERTIES TIMEOUT 10
        ENVIRONMENT "QUICPERF_PATHS=2;${QUICPERF_ADDRESS_SETTING}"
        PASS_REGULAR_EXPRESSION "the client needs 1 or QUICPERF_PATHS addresses and the server 1, not ${QUICPERF_ADDRESS_COUNTS}")
    endforeach()
    foreach(QUICPERF_ADDRESS_CASE IN ITEMS "first|,::1" "middle|::1,,::1" "last|::1,")
      string(REPLACE "|" ";" QUICPERF_ADDRESS_CASE "${QUICPERF_ADDRESS_CASE}")
      list(GET QUICPERF_ADDRESS_CASE 0 QUICPERF_ADDRESS_NAME)
      list(GET QUICPERF_ADDRESS_CASE 1 QUICPERF_ADDRESS_LIST)
      add_test(NAME multipath_address_empty_${QUICPERF_ADDRESS_NAME} COMMAND picoperf client syscall loopback download
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
      set_tests_properties(multipath_address_empty_${QUICPERF_ADDRESS_NAME} PROPERTIES TIMEOUT 10
        ENVIRONMENT "QUICPERF_PATHS=2;QUICPERF_LOCAL_ADDRESS=${QUICPERF_ADDRESS_LIST}"
        PASS_REGULAR_EXPRESSION "invalid local IPv6 address")
    endforeach()
    add_test(NAME multipath_profile_needs_paths COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tools/run-benchmarks.sh
      WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(multipath_profile_needs_paths PROPERTIES TIMEOUT 30
      ENVIRONMENT "QUICPERF_PATHS=1;QUICPERF_PATH_PROFILES=lte-good+5g-sub6-good;QUICPERF_BINARIES=picoperf;QUICPERF_SCENARIOS=download;QUICPERF_NETWORKS=syscall;QUICPERF_OUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/multipath_profile_needs_paths"
      PASS_REGULAR_EXPRESSION "status=invalid_path_profile reason=needs_QUICPERF_PATHS_2")
    add_test(NAME multipath_shaped_profile_needs_one_path COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tools/run-benchmarks.sh
      WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(multipath_shaped_profile_needs_one_path PROPERTIES TIMEOUT 30
      ENVIRONMENT "QUICPERF_PATHS=2;QUICPERF_PATH_PROFILES=lte-good;QUICPERF_BINARIES=picoperf;QUICPERF_SCENARIOS=download;QUICPERF_NETWORKS=syscall;QUICPERF_OUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/multipath_shaped_profile_needs_one_path"
      PASS_REGULAR_EXPRESSION "status=invalid_path_profile reason=needs_QUICPERF_PATHS_1")
    add_test(NAME multipath_bdp_seed_picoperf COMMAND picoperf server syscall loopback download
      WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(multipath_bdp_seed_picoperf PROPERTIES TIMEOUT 10
      ENVIRONMENT "QUICPERF_PATHS=2;QUICPERF_PICOQUIC_BDP_SEED=1"
      PASS_REGULAR_EXPRESSION "QUICPERF_PICOQUIC_BDP_SEED needs QUICPERF_PATHS=1")
  endif()
  # The udp_gro label reports QUICPERF_UDP_GRO, independently of QUICPERF_UDP_GSO.
  foreach(QUICPERF_LABEL_TARGET IN ITEMS picoperf noqperf tquicperf xquicperf)
    if(TARGET ${QUICPERF_LABEL_TARGET})
      # Run from the source dir: the binaries load tls/bench.*.pem relative to it.
      add_test(NAME udp_gro_label_${QUICPERF_LABEL_TARGET}
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/adapter_features_test.sh $<TARGET_FILE:${QUICPERF_LABEL_TARGET}>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
      set_tests_properties(udp_gro_label_${QUICPERF_LABEL_TARGET} PROPERTIES TIMEOUT 120)
    endif()
  endforeach()
endif()

set(QUICPERF_PRIMARY_BENCHMARK_TARGETS)
foreach(QUICPERF_PRIMARY_TARGET IN ITEMS
  tquicperf
  picoperf
  xquicperf
  noqperf
)
  if(TARGET "${QUICPERF_PRIMARY_TARGET}")
    list(APPEND QUICPERF_PRIMARY_BENCHMARK_TARGETS "${QUICPERF_PRIMARY_TARGET}")
  endif()
endforeach()

if(QUICPERF_PRIMARY_BENCHMARK_TARGETS)
  string(REPLACE ";" " " QUICPERF_PRIMARY_BENCHMARK_BINARIES "${QUICPERF_PRIMARY_BENCHMARK_TARGETS}")
  add_custom_target(quicperf_mechanism_smoke
    COMMAND ${CMAKE_COMMAND} -E env
      "QUICPERF_BIN_DIR=${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
      "QUICPERF_MECHANISM_SMOKE_BINARIES=${QUICPERF_PRIMARY_BENCHMARK_BINARIES}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tools/run-mechanism-workload-smoke.sh"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    DEPENDS ${QUICPERF_PRIMARY_BENCHMARK_TARGETS}
    COMMENT "Smoke testing the ten all-primary QUIC mechanism workloads"
    VERBATIM
  )
endif()
