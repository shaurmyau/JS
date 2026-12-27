CC ?= cc
CFLAGS ?= -O3 -DNDEBUG -flto -std=c11 -Wall -Wextra -Wpedantic
LDFLAGS ?= -flto
BUILD := build
COMMON := ipc_shared.h

.PHONY: all clean
all: $(BUILD)/ipc-writer $(BUILD)/ipc-reader

$(BUILD):
	mkdir -p $@

$(BUILD)/ipc-writer: ipc_writer.c $(COMMON) | $(BUILD)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

$(BUILD)/ipc-reader: ipc_reader.c $(COMMON) | $(BUILD)
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

clean:
	rm -rf $(BUILD)
