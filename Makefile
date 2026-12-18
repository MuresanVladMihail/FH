OS=$(shell uname -s)

CC = gcc
CFLAGS = -std=c99 -DFH_USE_MAIN_FUNC=1
LDFLAGS =
DEBUG_SAN_CFLAGS = -O1 -g3 -fno-omit-frame-pointer -fno-optimize-sibling-calls \
  -Wall -Wextra -Wpedantic -Wshadow -Wundef -Wconversion -Wstrict-prototypes \
  -Wmissing-prototypes -Wmissing-declarations -Wredundant-decls \
  -Wdouble-promotion -Wformat=2 -Wcast-qual -Wwrite-strings \
  -fsanitize=address,undefined \
  -fno-sanitize-recover=all
DEBUG_DEV_CFLAGS = -O0 -g3 -fno-omit-frame-pointer -fno-optimize-sibling-calls \
  -Wall -Wextra -Wpedantic -Wshadow -Wundef -Wconversion -Wstrict-prototypes \
  -Wmissing-prototypes -Wmissing-declarations -Wredundant-decls \
  -Wdouble-promotion -Wformat=2 -Wcast-qual -Wwrite-strings
LIBS = -lm -ldl

ifeq ($(OS), Darwin)
	CC = clang
	LIBS := $(filter-out -ldl,$(LIBS))
endif
ifeq ($(OS), OpenBSD)
	CC = clang
	LIBS := $(filter-out -ldl,$(LIBS))
endif


ifeq ($(OS), Windows_NT)
	CC = x86_64-w64-mingw32-gcc
endif 

# A MinGW target, native (MSYS2) or cross-compiling (make CC=x86_64-w64-mingw32-gcc):
# there is no libdl, LoadLibrary comes from kernel32.
ifneq ($(findstring mingw,$(shell $(CC) -dumpmachine 2>/dev/null)),)
	LIBS := $(filter-out -ldl,$(LIBS))
ifneq ($(NET), 0)
	LIBS += -lws2_32 -lwinmm
endif
endif

# `make NET=0` leaves networking out: no socket code, nothing to link for it.
# net_is_supported() is false then, and net_host() and net_client() fail.
ifeq ($(NET), 0)
	CFLAGS += -DFH_NO_NET
endif

OBJS = src/main.o
OBJS += src/crypto/bcrypt.o src/crypto/mt19937.o src/crypto/mt19937-jump.o src/crypto/md5.o \
		src/tar/microtar.o src/regex/re.o src/vec/vec.o src/map/map.o src/util.o src/input.o src/buffer.o src/stack.o src/symtab.o \
		src/operator.o src/tokenizer.o src/parser.o src/ast.o src/dump_ast.o \
		src/compiler.o src/dump_bytecode.o src/vm.o src/gc.o \
		src/map.o src/value.o src/array.o src/pool.o src/c_args.o src/src_loc.o src/program.o src/c_funcs.o src/cJSON.o \
		src/net/packet.o src/net/history.o src/net/transport.o src/net/net_funcs.o
SRCS=$(patsubst %.o,%.c,$(OBJS)) 

CHECK_SCRIPT = tests/test.fh

# Possible inputs: debug, debug_dev, debug2, release, debug_san, asan and gcdebug.
# Note: leave no spaces behind or after the equal sign below
TARGETS =release

# Object files don't encode which TARGETS config they were built with, so
# switching configs (e.g. `make` then `make TARGETS=debug`) without an
# intervening `make clean` would otherwise silently link together objects
# built with different flags, producing a broken binary. Track the last
# used TARGETS in a stamp file and force a full rebuild when it changes.
LAST_TARGETS_FILE := .last_targets
LAST_TARGETS := $(shell cat $(LAST_TARGETS_FILE) 2>/dev/null)
THIS_TARGETS := $(strip $(TARGETS) $(if $(filter 0,$(NET)),no-net))
ifneq ($(THIS_TARGETS),$(LAST_TARGETS))
$(shell touch $(SRCS) 2>/dev/null)
$(shell echo $(THIS_TARGETS) > $(LAST_TARGETS_FILE))
endif

ifeq ($(TARGETS), debug_dev)
	CFLAGS += $(DEBUG_DEV_CFLAGS)
endif
ifeq ($(TARGETS), debug)
	CFLAGS += -O0 -g3 -pedantic -Wall -Wextra -Wundef -Wstrict-prototypes -Wmissing-prototypes -Wmissing-declarations
endif
ifeq ($(TARGETS), debug2) # Used for gprof
	CFLAGS += -O0 -g3 -pedantic-errors -pg -Wall -Wextra -Wundef -no-pie
endif
ifeq ($(TARGETS), debug_san)
	CFLAGS += $(DEBUG_SAN_CFLAGS)
	LDFLAGS += $(DEBUG_SAN_LDFLAGS)
