.PHONY: proto proto-check apis build all test test-san test-asan test-tsan werror smoke clean

proto:
	./build_proto.sh

# Regenerate and fail if the checked-in generated sources no longer match the
# .proto files. The build consumes apis/cpp/**, not apis/protocol/**, so
# without this a proto edit could sit un-regenerated forever. (CI runs it.)
proto-check: proto
	git diff --exit-code -- apis/cpp

apis:
	bazel build //apis:all

build:
	bazel build //apps:all

all: proto build

# unit + integration tests (gtest); no database needed
test:
	bazel test //...

# the same suite under UndefinedBehaviourSanitizer
test-san:
	bazel test //... --config=san

# AddressSanitizer over the pure-logic targets only: the ones that link the
# prebuilt system protobuf cannot run under it (see the note in .bazelrc)
ASAN_TARGETS = \
	//apps:bin2ascii_test \
	//apps:blocking_queue_test \
	//apps:config_test \
	//apps:md5_test \
	//apps:strings_test
test-asan:
	bazel test $(ASAN_TARGETS) --config=asan

# ThreadSanitizer over the tests that actually exercise the shared state
# (Config's shared_mutex, Hub, BlockingQueue, the connection pool)
TSAN_TARGETS = \
	//apps:blocking_queue_test \
	//apps:config_test \
	//apps:conn_pool_test \
	//apps:hub_test
test-tsan:
	bazel test $(TSAN_TARGETS) --config=tsan

# -Wall -Wextra are on by default; this turns them into errors, as CI does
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
