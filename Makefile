CC = cc
CFLAGS = -O2
SPEC = .deps/spec
include portable.mk
FLAGS = -std=c11 -DZX_PORTABLE -Isrc -I$(SPEC)/src

.PHONY: all check restore clean
all: build/libzx.a

restore:
	python3 restore.py $(CACHE_REPO)

build/libzx.a: $(ZX_PORTABLE) $(wildcard src/*.h src/zx/*.h src/zx/*.def $(SPEC)/src/*.h) Makefile portable.mk dependencies.json restore.py
	@test -f $(SPEC)/src/wire.h || { echo 'Run make restore first'; exit 1; }
	mkdir -p build
	@set -e; dir=$$(mktemp -d build/.objects.XXXXXXXX); trap 'rm -rf "$$dir"' EXIT; \
	for src in $(ZX_PORTABLE); do \
	  $(CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) -c "$$src" -o "$$dir/$${src##*/}.o"; \
	done; \
	$(AR) rcs "$$dir/libzx.a" "$$dir"/*.o; mv "$$dir/libzx.a" $@

build/reader: tests/reader.c src/zx/context.c build/libzx.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) -D_DEFAULT_SOURCE $^ $(LDFLAGS) -lm -o $@

build/frontend: tests/frontend.c src/zx/context.c build/libzx.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) $^ $(LDFLAGS) -lm -o $@

build/conversions: tests/conversions.c src/zx/context.c build/libzx.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) -D_DEFAULT_SOURCE $^ $(LDFLAGS) -lm -o $@

build/pending: tests/pending.c src/zx/context.c build/libzx.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) -D_DEFAULT_SOURCE $^ $(LDFLAGS) -lm -o $@

build/partial-collection: tests/partial_collection.c src/zx/context.c build/libzx.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) -D_DEFAULT_SOURCE $^ $(LDFLAGS) -lm -o $@

build/plain-slots: tests/plain_slots.c src/zx/context.c build/libzx.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) -D_DEFAULT_SOURCE $^ $(LDFLAGS) -lm -o $@

build/isolated-wait: tests/isolated_wait.c src/zx/context.c build/libzx.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) -D_DEFAULT_SOURCE $^ $(LDFLAGS) -lm -o $@

build/indices: tests/indices.c src/zx/context.c build/libzx.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) -D_DEFAULT_SOURCE $^ $(LDFLAGS) -lm -o $@

build/parents: tests/parents.c src/zx/context.c build/libzx.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) -D_DEFAULT_SOURCE $^ $(LDFLAGS) -lm -o $@

build/call-roots: tests/call_roots.c src/zx/context.c build/libzx.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) -D_DEFAULT_SOURCE $^ $(LDFLAGS) -lm -o $@

build/memory-refs: tests/memory_refs.c src/zx/context.c build/libzx.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) -D_DEFAULT_SOURCE $^ $(LDFLAGS) -lm -o $@

build/memory-trim: tests/memory_trim.c src/zx/context.c build/libzx.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) -D_DEFAULT_SOURCE $^ $(LDFLAGS) -lm -o $@

build/repeated: tests/repeated.c src/zx/context.c build/libzx.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) -D_DEFAULT_SOURCE $^ $(LDFLAGS) -lm -o $@

build/text-joins: tests/text_joins.c src/zx/context.c build/libzx.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) -D_DEFAULT_SOURCE $^ $(LDFLAGS) -lm -o $@

build/utf-pairs: tests/utf_pairs.c src/zx/context.c build/libzx.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) -D_DEFAULT_SOURCE $^ $(LDFLAGS) -lm -o $@

build/vector-views: tests/vector_views.c src/zx/context.c build/libzx.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) -D_DEFAULT_SOURCE $^ $(LDFLAGS) -lm -o $@

build/text-search: tests/text_search.c src/zx/context.c build/libzx.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) -D_DEFAULT_SOURCE $^ $(LDFLAGS) -lm -o $@

build/context-switch: tests/context_switch.c src/zx/context.c build/libzx.a
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FLAGS) -D_DEFAULT_SOURCE $^ $(LDFLAGS) -lm -o $@

check: build/context-switch build/utf-pairs build/vector-views build/reader build/frontend build/conversions build/plain-slots build/pending build/repeated build/text-joins build/text-search build/parents build/indices build/isolated-wait build/memory-refs build/memory-trim build/call-roots build/partial-collection
	./build/context-switch
	./build/utf-pairs
	./build/vector-views
	./build/text-search
	./build/isolated-wait
	./build/parents
	./build/memory-refs
	./build/call-roots
	./build/memory-trim
	./build/indices
	./build/text-joins
	./build/repeated
	./build/plain-slots
	./build/pending
	./build/partial-collection
	./build/conversions
	./build/frontend
	$(MAKE) -C $(SPEC) build/zx01-check build/zx01-ssa-oracle
	python3 $(SPEC)/tests/run.py --runner './build/reader {} --run'
	ZX_SPEC_DIR="$(abspath $(SPEC))" python3 tests/check.py
	ZX_SPEC_DIR="$(abspath $(SPEC))" python3 tests/trusted_bodies.py
	ZX_SPEC_DIR="$(abspath $(SPEC))" python3 tests/refused_images.py
	ZX_SPEC_DIR="$(abspath $(SPEC))" python3 tests/result_types.py
	ZX_SPEC_DIR="$(abspath $(SPEC))" python3 tests/value_tree.py
	ZX_SPEC_DIR="$(abspath $(SPEC))" python3 tests/decoder_graph.py
	ZX_SPEC_DIR="$(abspath $(SPEC))" python3 tests/numeric_api.py

clean:
	rm -f build/utf-pairs build/vector-views build/libzx.a build/reader build/frontend build/conversions build/plain-slots build/pending build/repeated build/text-joins build/text-search build/parents build/indices build/isolated-wait build/memory-refs build/memory-trim build/call-roots build/partial-collection