endif
ifeq ($(TARGETS), release)
	CFLAGS += -O3 -DNDEBUG -flto -fomit-frame-pointer -march=native
endif
ifeq ($(TARGETS), asan)
	CFLAGS += -fsanitize=address -fno-omit-frame-pointer -O -g -Wall -Wextra
endif
# asan plus the collector's root verifier: every GC checks that each root
# still points at a live object, so a dangling root is reported where it is
# introduced instead of crashing somewhere else, one run in five.
ifeq ($(TARGETS), gcdebug)
	CFLAGS += -fsanitize=address -fno-omit-frame-pointer -O1 -g -Wall -Wextra -DFH_GC_DEBUG
endif

all: build

build: fh
	@echo
	@echo "Compilation successful!  Try these examples:"
	@echo
	@echo "  ./fh tests/test.fh"
	@echo

# .last_cc names the compiler fh was linked with: run_tests.sh builds
# tests/embed/run_pack with it, from the same objects.
fh: $(OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJS) $(LIBS)
	@echo '$(CC)' > .last_cc

# An object depends on the headers its source includes too: the compiler
# lists them in a .d file next to the object, read back below. Without it a
# changed header, such as a struct growing in program.h, left every other
# object built against the old one, and the binary crashed.
DEPFLAGS = -MMD -MP

%.o: %.c
	$(CC) $(CFLAGS) $(DEPFLAGS) -o $@ -c $<

.c.o:
	$(CC) $(CFLAGS) $(DEPFLAGS) -o $@ -c $<

-include $(OBJS:.o=.d)

check: debug
	valgrind --track-origins=yes --leak-check=full --show-leak-kinds=all ./fh -d $(CHECK_SCRIPT) arg1 arg2

test: debug
	./fh tests/mandel_color.fh

