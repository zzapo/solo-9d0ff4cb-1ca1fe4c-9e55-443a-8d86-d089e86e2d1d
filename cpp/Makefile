# 融冰求解库构建（无第三方依赖，C++17）
CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Iinclude
AR       ?= ar

BUILD := build
SRC_LIB := src/melt_solver.cpp src/melt_capi.cpp
OBJ_LIB := $(patsubst src/%.cpp,$(BUILD)/%.o,$(SRC_LIB))

.PHONY: all lib cli test clean
all: lib cli test

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/%.o: src/%.cpp | $(BUILD)
	$(CXX) $(CXXFLAGS) -fPIC -c $< -o $@

# 静态库（台架链接首选）
lib: $(BUILD)/libmelt.a $(BUILD)/libmelt.so

$(BUILD)/libmelt.a: $(OBJ_LIB)
	$(AR) rcs $@ $^

# 动态库
$(BUILD)/libmelt.so: $(OBJ_LIB)
	$(CXX) -shared -o $@ $^

# 命令行工具（静态链接本库及 C++ 运行时，部署到精简镜像无需 libstdc++）
cli: $(BUILD)/melt_cli
$(BUILD)/melt_cli: cli/melt_cli.cpp $(BUILD)/libmelt.a
	$(CXX) $(CXXFLAGS) -static-libstdc++ -static-libgcc $< $(BUILD)/libmelt.a -o $@

# 测试（静态链接）
test: $(BUILD)/test_melt
$(BUILD)/test_melt: tests/test_melt.cpp $(BUILD)/libmelt.a
	$(CXX) $(CXXFLAGS) $< $(BUILD)/libmelt.a -o $@
	./$(BUILD)/test_melt

clean:
	rm -rf $(BUILD)
