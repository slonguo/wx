load("@rules_cc//cc:defs.bzl", "cc_library")

# The generated code is NOT checked in (it used to be, under apis/cpp/**).
# Since protobuf 26 the C++ gencode must match the runtime *exactly*
# (runtime_version.h #errors otherwise), and this build links the *system*
# libprotobuf (//third_party:grpcpp). A checked-in copy is therefore a
# time bomb on a rolling distro: CI went red the moment Arch's protobuf
# moved past the protoc version that produced the committed files.
# Generating here from apis/protocol/v1/login.proto means the gencode and
# the runtime always come from the same pacman install, and a
# "generated sources are up to date" check becomes unnecessary: stale
# generated code cannot exist.
#
# Non-hermetic like the rest of the system-library setup: protoc and
# /usr/bin/grpc_cpp_plugin are undeclared tools from the `protobuf`/`grpc`
# packages. After a system protobuf upgrade, `bazel clean` (or touch the
# .proto) so the genrules re-run against the new protoc.
_PROTO = "protocol/v1/login.proto"

_PROTOC = " ".join([
    "protoc",
    "-I$$(dirname $(location " + _PROTO + "))",
    "--cpp_out=$(RULEDIR)/cpp/protocol/v1",
    "--grpc_out=$(RULEDIR)/cpp/protocol/v1",
    "--plugin=protoc-gen-grpc=/usr/bin/grpc_cpp_plugin",
    "$(location " + _PROTO + ")",
])

# Each genrule runs the full protoc invocation; only the outputs it
# declares are kept, which keeps cc_library's srcs/hdrs typing clean.
genrule(
    name = "login_gencode_cc",
    srcs = [_PROTO],
    outs = [
        "cpp/protocol/v1/login.pb.cc",
        "cpp/protocol/v1/login.grpc.pb.cc",
    ],
    cmd = _PROTOC,
)

genrule(
    name = "login_gencode_h",
    srcs = [_PROTO],
    outs = [
        "cpp/protocol/v1/login.pb.h",
        "cpp/protocol/v1/login.grpc.pb.h",
    ],
    cmd = _PROTOC,
)

cc_library(
    name = "loginpb",
    srcs = [":login_gencode_cc"],
    hdrs = [":login_gencode_h"],
    # System packages (Arch `grpc` + `protobuf`); the wrapper carries
    # -lgrpc++ -lgrpc -lgpr -lprotobuf and propagates them to dependents.
    deps = [
        "//third_party:grpcpp",
    ],
    visibility = ["//visibility:public"],
)
