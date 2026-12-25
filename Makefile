CXX ?= c++
MARCH ?= -march=native
CXXFLAGS ?= -O2 -g
FLAGS := -std=c++20 -pthread -Wall -Wextra -Wshadow -Wconversion -Wno-sign-conversion -Werror $(MARCH) $(CXXFLAGS)
OUT ?= build
PROGRAMS := recorder engine tool exchange venue venue_client pair safe

all: $(PROGRAMS:%=$(OUT)/%)
$(OUT)/%: src/%.cpp $(wildcard src/*.hpp)
	@mkdir -p $(OUT)
	$(CXX) $(FLAGS) $< -o $@
$(OUT)/%: tests/%.cpp $(wildcard src/*.hpp)
	@mkdir -p $(OUT)
	$(CXX) $(FLAGS) -Isrc $< -o $@
$(OUT)/%: live/%.cpp $(wildcard src/*.hpp)
	@mkdir -p $(OUT)
	$(CXX) $(FLAGS) -Isrc $< -o $@
TESTS := unit crashes match feed pair_node
HELPERS := pair_load pair_reader look
tests: $(TESTS:%=$(OUT)/%) $(HELPERS:%=$(OUT)/%)
check: all tests
	bad=0; for t in $(TESTS); do echo "== $$t"; $(OUT)/$$t || bad=1; done; exit $$bad
# The failure simulator: checks itself, then the pair, then the exchange, then one on the other.
sim: $(OUT)/sim_self $(OUT)/sim_log $(OUT)/sim_pair $(OUT)/sim_feed $(OUT)/sim_safe
	$(OUT)/sim_self && $(OUT)/sim_log && $(OUT)/sim_pair && $(OUT)/sim_feed --runs 5000 && $(OUT)/sim_safe --runs 3000
# Every order of events, for small cases of the pair's rules. With 4 cores and 3 GB it takes under 2 minutes.
every-order: $(OUT)/every_order
	$(OUT)/every_order
# Breaks the simulator one line at a time. Its own test has to notice each time.
sim-planted:
	python3 tests/sim_planted.py
demo: all
	python3 demo/server.py
# The engine and the exchange at work, on a page. RECORDING=DIR plays a recorder's log A instead of made up prices.
live: all $(OUT)/look
	python3 live/show.py $(if $(RECORDING),--recording "$(RECORDING)")
clean:
	rm -rf build build-asan
.PHONY: all tests check clean sim every-order sim-planted demo live
