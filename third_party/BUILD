load("@rules_cc//cc:defs.bzl", "cc_library")

# Arch grpc + protobuf packages. Headers live in /usr/include (clang's
# default search path). Arch libgrpc++.so links absl statically, but the
# generated .pb.cc/.grpc.pb.cc code (inline templates) references
# absl/utf8_range symbols directly, so we link the full pkg-config
# shared-library closure:
#   pkg-config --libs protobuf grpc++ grpc
cc_library(
    name = "grpcpp",
    linkopts = [
        "-lprotobuf",
        "-labsl_die_if_null",
        "-labsl_log_initialize",
        "-lutf8_validity",
        "-lutf8_range",
        "-lgrpc++",
        "-lgrpc",
        "-labsl_statusor",
        "-lgpr",
        "-labsl_random_distributions",
        "-labsl_random_seed_sequences",
        "-labsl_random_internal_entropy_pool",
        "-labsl_random_internal_randen",
        "-labsl_random_internal_randen_hwaes",
        "-labsl_random_internal_randen_hwaes_impl",
        "-labsl_random_internal_randen_slow",
        "-labsl_random_internal_platform",
        "-labsl_random_internal_seed_material",
        "-labsl_random_seed_gen_exception",
        "-labsl_status",
        "-labsl_log_internal_check_op",
        "-labsl_leak_check",
        "-labsl_log_internal_conditions",
        "-labsl_log_internal_message",
        "-labsl_examine_stack",
        "-labsl_log_internal_format",
        "-labsl_log_internal_nullguard",
        "-labsl_log_internal_structured_proto",
        "-labsl_log_internal_log_sink_set",
        "-labsl_log_internal_globals",
        "-labsl_log_globals",
        "-labsl_log_sink",
        "-labsl_log_entry",
        "-labsl_log_internal_proto",
        "-labsl_strerror",
        "-labsl_vlog_config_internal",
        "-labsl_log_internal_fnmatch",
        "-labsl_flags_internal",
        "-labsl_flags_marshalling",
        "-labsl_flags_reflection",
        "-labsl_flags_private_handle_accessor",
        "-labsl_flags_commandlineflag",
        "-labsl_flags_commandlineflag_internal",
        "-labsl_flags_config",
        "-labsl_flags_program_name",
        "-labsl_raw_hash_set",
        "-labsl_cord",
        "-labsl_cordz_info",
        "-labsl_cord_internal",
        "-labsl_cordz_functions",
        "-labsl_cordz_handle",
        "-labsl_crc_cord_state",
        "-labsl_crc32c",
        "-labsl_crc_internal",
        "-labsl_base_cpu_detect",
        "-labsl_hashtablez_sampler",
        "-labsl_exponential_biased",
        "-labsl_hash",
        "-labsl_city",
        "-labsl_str_format_internal",
        "-labsl_synchronization",
        "-labsl_graphcycles_internal",
        "-labsl_kernel_timeout_internal",
        "-labsl_stacktrace",
        "-labsl_symbolize",
        "-labsl_debugging_internal",
        "-labsl_demangle_internal",
        "-labsl_demangle_rust",
        "-labsl_decode_rust_punycode",
        "-labsl_utf8_for_code_point",
        "-labsl_malloc_internal",
        "-labsl_time",
        "-labsl_civil_time",
        "-labsl_strings",
        "-labsl_strings_internal",
        "-labsl_hardening",
        "-labsl_int128",
        "-labsl_source_location",
        "-labsl_throw_delegate",
        "-labsl_time_zone",
        "-labsl_tracing_internal",
        "-labsl_base",
        "-lrt",
        "-labsl_raw_logging_internal",
        "-labsl_log_severity",
        "-labsl_spinlock_wait",
    ],
    visibility = ["//visibility:public"],
)

# Arch mariadb-libs (MariaDB Connector/C) is the MySQL client library on this
# system (the database server itself still runs in MySQL 8 docker).
# /usr/include/mysql is added globally in .bazelrc (see there).
cc_library(
    name = "mariadb",
    linkopts = ["-lmariadb"],
    visibility = ["//visibility:public"],
)

# GoogleTest from the Arch `gtest` package (same system-library approach as
# grpc/protobuf above): headers in /usr/include/gtest, libgtest.so and
# libgtest_main.so. Split in two so a cc_test can either take gtest's main()
# (gtest_main) or supply its own.
cc_library(
    name = "gtest",
    linkopts = ["-lgtest"],
    visibility = ["//visibility:public"],
)

cc_library(
    name = "gtest_main",
    linkopts = ["-lgtest_main"],
    visibility = ["//visibility:public"],
)
