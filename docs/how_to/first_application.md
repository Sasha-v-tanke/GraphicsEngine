# Установить GraphicsEngine и запустить первое приложение

На машине с Vulkan и GLFW вы соберёте приложение, которое покажет очищенный кадр в окне и завершится после
проверки счётчиков. Без Vulkan и GLFW вы сможете запустить кадровый цикл в тестах и вычисление через
установленный SDK.

## Подготовить окружение

Нужны CMake 3.31 или новее, компилятор и стандартная библиотека с поддержкой C++23, инструмент сборки
(ниже используется Ninja), Python 3.9 или новее и пакет GLM с конфигурацией CMake. Пресеты CI включают
тесты и требуют GoogleTest. В CI Linux используется Clang 23.

Для оконного вывода дополнительно нужны пакет GLFW с конфигурацией CMake, заголовки и загрузчик Vulkan,
**Vulkan Volk** с конфигурацией CMake (целевой пакет `vulkan-volk` в Homebrew), драйвер с поддержкой
Vulkan 1.3 и вывода на поверхность окна, а также работающая оконная сессия. Слои валидации устанавливаются
отдельно и для `ClearFrame` опциональны. Команды ниже выполняются в POSIX-совместимой оболочке. Если Clang 23 доступен как `clang++-23`,
задайте `export CXX=clang++-23` перед первой конфигурацией.

```sh
git clone https://github.com/Sasha-v-tanke/GraphicsEngine.git
cd GraphicsEngine
```

## Запустить цикл CPU без Vulkan и GLFW

`ci-lite` отключает оба backend. Запустите тесты [Application](../../application/test/runtime_mvp.cpp),
которые подставляют тестовое окно и выполняют кадровый цикл, задачи CPU и остановку runtime:

```sh
cmake --preset ci-lite -G Ninja
cmake --build --preset ci-lite --target GraphicsEngineApplicationTests
ctest --preset ci-lite -R '^GraphicsEngineApplicationTests$' --no-tests=error
```

Ожидается один успешный набор CTest. В установленном SDK без GLFW можно использовать модули CPU,
например [Math](../about/math.md). Публичного headless-окна для `Application` нет. Samples 1–3
компилируются и без GLFW, но при запуске запрашивают GLFW и получают `UNSUPPORTED`.
Тестовая фабрика окон доступна в дереве исходников.

## Показать первый кадр с Vulkan и GLFW

Соберите и запустите [ClearFrame](../../samples/sample_4_clear_frame/main.cpp) (sample 4) из корня репозитория:

```sh
cmake --preset ci-vulkan-glfw -G Ninja -DGRAPHICS_ENGINE_BUILD_SAMPLES=ON
cmake --build --preset ci-vulkan-glfw --target GraphicsEngineSampleClearFrame
./cmake-build-ci-vulkan-glfw/GraphicsEngineSampleClearFrame
```

В конфигурации [Application](../about/application.md) пример выбирает окно `EWindowType::GLFW` и
задаёт `Presentation = NGraphics::PresentationConfig{}`. `Game` остаётся пустым. `Run()` обрабатывает
события и выводит очищенное изображение. В окне виден однотонный синий фон. После как минимум 240
отправленных кадров пример сам запрашивает остановку. При штатном выходе он печатает равные ненулевые
счётчики `submitted=… completed=… recycled=…` и возвращает код 0. Для проверки этого порога оставьте
окно открытым до автоматического завершения.

