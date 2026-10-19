# Host-side tests for the shared Modbus framing code and the BMS register
# rules. Plain g++, no ESPHome.
CXX ?= g++
CXXFLAGS ?= -std=c++17 -O1 -g -Wall -Wextra -Werror

all: run

passive_link_test: passive_link_test.cpp ../components/eg4_modbus/eg4_modbus_frame.h \
		../components/eg4_bms/eg4_bms_registers.h
	$(CXX) $(CXXFLAGS) -o $@ $<

run: passive_link_test
	./passive_link_test eg4_link_frames.txt eg4_link_t13_frames.txt

clean:
	rm -f passive_link_test

.PHONY: all run clean
