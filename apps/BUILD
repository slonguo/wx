load("@rules_cc//cc:defs.bzl", "cc_binary", "cc_library", "cc_test")

# https://docs.bazel.build/versions/master/be/c-cpp.html#cc_library
cc_library(
    name = "3rd_md5",
    srcs = ["3rd/md5.cc"],
    hdrs = ["3rd/md5.hpp"],
    visibility = ["//visibility:public"]
)

# https://docs.bazel.build/versions/master/be/c-cpp.html#cc_library
cc_library(
    name = "3rd_json",
    hdrs = ["3rd/json.hpp"],
    visibility = ["//visibility:public"]
)

# https://docs.bazel.build/versions/master/be/c-cpp.html#cc_library
cc_library(
    name = "3rd_magic_enum",
    hdrs = ["3rd/magic_enum.hpp"],
    visibility = ["//visibility:public"]
)

# https://docs.bazel.build/versions/master/be/c-cpp.html#cc_library
cc_library(
    name = "3rd_loguru",
    srcs = ["3rd/loguru.cc"],
    hdrs = ["3rd/loguru.hpp"],
    visibility = ["//visibility:public"]

)

# https://docs.bazel.build/versions/master/be/c-cpp.html#cc_library
cc_library(
    name = "login_config",
    srcs = ["login/config.cc","utils/conn_options_jsonify.cc"],
    hdrs = ["login/config.hpp", "utils/conn_options_jsonify.hpp"],
    deps = [
        ":3rd_json",
        ":3rd_loguru",
        ":3rd_mysqlplus"
    ],
)


# https://docs.bazel.build/versions/master/be/c-cpp.html#cc_library
cc_library(
    name = "login_session",
    hdrs = ["login/session.hpp"],
    deps = [":utils_strings"],
)

# https://docs.bazel.build/versions/master/be/c-cpp.html#cc_library
cc_library(
    name = "login_proto_helper",
    srcs = ["login/proto_helper.cc"],
    hdrs = ["login/proto_helper.hpp", "utils/time.hpp"],
    deps = [
        "//apis:loginpb",
        ":3rd_md5",
        ":login_defs",
        ":login_session",
        ":utils_strings",
    ],
)

# https://docs.bazel.build/versions/master/be/c-cpp.html#cc_library
cc_library(
    name = "login_hub",
    srcs = ["login/hub.cc"],
    hdrs = ["login/hub.hpp", "login/stream.hpp"],
    deps = [
        ":3rd_loguru",
        ":login_defs",
        ":utils_blocking_queue",
    ],
)

# https://docs.bazel.build/versions/master/be/c-cpp.html#cc_library
cc_library(
    name = "login_admin_handlers",
    srcs = ["login/admin_handlers.cc"],
    hdrs = ["login/admin_handlers.hpp"],
    deps = [
        ":utils_strings",
        ":login_config",
        ":login_defs",
        ":login_proto_helper",
        ":3rd_json",
        ":login_hub",
        ":login_dao",
        "//apis:loginpb",
    ],
)

# https://docs.bazel.build/versions/master/be/c-cpp.html#cc_library
cc_library(
    name = "login_defs",
    hdrs = ["login/defs.hpp"],
    deps = [
        ":3rd_json",
        ":3rd_magic_enum",
        "//apis:loginpb",
    ],
)

# https://docs.bazel.build/versions/master/be/c-cpp.html#cc_library
cc_library(
    name = "utils_strings",
    srcs = ["utils/strings.cc"],
    hdrs = ["utils/strings.hpp", "3rd/bin2ascii.hpp"],
    deps = [":3rd_md5"]
)

# The gRPC service, extracted from login_server.cc so tests can link and
# drive it with doubles (IDao/Hub) instead of only through the server binary.
cc_library(
    name = "login_service",
    srcs = ["login/service.cc"],
    hdrs = ["login/service.hpp"],
    deps = [
        ":3rd_json",
        ":3rd_loguru",
        ":3rd_md5",
        ":login_admin_handlers",
        ":login_config",
        ":login_dao",
        ":login_defs",
        ":login_hub",
        ":login_proto_helper",
        ":login_session",
        ":utils_strings",
        "//apis:loginpb",
        "//third_party:grpcpp",
    ],
)

