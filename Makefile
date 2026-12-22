

.PHONY: proto apis build all test smoke clean werror

proto:
	./build_proto.sh

apis:
	bazel build //apis:all

build:
	bazel build //apps:all

all: proto build

# unit + integration tests (gtest); no database needed
test:
	bazel test //...

# -Wall -Wextra are on by default; this turns them into errors
werror:
	bazel build //... --config=werror

# end-to-end against the real server binaries and a real MySQL
# (docker compose -f confs/docker-compose.yaml up -d first)
smoke: build
	python3 tools/smoke_test.py

clean:
	rm -rf ./apis/cpp/*
	rm -f *.log
	bazel clean
