CC = cc
CFLAGS = -O2
SPEC = .deps/spec
SOURCES = src/pcre2.c $(addprefix src/zx/,launch.c execute.c value.c native.c table.c lua.c protect.c frontend.c number.c load.c json.c resources.c async.c fiber.c)
FLAGS = -std=c11 -DZX_PORTABLE -Isrc -I$(SPEC)/src

.PHONY: all check restore clean
all: build/libzx.a

restore:
	python3 restore.py $(CACHE_REPO)

build/libzx.a: $(SOURCES) $(wildcard src/*.h src/zx/*.h src/zx/*.def) Makefile dependencies.json restore.py
	@test -f $(SPEC)/src/wire.h || { echo 'Run make restore first'; exit 1; }
	mkdir -p build
	@set -e; dir=$$(mktemp -d build/.objects.XXXXXXXX); trap 'rm -rf "$$dir"' EXIT; \
	for src in $(SOURCES); do \
	  $(CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) -c "$$src" -o "$$dir/$${src##*/}.o"; \
	done; \
	$(AR) rcs "$$dir/libzx.a" "$$dir"/*.o; mv "$$dir/libzx.a" $@

build/reader: tests/reader.c src/zx/context.c build/libzx.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) -D_DEFAULT_SOURCE $^ $(LDFLAGS) -lm -o $@

check: build/reader
	$(MAKE) -C $(SPEC) build/zx01-check build/zx01-ssa-oracle
	python3 tests/check.py
	python3 tests/result_types.py
	python3 tests/numeric_api.py

clean:
	rm -f build/libzx.a build/reader
