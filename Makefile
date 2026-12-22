

.PHONY: proto apis build all test clean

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

clean:
	rm -rf ./apis/cpp/*
	rm -f *.log
	bazel clean
