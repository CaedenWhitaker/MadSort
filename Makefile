CXX ?= g++
ARCH ?= znver5
CXXFLAGS ?= -O3 -DNDEBUG
GENSORT ?= gensort
VALSORT ?= valsort

# Static build, as used for the benchmark runs.
madsort: src/madsort.cpp $(wildcard src/*.hpp) Makefile $(wildcard vendor/x86-simd-sort/src/*)
	$(CXX) $(CXXFLAGS) -march=$(ARCH) -std=c++20 -fopenmp -Isrc -Ivendor/x86-simd-sort/src $< -static -luring -o $@
check: madsort
	python3 tests/check.py ./madsort "$(GENSORT)" "$(VALSORT)"
clean:
	rm -f madsort
.PHONY: check clean