`GetFrameDiagnostics()` доступен после `Run()`. `Submitted` считает отправленные кадры, `Completed` —
завершённую работу GPU, `Recycled` — освобождённые слоты за вычетом `Abandoned`. Последний счётчик
учитывает кадры, отброшенные до отправки при остановке. См. [диагностику кадров](../about/engine.md#время-и-диагностика).

## Установить SDK и подключить отдельный проект

Установите вариант, который вы собрали выше. Используйте разные префиксы для двух конфигураций.

```sh
sdk_root="$(mktemp -d)"
# После сборки ci-lite:
cmake --install cmake-build-ci-lite --prefix "$sdk_root/lite"
# После сборки ci-vulkan-glfw:
cmake --install cmake-build-ci-vulkan-glfw --prefix "$sdk_root/vulkan-glfw"
```

Создайте внешний проект в отдельном каталоге. Из корня репозитория выполните
`consumer_dir="$(mktemp -d)"` и сохраните следующие два файла в этом каталоге.

`CMakeLists.txt`

```cmake
cmake_minimum_required(VERSION 3.31)
project(FirstApplication LANGUAGES CXX)

find_package(GraphicsEngine REQUIRED CONFIG)

add_executable(FirstApplication main.cpp)
target_compile_features(FirstApplication PRIVATE cxx_std_23)
target_link_libraries(FirstApplication PRIVATE GraphicsEngine::GraphicsEngine)
```

`main.cpp` для варианта CPU-only

```cpp
#include <iostream>

#include <GraphicsEngine/math/vector.h>

int main() {
    const NMath::Vec3 normal = NMath::Cross({1.0F, 0.0F, 0.0F}, {0.0F, 1.0F, 0.0F});
    std::cout << "normal.z=" << normal.Z << '\n';
}
```

```sh
cmake -S "$consumer_dir" -B "$consumer_dir/build-lite" -G Ninja -DCMAKE_PREFIX_PATH="$sdk_root/lite"
cmake --build "$consumer_dir/build-lite"
"$consumer_dir/build-lite/FirstApplication"
```

Ожидается строка `normal.z=1` и код 0. Для оконного варианта замените строку поиска пакета на
`find_package(GraphicsEngine REQUIRED CONFIG COMPONENTS Vulkan GLFW)`. Затем из корня репозитория
скопируйте полный пример `ClearFrame` и соберите приложение с другим префиксом:

```sh
cp samples/sample_4_clear_frame/main.cpp "$consumer_dir/main.cpp"
cmake -S "$consumer_dir" -B "$consumer_dir/build-vulkan" -G Ninja -DCMAKE_PREFIX_PATH="$sdk_root/vulkan-glfw"
cmake --build "$consumer_dir/build-vulkan"
"$consumer_dir/build-vulkan/FirstApplication"
```

Ожидаются тот же очищенный кадр и те же условия завершения, что у `ClearFrame`. Пакет экспортирует
публичные заголовки `<GraphicsEngine/...>` и цель `GraphicsEngine::GraphicsEngine`. Компоненты проверяют
возможности сборки. Цели `GraphicsEngineSample…`, внутренний `NEngine::Engine` и тестовая фабрика
окон предназначены для дерева исходников. Подробнее в [описании пакета](../../cmake/README.md#устанавливаемый-пакет).

## Если сборка или запуск не удались

- CMake не находит `GraphicsEngine` или его зависимости. Проверьте префикс установки и наличие GLM,
  а для оконного SDK — GLFW, Vulkan и Vulkan Volk. Для зависимостей вне системных путей добавьте их
  префиксы в `CMAKE_PREFIX_PATH`. Для смены компилятора или SDK используйте отдельный каталог сборки.
- `GraphicsEngine_FOUND=FALSE` после запроса компонентов. Проверьте, что выбран установленный SDK с
  обоими компонентами `Vulkan` и `GLFW`. Пакет из `ci-lite` их не предоставляет.
- `UNSUPPORTED` при создании приложения. Проверьте выбранный backend, параметры сборки и наличие
  устройства с требуемыми возможностями. Если не загружается Vulkan, проверьте драйвер и выбранный ICD.
- `INVALID_STATE` при инициализации GLFW или создании окна. Запускайте из рабочей оконной сессии
  и создавайте окно в основном потоке. На Linux проверьте доступ к X11 или Wayland, включая
  `DISPLAY` или `WAYLAND_DISPLAY` для выбранного backend GLFW.
- Ошибка о недоступной валидации при `RequireValidation = true`. Установите
  `VK_LAYER_KHRONOS_validation` и проверьте, что загрузчик видит слои. `ClearFrame` использует настройки
  по умолчанию с необязательной валидацией.

Для запуска окна без вывода кадра, обработки событий и остановки см.
[Окно и жизненный цикл](window_and_lifecycle.md).
