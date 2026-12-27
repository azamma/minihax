CC ?= cc
PSPDEV ?= $(HOME)/Tools/psp/pspdev
CFLAGS ?= -std=c11 -Wall -Wextra -Werror
BUILD := build
CORE_SRC := agent.c stream.c tools.c
CORE_OBJ := $(CORE_SRC:%.c=$(BUILD)/%.o)
CJSON := vendor/cjson/cJSON.c
CJSON_H := vendor/cjson/cJSON.h

.PHONY: all test psp e2e clean

all: $(BUILD)/libminihax.a $(BUILD)/minihax
	@echo "built libminihax.a and minihax"

$(BUILD):
	@mkdir -p $(BUILD)

$(BUILD)/cjson.o: $(CJSON) $(CJSON_H) | $(BUILD)
	@$(CC) $(CFLAGS) -Wno-deprecated-declarations -O2 -Ivendor/cjson -c $(CJSON) -o $@

$(BUILD)/%.o: %.c minihax.h internal.h | $(BUILD)
	@$(CC) $(CFLAGS) -O2 -Ivendor/cjson -c $< -o $@

$(BUILD)/libminihax.a: $(CORE_OBJ) $(BUILD)/cjson.o
	@ar rcs $@ $(CORE_OBJ) $(BUILD)/cjson.o

$(BUILD)/minihax: main.c $(BUILD)/libminihax.a minihax.h
	@$(CC) $(CFLAGS) -O2 -I. main.c $(BUILD)/libminihax.a -o $@

TEST_CFLAGS := -std=c11 -Wall -Wextra -Werror -Wno-deprecated-declarations -g -O1 \
	-fsanitize=address,undefined
$(BUILD)/test_minihax: tests/test_minihax.c $(CORE_SRC) $(CJSON) minihax.h internal.h | $(BUILD)
	@$(CC) $(TEST_CFLAGS) -I. -Ivendor/cjson tests/test_minihax.c $(CORE_SRC) $(CJSON) -o $@

test: $(BUILD)/test_minihax
	@./$(BUILD)/test_minihax

PSP_CFLAGS := -std=c11 -O2 -G0 -Wall -Wextra -Werror -Wframe-larger-than=2048 -Wdouble-promotion
PSP_OBJ := $(CORE_SRC:%.c=$(BUILD)/psp/%.o)

$(BUILD)/psp:
	@mkdir -p $@

$(BUILD)/psp/%.o: %.c minihax.h internal.h | $(BUILD)/psp
	@$(PSPDEV)/bin/psp-gcc $(PSP_CFLAGS) -I. -I$(PSPDEV)/psp/include -c $< -o $@

psp: $(BUILD)/psp/libminihax.a
	@echo "built psp libminihax.a"

$(BUILD)/psp/libminihax.a: $(PSP_OBJ)
	@$(PSPDEV)/bin/psp-ar rcs $@ $(PSP_OBJ)

e2e: $(BUILD)/minihax
	@sh -c 'set -e; d=$$(mktemp -d); \
	  trap "rm -rf $$d" EXIT; \
	  printf "%s\n%s\n" \
	    "Create two Python files with the write tool. greet.py must define greet(name) that returns a greeting string starting with Hello and containing name. hello.py must import greet and print greet.greet(\"PSP\")." \
	    "Edit greet.py with the edit tool so greet(name) returns a greeting starting with Hi instead of Hello, keeping it valid Python." \
	    | ./$(BUILD)/minihax "$$d" >"$$d/log" 2>&1; \
	  test -f "$$d/hello.py"; test -f "$$d/greet.py"; \
	  python3 -c "import sys; sys.path.insert(0, sys.argv[1]); import greet; s = greet.greet(\"PSP\"); assert \"Hi\" in s and \"Hello\" not in s, s" "$$d"; \
	  python3 "$$d/hello.py" >"$$d/out"; grep -q "Hi" "$$d/out"; \
	  echo "e2e ok"'

clean:
	@rm -rf $(BUILD)
	@echo "cleaned"
