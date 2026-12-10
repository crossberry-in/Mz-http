CC ?= cc
CFLAGS ?= -O2 -std=c11 -Wall -Wextra -Wpedantic
CPPFLAGS ?= -Iinclude
BUILD := build
LIB := $(BUILD)/libmzhttp.a
OBJ := $(BUILD)/mz_http.o

.PHONY: all clean test
all: $(BUILD)/hello

$(BUILD):
	mkdir -p $(BUILD)

$(OBJ): src/mz_http.c include/mz_http.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(LIB): $(OBJ)
	ar rcs $@ $^

$(BUILD)/hello: examples/hello.c $(LIB)
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(LIB) -o $@

test: all
	@echo "Build smoke test passed. Run ./build/hello and curl http://127.0.0.1:8080/"

clean:
	rm -rf $(BUILD)
