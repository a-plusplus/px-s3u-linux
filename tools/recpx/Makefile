CXX = g++
CXXFLAGS = -O2 -Wall -Wno-deprecated-declarations -std=c++17 $(shell pkg-config --cflags libusb-1.0 libcrypto)
LDFLAGS = $(shell pkg-config --libs libusb-1.0 libcrypto) -lpthread

USE_B25 ?= 1
ifeq ($(USE_B25),1)
    CXXFLAGS += -DUSE_B25 $(shell pkg-config --cflags libaribb25 libpcsclite 2>/dev/null || echo "-I/usr/local/include -I/usr/include/PCSC")
    LDFLAGS += $(shell pkg-config --libs libaribb25 libpcsclite 2>/dev/null || echo "-L/usr/local/lib -laribb25 -lpcsclite")
endif

TARGET = recpx
SOURCES = recpx.cpp
OBJECTS = $(SOURCES:.cpp=.o)

all: $(TARGET)

$(TARGET): $(OBJECTS)
	$(CXX) $(OBJECTS) $(LDFLAGS) -o $(TARGET)

%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

clean:
	rm -f $(OBJECTS) $(TARGET)

install: $(TARGET)
	install -m 755 $(TARGET) /usr/local/bin/

.PHONY: all clean install
