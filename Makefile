CC ?= cc
CFLAGS ?= -O2 -std=c11 -Wall -Wextra -Wpedantic
CPPFLAGS ?= -Iinclude
BUILD := build
LIB := $(BUILD)/libmzhttp.a
OBJ := $(BUILD)/mz_http.o

.PHONY: all clean test module-so module-container module-test module-clean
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

# ------------------------------------------------------------------
# MZX library module (mz-http-<platform>.mzx) — needs mzx_abi.h, which
# ships VENDORED in sdk/include (self-contained: no Mozhi checkout
# required). mozhi-runtime/ and $MOZHI_REPO are probed only to prefer
# a live checkout's header when one exists.
# ------------------------------------------------------------------
MZ_INC := $(if $(wildcard sdk/include/mzx_abi.h),sdk/include,$(if $(wildcard mozhi-runtime/interpreter/include),mozhi-runtime/interpreter/include,$(MOZHI_REPO)/interpreter/include))
MODULE_OBJ := $(BUILD)/mz_http_module.o
HELPERS_OBJ := $(BUILD)/mzx_value_helpers.o
MODULE_SO := $(BUILD)/mz-http.so

.PHONY: module-so module-container module-test module-clean

$(MODULE_OBJ): module/mz_http_module.c include/mz_http.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -I$(MZ_INC) -fPIC -c $< -o $@

$(HELPERS_OBJ): module/mzx_value_helpers.c | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -I$(MZ_INC) -fPIC -c $< -o $@

module-so: $(MODULE_SO)
$(MODULE_SO): $(MODULE_OBJ) $(HELPERS_OBJ) $(LIB) | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -fPIC -shared $(MODULE_OBJ) $(HELPERS_OBJ) $(LIB) -o $@

module-container: module-so
	python3 $(MZ_RELEASE_TOOLS) validate-meta mozhi.toml "$(MZ_RELEASE_REF)" --env-file $(BUILD)/build-meta.env
	$(MZ_BIN) pkg build --format mzx .
	$(MZ_BIN) pkg verify $(BUILD)/mz-http.mzx

module-test: module-so
	bash tests/module_test.sh "$(MZ_BIN)"

module-clean:
	rm -f $(MODULE_OBJ) $(HELPERS_OBJ) $(MODULE_SO) $(BUILD)/mz-http.mzx $(BUILD)/mz-http.so.sha256