# https://docs.bazel.build/versions/master/be/c-cpp.html#cc_library
cc_library(
    name = "utils_blocking_queue",
    hdrs = ["utils/blocking_queue.hpp"],
)

# The connection pool. Split out of login_dao so the pool's bookkeeping can be
# unit tested on its own (apps/tests/conn_pool_test.cc) without linking the
# Dao, the protobufs or the config.
cc_library(
    name = "utils_conn_pool",
    hdrs = [
        "utils/conn_pool.hpp",
        "utils/pool_stats.hpp",
    ],
    deps = [
        ":3rd_loguru",
        ":3rd_mysqlplus",
        ":login_config",
    ],
    visibility = ["//visibility:public"],
)

# https://docs.bazel.build/versions/master/be/c-cpp.html#cc_library
cc_library(
    name = "login_dao",
    srcs = ["login/dao.cc"],
    hdrs = [
        "login/dao.hpp",
        "login/dao_iface.hpp",
        "utils/time.hpp",
    ],
    deps = [
        ":login_defs",
        ":login_config",
        ":utils_strings",
        ":utils_conn_pool",
        # ":3rd_mysqlplus"
        "//apis:loginpb",
        ":3rd_json",
    ],
)

# https://docs.bazel.build/versions/master/be/c-cpp.html#cc_library
cc_library(
    name = "3rd_bin2ascii",
    hdrs = ["3rd/bin2ascii.hpp"],
    visibility = ["//visibility:public"]

)



cc_library(
    name = "3rd_mysqlplus",
    hdrs = [
        "3rd/sql/mysqlplus.h",
        "3rd/sql/polyfill/datetime.h",
        "3rd/sql/polyfill/function_traits.h",
        "3rd/sql/polyfill/optional.hpp"
    ],
    # MariaDB Connector/C (the system MySQL client library on Arch):
    # provides -lmariadb and, via .bazelrc, the -isystem /usr/include/mysql
    # path used by mysqlplus.h's `#include <mysql.h>`.
    deps = [
        "//third_party:mariadb"
    ],
    visibility = ["//visibility:public"]
)



# ---------------------------------------------------------------------------
# Tests
#
# Tests are cc_test rules, so `bazel test //...` builds and runs them (the
# old form was a main()-print-and-exit-0 binary per file: bazel could not run
# it as a test, and it reported success even when the output was wrong).
# Unit tests cover the pure logic (utils, defs, config, proto_helper/session,
# hub/stream); login_service_test drives the real gRPC service end to end.
# GoogleTest comes from the system package: //third_party:gtest{,_main}.
# ---------------------------------------------------------------------------

# Shared doubles/harness for the service tests: an in-memory IDao and the
# in-process gRPC fixture.
cc_library(
    name = "login_test_support",
    hdrs = [
        "tests/fake_dao.hpp",
        "tests/login_service_env.hpp",
    ],
    deps = [
        ":3rd_json",
        ":3rd_md5",
        ":login_config",
        ":login_defs",
        ":login_hub",
        ":login_proto_helper",
        ":login_service",
        ":login_session",
        ":utils_strings",
        ":utils_blocking_queue",
        "//apis:loginpb",
        "//third_party:gtest",
        "//third_party:grpcpp",
    ],
)

cc_test(
    name = "strings_test",
    srcs = ["tests/strings_test.cc"],
    deps = [
        ":3rd_md5",
        ":utils_strings",
        "//third_party:gtest",
        "//third_party:gtest_main",
    ],
)

cc_test(
    name = "md5_test",
    srcs = ["tests/md5_test.cc"],
    deps = [
        ":3rd_md5",
        "//third_party:gtest",
        "//third_party:gtest_main",
    ],
)

cc_test(
    name = "bin2ascii_test",
    srcs = ["tests/bin2ascii_test.cc"],
    deps = [
        ":3rd_bin2ascii",
        "//third_party:gtest",
        "//third_party:gtest_main",
    ],
)

cc_test(
    name = "blocking_queue_test",
    srcs = ["tests/blocking_queue_test.cc"],
    deps = [
        ":utils_blocking_queue",
        "//third_party:gtest",
        "//third_party:gtest_main",
    ],
)

# The pool's blocking acquire, timeout, salvage and RAII-release paths, driven
# by a fake resource (utils::ResourcePool) because a real daotk connection
# cannot be built without a database.
cc_test(
    name = "conn_pool_test",
    timeout = "moderate",
    srcs = ["tests/conn_pool_test.cc"],
    deps = [
        ":utils_conn_pool",
        "//third_party:gtest",
        "//third_party:gtest_main",
    ],
)

