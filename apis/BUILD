load("@rules_cc//cc:defs.bzl", "cc_library")

cc_library(
    name = "loginpb",
    srcs = [
        'cpp/protocol/v1/login.grpc.pb.cc',
        'cpp/protocol/v1/login.pb.cc',
    ],
    hdrs = [
        'cpp/protocol/v1/login.grpc.pb.h',
        'cpp/protocol/v1/login.pb.h',
    ],
    # System packages (Arch `grpc` + `protobuf`); the wrapper carries
    # -lgrpc++ -lgrpc -lgpr -lprotobuf and propagates them to dependents.
    deps = [
        '//third_party:grpcpp',
    ],
    visibility = ["//visibility:public"],
)