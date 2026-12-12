CXX ?= g++
CXXFLAGS ?= -O2 -std=c++17 -Wall -Wextra -pedantic
CPPFLAGS += -Iinclude
LDFLAGS ?=
PTHREAD := -pthread

LIB := build/libhammer.a
SOLVER_OBJS := build/physics.o
SERVICE_OBJS := build/service.o

.PHONY: all lib service bench test clean

all: service bench

build:
	mkdir -p build

$(LIB): $(SOLVER_OBJS) | build
	ar rcs $@ $^

build/physics.o: src/physics.cpp include/hammer/physics.hpp | build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

build/service.o: src/service.cpp src/json.hpp include/hammer/physics.hpp | build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

service: build/hammer-service

build/hammer-service: $(SERVICE_OBJS) $(LIB)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(PTHREAD) $(LDFLAGS)

bench: build/hammer-bench

build/hammer-bench: bench/bench.cpp $(LIB)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) bench/bench.cpp $(LIB) -o $@ $(LDFLAGS)

build/hammer-tests: tests/test_solver.cpp $(LIB)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) tests/test_solver.cpp $(LIB) -o $@ $(LDFLAGS)

test: build/hammer-tests
	./build/hammer-tests

clean:
	rm -rf build
