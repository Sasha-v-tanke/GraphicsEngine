#include "tools/performance_hub/storage.h"

#include <filesystem>
#include <iostream>

int main(int argc, char** argv) {
    if (argc != 2) {
        return 2;
    }
    const auto storage = graphics_engine::performance_hub::Storage::Open(
        std::filesystem::path(argv[1]));
    if (!storage) {
        std::cerr << storage.error().message << '\n';
        return 1;
    }
    return 0;
}
