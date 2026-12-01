CXX := g++
CXXFLAGS := -std=c++20 -O0 -Wall -Wextra -I src/common/include -I CRCpp/inc -MMD -MP

# Source files
COMMON_SRCS := $(wildcard src/common/src/*.cpp)

# Object files
OBJS := $(patsubst src/common/src/%.cpp, build/%.o, $(COMMON_SRCS))

# Everything except the demo main(), for programs that link USLP (see ../stack)
LIB_OBJS := $(filter-out build/main.o, $(OBJS))
LIB := build/libuslp.a

# Dependency files
DEPS := $(OBJS:.o=.d)

# Programs to build. All three are the same demo, as before main() moved to main.cpp.
PROGS := uslp packing utils

.PHONY: all lib clean

all: $(PROGS) lib

lib: $(LIB)

$(LIB): $(LIB_OBJS)
	@mkdir -p $(@D)
	ar rcs $@ $^

# Build programs
$(PROGS): build/main.o $(LIB) | bin
	$(CXX) build/main.o $(LIB) -o bin/$@

# Compile object files
build/%.o: src/common/src/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -c $< -o $@

# Create bin directory
bin:
	@mkdir -p bin

# Clean build artifacts
clean:
	rm -rf build bin

# Include dependency files
-include $(DEPS)