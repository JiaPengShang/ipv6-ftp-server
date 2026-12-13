# Build:  make          Run tests:  make test          Clean:  make clean
CXXFLAGS ?= -O2 -Wall -Wextra -std=c++11
SRC      := server.cpp

ifeq ($(OS),Windows_NT)
  TARGET := ftp-server.exe
  LDLIBS := -lws2_32
  RM     := del /Q
else
  TARGET := ftp-server
  RM     := rm -f
endif

all: $(TARGET)

$(TARGET): $(SRC)
	$(CXX) $(CXXFLAGS) -o $@ $< $(LDLIBS)

test: $(TARGET)
	python3 tests/smoke_test.py ./$(TARGET)

clean:
	$(RM) $(TARGET)

.PHONY: all test clean