cc_test(
    name = "defs_test",
    srcs = ["tests/defs_test.cc"],
    deps = [
        ":3rd_json",
        ":3rd_magic_enum",
        ":login_defs",
        "//apis:loginpb",
        "//third_party:gtest",
        "//third_party:gtest_main",
    ],
)

cc_test(
    name = "config_test",
    srcs = ["tests/config_test.cc"],
    data = ["//confs:server.json"],
    deps = [
        ":3rd_json",
        ":3rd_loguru",
        ":3rd_mysqlplus",
        ":login_config",
        "//third_party:gtest",
        "//third_party:gtest_main",
    ],
)

cc_test(
    name = "proto_helper_test",
    srcs = ["tests/proto_helper_test.cc"],
    deps = [
        ":3rd_json",
        ":3rd_md5",
        ":login_defs",
        ":login_proto_helper",
        ":login_session",
        ":utils_strings",
        "//apis:loginpb",
        "//third_party:gtest",
        "//third_party:gtest_main",
    ],
)

cc_test(
    name = "hub_test",
    srcs = ["tests/hub_test.cc"],
    deps = [
        ":login_defs",
        ":login_hub",
        ":utils_blocking_queue",
        "//apis:loginpb",
        "//third_party:gtest",
        "//third_party:gtest_main",
    ],
)

# End-to-end: the real LoginServiceImpl over a real (ephemeral-port) gRPC
# channel, with FakeDao standing in for MySQL. No database required.
cc_test(
    name = "login_service_test",
    timeout = "moderate",
    srcs = ["tests/login_service_test.cc"],
    deps = [
        ":3rd_json",
        ":login_config",
        ":login_defs",
        ":login_session",
        ":login_test_support",
        ":utils_strings",
        "//apis:loginpb",
        "//third_party:gtest",
        "//third_party:gtest_main",
        "//third_party:grpcpp",
    ],
)

# ---------------------------------------------------------------------------
# Demos of the vendored libraries (`3rd`), not tests: they only print, and
# test-mysql additionally needs a live database plus a `person` table that
# lives outside this repo. They stay cc_binary so `bazel test` does not
# pretend to verify them; `bazel build //...` still keeps them compiling.
# ---------------------------------------------------------------------------

# https://docs.bazel.build/versions/master/be/c-cpp.html#cc_binary
cc_binary(
    name = "test-json",
    srcs = ["tests/json_test.cc"],
    deps = [":3rd_json"],
)

# https://docs.bazel.build/versions/master/be/c-cpp.html#cc_binary
cc_binary(
    name = "test-loguru",
    srcs = ["tests/loguru_test.cc"],
    copts = [],
    deps = [":3rd_loguru"],
)

# https://docs.bazel.build/versions/master/be/c-cpp.html#cc_binary
cc_binary(
    name = "test-mysql",
    srcs = ["tests/mysql_test.cc"],
    copts = [],
    deps = [":3rd_mysqlplus"],
)

cc_binary(
    name = "login-server",
    srcs = [
        "login_server.cc", 
        # "utils/blocking_queue.hpp",
        # "login/config.hpp",
        # "login/dao.hpp",
        # "login/defs.hpp",
        # "login/dao.cc",
    ],
    copts = [],
    deps = [
        ":3rd_loguru",
        ":3rd_json",
        ":3rd_mysqlplus",
        ":login_config",
        ":login_dao",
        ":login_admin_handlers",
        ":login_service",
        ":login_defs",
        ":login_hub",
        ":utils_blocking_queue",
        "//third_party:grpcpp",
        "//apis:loginpb",
    ],
)


cc_binary(
    name = "login-client",
    srcs = [
        "login_client.cc", 
    ],
    copts = [],
    deps = [
        ":3rd_json",
        ":utils_strings",
        ":login_defs",
        "//third_party:grpcpp",
        "//apis:loginpb",
    ],
)

cc_binary(
    name = "login-admin",
    srcs = [
        "login_admin.cc", 
    ],
    copts = [],
    deps = [
        ":3rd_json",
        ":utils_strings",
        ":login_proto_helper",
        "//third_party:grpcpp",
        "//apis:loginpb",
    ],
)