install:
ifeq ($(OS), Linux)
	sudo mkdir -p /usr/local/include/fh /usr/local/include/fh/map /usr/local/include/fh/vec /usr/local/include/fh/regex /usr/local/include/fh/tar /usr/local/include/fh/crypto
	sudo cp src/*.h /usr/local/include/fh
	sudo cp src/map/*.h /usr/local/include/fh/map/
	sudo cp src/vec/*.h /usr/local/include/fh/vec/
	sudo cp src/tar/*.h /usr/local/include/fh/tar/
	sudo cp src/crypto/*.h /usr/local/include/fh/crypto/
	sudo cp src/regex/*.h /usr/local/include/fh/regex
	sudo cp fh /usr/local/bin
endif
ifeq ($(OS), OpenBSD)
	mkdir -p /usr/local/include/fh /usr/local/include/fh/map /usr/local/include/fh/vec /usr/local/include/fh/regex /usr/local/include/fh/tar /usr/local/include/fh/crypto
	cp src/*.h /usr/local/include/fh
	cp src/map/*.h /usr/local/include/fh/map/
	cp src/vec/*.h /usr/local/include/fh/vec/
	cp src/tar/*.h /usr/local/include/fh/tar/
	cp src/crypto/*.h /usr/local/include/fh/crypto/
	cp src/regex/*.h /usr/local/include/fh/regex
	cp fh /usr/local/bin
endif
ifeq ($(OS), Darwin)
	sudo mkdir -p /usr/local/include/fh /usr/local/include/fh/map /usr/local/include/fh/vec /usr/local/include/fh/regex /usr/local/include/fh/tar /usr/local/include/fh/crypto
	sudo cp src/*.h /usr/local/include/fh
	sudo cp src/map/*.h /usr/local/include/fh/map/
	sudo cp src/vec/*.h /usr/local/include/fh/vec/
	sudo cp src/tar/*.h /usr/local/include/fh/tar/
	sudo cp src/crypto/*.h /usr/local/include/fh/crypto/
	sudo cp src/regex/*.h /usr/local/include/fh/regex
	sudo cp fh /usr/local/bin
endif
#TODO: What about Windows?

uninstall:
ifeq ($(OS), Linux)
	sudo rm -rf /usr/local/bin/fh
	sudo rm -rf /usr/local/include/fh
endif
ifeq ($(OS), Darwin)
	sudo rm -rf /usr/local/bin/fh
	sudo rm -rf /usr/local/include/fh
endif
#TODO: What about Windows?

#----------Create custom dynamic library for testing purpose-------------#
ifeq ($(OS), Linux)
test_dynamic_lib:
	$(CC) -I/usr/local/include/fh -c $(CFLAGS) -fPIC tests/dynamic_libraries/*.c
	$(CC) -shared -fPIC $(SRCS) -o libcustom.so custom_library.o $(LIBS)
	mv libcustom.so tests/dynamic_libraries/
	rm -f custom_library.o
endif
ifeq ($(OS), OpenBSD)
test_dynamic_lib:
	$(CC) -I/usr/local/include/fh -c $(CFLAGS) -fPIC tests/dynamic_libraries/*.c
	$(CC) -shared -fPIC $(SRCS) -o libcustom.so custom_library.o $(LIBS)
	mv libcustom.so tests/dynamic_libraries/
	rm -f custom_library.o
endif
ifeq ($(OS), Darwin)
test_dynamic_lib:
	$(CC) -c $(CFLAGS) tests/dynamic_libraries/*.c
	$(CC) -dynamiclib $(SRCS) -o libcustom.dylib custom_library.o $(LIBS)
	mv libcustom.dylib tests/dynamic_libraries/
	rm -f custom_library.o
endif 
ifeq ($(OS), Windows_NT)
test_dynamic_lib:
	$(CC) -c $(CFLAGS) -fPIC tests/dynamic_libraries/*.c
	$(CC) -shared -fPIC $(SRCS) -o libcustom.dll custom_library.o $(LIBS)
	mv libcustom.so tests/dynamic_libraries/
	rm -f custom_library.o
endif
#----------END Create custom dynamic library for testing purpose-------------#

asan:
	$(MAKE) clean
	$(MAKE) CFLAGS="$(CFLAGS) -fsanitize=address -fno-omit-frame-pointer -g -O1" \
	        LDFLAGS="$(LDFLAGS) -fsanitize=address" \
	        fh

clean:
	rm -f fh fh.exe src/*.o src/*.d *~ src/*/*.o src/*/*.d tests/dynamic_libraries/*.so tests/net/fuzz
	rm -rf $(EMBED_TEST) $(EMBED_TEST).exe $(EMBED_TEST).dSYM $(OOM_TEST)

.PHONY: $(TARGETS) build clean check test dump_exported_symbols dynamic_lib_test install uninstall

# fh_run_pack() and fh_run_string() called from C, as a host calls them: the
# objects fh is built from, without main.o, and main.c again without its
# main(). Built with the same TARGETS as fh, so under the same sanitizers.
# See tests/embed/test_run_pack.c.
EMBED_TEST = tests/embed/run_pack
EMBED_OBJS = $(filter-out src/main.o,$(OBJS))
$(EMBED_TEST): tests/embed/test_run_pack.c src/main.c $(EMBED_OBJS)
	$(CC) $(CFLAGS) -UFH_USE_MAIN_FUNC $(LDFLAGS) -o $@ tests/embed/test_run_pack.c src/main.c \
		$(EMBED_OBJS) $(LIBS)

.PHONY: test-embed
test-embed: $(EMBED_TEST)
	./$(EMBED_TEST)

# Out of memory at every allocation of the parser's, and then the compiler's,
# one at a time: fh linked with tests/oom/oom.c, which GNU ld's --wrap puts
# in front of malloc(), calloc() and realloc(). Linux only, and not with
# TARGETS=release, whose link-time optimization can inline what --wrap needs
# to see called. The CI sanitizer jobs run it. See tests/oom/run.sh.
OOM_TEST = tests/oom/fh_oom
OOM_WRAP = -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc \
	-Wl,--wrap=fh_parse,--wrap=fh_parse_function_body,--wrap=fh_compile
$(OOM_TEST): tests/oom/oom.c $(OBJS)
	@if [ "$(OS)" != Linux ]; then echo "make test-oom: GNU ld's --wrap is on Linux only" >&2; exit 1; fi
	@if [ "$(TARGETS)" = release ]; then echo "make test-oom: not with TARGETS=release" >&2; exit 1; fi
	$(CC) $(CFLAGS) $(LDFLAGS) $(OOM_WRAP) -o $@ tests/oom/oom.c $(OBJS) $(LIBS)

.PHONY: test-oom
test-oom: $(OOM_TEST)
	sh tests/oom/run.sh ./$(OOM_TEST) parse
	sh tests/oom/run.sh ./$(OOM_TEST) compile

.PHONY: test-gc test-suite
test-gc: fh
	@set -e; for test in tests/test_*gc*.fh; do echo "$$test"; ./fh "$$test"; done

test-suite: fh $(EMBED_TEST)
	@set -e; for test in tests/test_*.fh; do echo "$$test"; ./fh "$$test"; done
	@set -e; for test in tests/test_*.sh; do echo "$$test"; sh "$$test" ./fh; done
	@echo $(EMBED_TEST); ./$(EMBED_TEST)

# Damaged packets, snapshots and datagrams, under ASan and UBSan. See
# tests/net/fuzz.c.
FUZZ_SECONDS = 5
.PHONY: fuzz-net
fuzz-net:
	$(CC) -std=c99 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
		$(if $(filter 0,$(NET)),-DFH_NO_NET) -o tests/net/fuzz \
		tests/net/fuzz.c src/net/packet.c src/net/history.c src/net/transport.c $(LIBS)
	./tests/net/fuzz $(FUZZ_SECONDS)
