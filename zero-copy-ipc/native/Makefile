CC ?= cc
CFLAGS ?= -O3 -DNDEBUG -flto -std=c11 -Wall -Wextra -Wpedantic
LDFLAGS ?= -flto
BUILD := build
COMMON := ipc_shared.h json_view.h

.PHONY: all clean test-json test-direct
all: $(BUILD)/ipc-writer

$(BUILD)/json-view-test: ../tests/json-view-test.c json_view.h | $(BUILD)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

test-json: $(BUILD)/json-view-test
	./$(BUILD)/json-view-test

$(BUILD)/test-writer: ../tests/direct-mmap-writer.c ipc_shared.h | $(BUILD)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

test-direct: $(BUILD)/test-writer
	bash ../scripts/build-addon.sh
	node ../tests/direct-addon-smoke.js

$(BUILD):
	mkdir -p $@

$(BUILD)/ipc-writer: ipc_writer.c $(COMMON) | $(BUILD)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

clean:
	rm -rf $(BUILD)
