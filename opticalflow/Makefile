# Optical flow library, built into camera-app from its own Makefile. This one
# runs the library's own tests: make -C opticalflow test
CXX ?= c++
CXXFLAGS ?= -O2 -pipe
override CXXFLAGS += -std=gnu++17 -Wall -Wextra -Werror -fno-exceptions -fno-rtti -Iinclude

.PHONY: test clean
test: build/test_klt
	./build/test_klt

build/test_klt: tests/test_klt.cpp src/klt.cpp include/opticalflow/klt.h
	mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_klt.cpp src/klt.cpp -lm

clean:
	rm -rf build
