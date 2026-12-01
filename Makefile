CXX      := g++
TARGET   := resosynth
SRCS     := main.cpp
OBJS     := $(SRCS:.cpp=.o)
DEPS     := $(OBJS:.o=.d)

PKG_CONFIG ?= pkg-config
PKGS       := rtmidi rtaudio

PKG_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(PKGS) 2>/dev/null)
PKG_LIBS   := $(shell $(PKG_CONFIG) --libs $(PKGS) 2>/dev/null)

ifeq ($(strip $(PKG_LIBS)),)
    PKG_CFLAGS := -I/usr/include/rtmidi -I/usr/include/rtaudio
    PKG_LIBS   := -lrtmidi -lrtaudio -lasound
endif

CXXFLAGS := -std=c++17 -O2 -Wall -Wextra -MMD -MP -pthread $(PKG_CFLAGS)
LDFLAGS  := -pthread
LDLIBS   := $(PKG_LIBS)

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CXX) $(LDFLAGS) -o $@ $^ $(LDLIBS)

%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c -o $@ $<

run: $(TARGET)
	./$(TARGET)

clean:
	rm -f $(OBJS) $(DEPS) $(TARGET)

-include $(DEPS)

.PHONY: all clean run
