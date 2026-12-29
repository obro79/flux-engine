CXX ?= c++
MARCH ?= -march=native
CXXFLAGS ?= -O2 -g
FLAGS := -std=c++20 -pthread -Wall -Wextra -Wshadow -Wconversion -Wno-sign-conversion -Werror $(MARCH) $(CXXFLAGS)
OUT ?= build
PROGRAMS := recorder engine tool exchange venue venue_client pair safe nasdaq_gate itch_tool player judge day nasdaq_player nasdaq_follow nasdaq_judge

all: $(PROGRAMS:%=$(OUT)/%)
$(OUT)/%: src/%.cpp $(wildcard src/*.hpp src/nasdaq/*.hpp src/day/*.hpp)
	@mkdir -p $(OUT)
	$(CXX) $(FLAGS) $< -o $@
# The programs that cut a day out of Nasdaq's file, play it into the exchange, and judge it.
$(OUT)/%: src/day/%.cpp $(wildcard src/*.hpp src/nasdaq/*.hpp src/day/*.hpp)
	@mkdir -p $(OUT)
	$(CXX) $(FLAGS) $< -o $@
# Fuzzing: any bytes at all, wherever bytes from outside come in. Linux has a tool
# for it, libFuzzer. Apple's compiler does not, so there tests/fuzz_main.cpp does the
# same in a simpler way. This rule has to come before the next one.
FUZZERS := parse log checkpoint orders feed pair nasdaq_orders itch mold outside setup give state
FUZZ_SECONDS ?= 20
FUZZ_FLAGS := -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all
ifeq ($(shell uname),Darwin)
FUZZ_FLAGS += -fsanitize-coverage=inline-8bit-counters tests/fuzz_main.cpp
else
FUZZ_FLAGS += -fsanitize=fuzzer
endif
$(OUT)/fuzz_%: tests/fuzz_%.cpp $(wildcard src/*.hpp src/nasdaq/*.hpp src/day/*.hpp tests/fuzz_* tests/*.hpp) tests/match.cpp
	@mkdir -p $(OUT)
	$(CXX) $(FLAGS) $(FUZZ_FLAGS) -Isrc $< -o $@
# libFuzzer keeps what it finds in the first folder, so that is not the one with our seeds.
run_fuzz_%: $(OUT)/fuzz_%
	@mkdir -p $(OUT)/found/$*
	$< -max_total_time=$(FUZZ_SECONDS) -timeout=60 -artifact_prefix=$(OUT)/$*. $(OUT)/found/$* tests/fuzz_seeds/$*
fuzz: $(FUZZERS:%=run_fuzz_%)
.PRECIOUS: $(OUT)/fuzz_%
$(OUT)/%: tests/%.cpp $(wildcard src/*.hpp src/nasdaq/*.hpp src/day/*.hpp tests/*.hpp)
	@mkdir -p $(OUT)
	$(CXX) $(FLAGS) -Isrc $< -o $@
$(OUT)/%: live/%.cpp $(wildcard src/*.hpp src/nasdaq/*.hpp src/day/*.hpp)
	@mkdir -p $(OUT)
	$(CXX) $(FLAGS) -Isrc $< -o $@
TESTS := unit threads crashes match feed snapshot snapshot_files shelf forget takeovers pair_node late_release snapshot_without_leaders nasdaq_orders nasdaq_prices outside saved day_judge day_rules
HELPERS := pair_load pair_reader look nasdaq_mirror
$(OUT)/day_judge: src/day/judge.cpp
$(OUT)/saved: src/nasdaq_gate.cpp
tests: $(TESTS:%=$(OUT)/%) $(HELPERS:%=$(OUT)/%)
check: all tests
	bad=0; for t in check-cpp reference-match nasdaq; do $(MAKE) $$t || bad=1; done; exit $$bad
check-cpp: all tests
	bad=0; for t in $(TESTS); do echo "== $$t"; $(OUT)/$$t || bad=1; done; exit $$bad
# What programs share, shared by threads, under ThreadSanitizer. Needs clang: gcc refuses the fences in shared.hpp there.
tsan:
	$(MAKE) build-tsan/threads OUT=build-tsan CXXFLAGS="-O1 -g -fsanitize=thread -include tests/one_map.h"
	build-tsan/threads
# The failure simulator: checks itself, then the pair, then the exchange, then one on the other, then who plays a day into it, then the gateway.
sim: $(OUT)/sim_self $(OUT)/sim_log $(OUT)/sim_pair $(OUT)/sim_feed $(OUT)/sim_safe $(OUT)/sim_player $(OUT)/sim_nasdaq
	$(OUT)/sim_self && $(OUT)/sim_log && $(OUT)/sim_pair && $(OUT)/sim_feed --runs 5000 && $(OUT)/sim_safe --runs 3000 && $(OUT)/sim_player --runs 3000 && $(OUT)/sim_nasdaq --runs 1000
# Every order of events, for small cases of the pair's rules. With 4 cores and 5 GB it takes about 3 minutes.
every-order: $(OUT)/every_order
	$(OUT)/every_order
# Breaks the simulator one line at a time. Its own test has to notice each time.
sim-planted:
	python3 tests/sim_planted.py
# Nasdaq's formats, read from the documents a second time, a client written from nothing else, and
# the two readings against each other: 100,000 messages. About a minute.
nasdaq: $(OUT)/nasdaq_mirror
	bad=0; for t in reference.py client.py "mirror.py $(OUT)/nasdaq_mirror"; do echo "== nasdaq_$$t"; python3 tests/nasdaq_$$t || bad=1; done; exit $$bad
# Whole made-up days in those formats, with kills, freezes and lost prices, judged with the logs and without them. About eight minutes.
nasdaq-day: all
	python3 tests/nasdaq_day.py
# The gateway beside an exchange that forgets: away for too long, with an empty disk, with damaged messages, in the dark. And lies
# that fit together, told to the judge of a day. About 20 minutes. nasdaq_breaks.py has two floods more, which are not here.
BREAKS := dark dark_kill dark_later slow_copy beside frozen one_chaos busy_disk
gateway: all
	bad=0; for t in judge_breaks.py joined.py away.py "breaks.py $(BREAKS)" long_day.py; do echo "== nasdaq_$$t"; python3 tests/nasdaq_$$t || bad=1; done; exit $$bad
# Stories in which something must not happen, for one machine and for two. On Linux also with syncs held back, as in a power cut.
closely: all
	python3 tests/closely.py
	if [ "$$(uname)" = Linux ]; then python3 tests/power_linux.py; fi
# With a small disk of its own that fills up, breaks and loses its power. Linux, and only as root.
real-disk: all
	bad=0; for t in snapshot_disk.py "nasdaq_breaks.py real_dark full"; do echo "== $$t"; python3 tests/$$t || bad=1; done; exit $$bad
demo: all
	python3 demo/server.py
# A made-up trading day on a page, for whoever wants to kill the exchange. SCENARIO=FILE plays another one.
day: all
	python3 day/stage.py $(SCENARIO)
# The engine and the exchange at work, on a page. RECORDING=DIR plays a recorder's log A instead of made up prices.
live: all $(OUT)/look
	python3 live/show.py $(if $(RECORDING),--recording "$(RECORDING)")
clean:
	rm -rf build build-asan build-tsan
# The matching core against the same rules in Python, which shares no code with it.
reference-match: $(OUT)/match $(OUT)/outside
	python3 tests/reference_match.py 300000 1 $(OUT)/match
	python3 tests/reference_outside.py 5000 40 $(OUT)/outside
.PHONY: all tests check check-cpp reference-match tsan clean sim every-order sim-planted nasdaq nasdaq-day gateway closely real-disk demo live fuzz day
