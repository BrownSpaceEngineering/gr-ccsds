CXX = g++
CXXFLAGS = -std=c++20 -Wall -Wextra

SRC = $(wildcard src/*.cpp)
OBJ = $(patsubst src/%.cpp,build/%.o,$(SRC))
TEST_OBJ = $(filter-out build/main.o,$(OBJ))
TEST_SRC = $(wildcard test/*.cpp)
TEST_BIN = $(patsubst test/%.cpp,bin/%,$(TEST_SRC))

NAME = spp

.PHONY: all lib run test clean

all: bin/$(NAME) lib

# Library without main.cpp, for programs that link SPP (see ../stack)
lib: build/libspp.a

build/libspp.a: $(TEST_OBJ)
	@mkdir -p $(@D)
	ar rcs $@ $^

run: bin/$(NAME)
	./bin/$(NAME)

test: $(TEST_BIN)
	@set -e; for test_bin in $(TEST_BIN); do ./$$test_bin; done

bin/$(NAME): $(OBJ)
	@mkdir -p $(@D)
	$(CXX) -o $@ $^

bin/test_%: test/test_%.cpp $(TEST_OBJ)
	@mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -Isrc -o $@ $^

build/%.o: src/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -o $@ -c $<

-include $(OBJ:.o=.d)

clean:
	rm -rf build bin
