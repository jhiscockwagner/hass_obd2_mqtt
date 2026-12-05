# Host-side unit tests for the pure C++ firmware core (no ESPHome / hardware required).
CXX ?= g++
CXXFLAGS ?= -std=c++17 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer

test: test_core test_device_model device_sim
	./test_core
	./test_device_model

test_core: test_core.cpp test_framework.h $(wildcard ../../firmware/components/obd2/core_*.h)
	$(CXX) $(CXXFLAGS) -o $@ test_core.cpp

test_device_model: test_device_model.cpp test_framework.h $(wildcard ../../firmware/components/obd2/core_*.h)
	$(CXX) $(CXXFLAGS) -o $@ test_device_model.cpp

device_sim: device_sim.cpp $(wildcard ../../firmware/components/obd2/core_*.h)
	$(CXX) $(CXXFLAGS) -o $@ device_sim.cpp

clean:
	rm -f test_core test_device_model device_sim
.PHONY: test clean

