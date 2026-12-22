# Data files shipped with the server. Exported so tests can consume them as
# `data` deps (config_test parses the very confs/server.json the server
# starts from), which also keeps that file covered by `bazel test`.
exports_files(
    [
        "server.json",
        "login_db.sql",
        "docker-compose.yaml",
    ],
    visibility = ["//visibility:public"],
)
