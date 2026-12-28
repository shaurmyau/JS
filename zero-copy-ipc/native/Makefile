CC ?= cc
CFLAGS ?= -O3 -DNDEBUG -flto -std=c11 -Wall -Wextra -Wpedantic
LDFLAGS ?= -flto
BUILD := build
COMMON := ipc_shared.h json_view.h

.PHONY: all clean test-json
all: $(BUILD)/ipc-writer $(BUILD)/ipc-reader

$(BUILD)/json-view-test: ../tests/json-view-test.c json_view.h | $(BUILD)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

test-json: $(BUILD)/json-view-test
	./$(BUILD)/json-view-test

$(BUILD):
	mkdir -p $@

$(BUILD)/ipc-writer: ipc_writer.c $(COMMON) | $(BUILD)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(BUILD)/ipc-reader: ipc_reader.c $(COMMON) | $(BUILD)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

clean:
	rm -rf $(BUILD)
