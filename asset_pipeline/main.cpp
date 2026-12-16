#include <iostream>
#include <string_view>
#include <vector>

#include <GraphicsEngine/asset_pipeline/cli.h>

int main(int argc, char** argv) {
    std::vector<std::string_view> arguments;
    for (int index = 1; index < argc; ++index) {
        arguments.emplace_back(argv[index]);
    }
    const NAssetPipeline::ImporterRegistry registry;
    return NAssetPipeline::RunCli(arguments, registry, std::cout, std::cerr);
}
