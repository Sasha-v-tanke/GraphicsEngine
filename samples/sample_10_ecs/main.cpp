#include "scenario.h"

#include <exception>
#include <iostream>

int main() {
    try {
        NScene::Scene scene{"ECS sample"};
        NEcsSample::RunScenario(scene);
        std::cout << "ECS scenario passed\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << exception.what() << '\n';
        return 1;
    }
}
