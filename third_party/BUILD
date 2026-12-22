load("@rules_cc//cc:defs.bzl", "cc_library")

# Stable name for the grpc++/protobuf link closure. The flags themselves
# are generated from the host's pkg-config at repository fetch time (see
# system_libs.bzl and @system_grpcpp) - they used to be ~85 hand-copied
# -labsl_* lines here and broke on every protobuf/abseil upgrade.
# Headers come from /usr/include (clang's default search path); the
# genrules in apis/BUILD call the system protoc/grpc_cpp_plugin directly.
cc_library(
    name = "grpcpp",
    deps = ["@system_grpcpp//:grpcpp"],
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
