# Generated files all go in build/
B = build
CPPPP = cpppp
CC = gcc
CFLAGS = -std=c99 -pedantic -Wall -Wextra -g
TEST_MAX_BITS = 32

all: $(B)/rbhash.o

# The shared core: every word size up to 64 bits
$(B)/rbhash.c $(B)/rbhash.h: rbhash.cpppp
	mkdir -p $(B)
	$(CPPPP) rbhash.cpppp -p max_bits=64 -o public=$(B)/rbhash.h -o $(B)/rbhash.c
	rm -f $(B)/rbhash.[ch].[0-9]*

$(B)/rbhash.o: $(B)/rbhash.c $(B)/rbhash.h
	$(CC) $(CFLAGS) -O2 -c -o $@ $(B)/rbhash.c

# Interactive demo, as a single compilation unit
demo: $(B)/rbhash-demo
$(B)/rbhash-demo: rbhash.cpppp
	mkdir -p $(B)/demo
	$(CPPPP) rbhash.cpppp -p max_bits=16 --features=print,demo -o public=$(B)/demo/rbhash.h -o $(B)/demo/rbhash.c
	rm -f $(B)/demo/rbhash.[ch].[0-9]*
	$(CC) $(CFLAGS) -O1 -o $@ $(B)/demo/rbhash.c

# Fuzz test: a wrapper template (test/fuzz.cpppp) compiled against a separately
# generated core, under several optimizer settings.  "make test QUICK=quick"
# runs fewer seeds.
$(B)/test/fuzz.c: rbhash.cpppp test/fuzz.cpppp
	mkdir -p $(B)/test
	$(CPPPP) rbhash.cpppp -p max_bits=$(TEST_MAX_BITS) -o public=$(B)/test/rbhash.h -o $(B)/test/rbhash.c
	$(CPPPP) test/fuzz.cpppp -p max_bits=$(TEST_MAX_BITS) -o $(B)/test/fuzz.c
	rm -f $(B)/test/*.[ch].[0-9]*

TEST_SRC = $(B)/test/fuzz.c $(B)/test/rbhash.c
test: $(B)/test/fuzz.c
	$(CC) $(CFLAGS) -O2 -fsanitize=address,undefined -o $(B)/test/fuzz-asan $(TEST_SRC)
	$(CC) $(CFLAGS) -O2 -o $(B)/test/fuzz-O2 $(TEST_SRC)
	$(CC) $(CFLAGS) -O3 -DNDEBUG -o $(B)/test/fuzz-O3-ndebug $(TEST_SRC)
	$(CC) $(CFLAGS) -O3 -flto -DNDEBUG -o $(B)/test/fuzz-O3-lto $(TEST_SRC)
	$(CC) $(CFLAGS) -O2 -fno-strict-aliasing -DRBHASH_RUN_WITH_SCISSORS=1 -o $(B)/test/fuzz-scissors $(TEST_SRC)
	$(B)/test/fuzz-asan quick > $(B)/test/fuzz-asan.log || { tail $(B)/test/fuzz-asan.log; exit 1; }
	for t in O2 O3-ndebug O3-lto scissors; do \
	  $(B)/test/fuzz-$$t $(QUICK) > $(B)/test/fuzz-$$t.log || { grep -v '^ok' $(B)/test/fuzz-$$t.log | head -20; exit 1; }; \
	  echo "fuzz-$$t: `tail -1 $(B)/test/fuzz-$$t.log`"; \
	done

clean:
	rm -rf $(B)

.PHONY: all demo test bench perf-bench clean

BENCH_MIN_BITS = 8
# Benchmark against std::map and std::unordered_map (needs g++)
bench: $(B)/bench/bench
	$(B)/bench/bench
$(B)/bench/bench: rbhash.cpppp bench/intmap.cpppp bench/bench.cpp
	mkdir -p $(B)/bench
	$(CPPPP) rbhash.cpppp -p min_bits=$(BENCH_MIN_BITS) -p max_bits=32 -p feature_print=0 -o public=$(B)/bench/rbhash.h -o $(B)/bench/rbhash.c
	$(CPPPP) bench/intmap.cpppp -p min_bits=$(BENCH_MIN_BITS) -o public=$(B)/bench/intmap.h -o $(B)/bench/intmap.c
	rm -f $(B)/bench/*.[ch].[0-9]*
	$(CC) -std=c99 -Wall -Wextra -O2 -DNDEBUG -c -o $(B)/bench/rbhash.o $(B)/bench/rbhash.c
	$(CC) -std=c99 -Wall -Wextra -O2 -DNDEBUG -c -o $(B)/bench/intmap.o $(B)/bench/intmap.c
	g++ -std=c++17 -Wall -O2 -DNDEBUG -I$(B)/bench -o $@ bench/bench.cpp $(B)/bench/intmap.o $(B)/bench/rbhash.o

# The same benchmark, counting cycles/instructions/misses per operation with hardware counters
# (perf_event_open, as used by perf stat), pinned to one cpu
perf-bench: $(B)/bench/bench
	taskset -c 3 $(B)/bench/bench counters
