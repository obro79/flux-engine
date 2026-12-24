CXX ?= c++
MARCH ?= -march=native
CXXFLAGS ?= -O2 -g
FLAGS := -std=c++20 -pthread -Wall -Wextra -Wshadow -Wconversion -Wno-sign-conversion -Werror $(MARCH) $(CXXFLAGS)
OUT ?= build
PROGRAMS := recorder engine tool exchange

all: $(PROGRAMS:%=$(OUT)/%)
$(OUT)/%: src/%.cpp $(wildcard src/*.hpp)
	@mkdir -p $(OUT)
	$(CXX) $(FLAGS) $< -o $@
$(OUT)/%: tests/%.cpp $(wildcard src/*.hpp)
	@mkdir -p $(OUT)
	$(CXX) $(FLAGS) -Isrc $< -o $@
demo: all
	python3 demo/server.py
clean:
	rm -rf build build-asan
.PHONY: all clean demo
