# Первая 3D-игра через установленный GraphicsEngine

[First3DGame](../../samples/sample_9_first_3d_game/main.cpp) — отдельный C++23 consumer. Он создаёт две сцены
вручную, выводит текстурированный куб через стандартный граф движка, переключает сцену и завершает `Run()`.
Для окна нужны Vulkan 1.3, GLFW и драйвер с поддержкой вывода на экран. Проекту нужны CMake 3.31+, Ninja,
компилятор C++23 и зависимости SDK (GLM, GLFW, Vulkan и Vulkan Volk).

## Собрать установленный consumer

Из корня репозитория:

```sh
cmake --preset ci-vulkan-glfw -G Ninja -DGRAPHICS_ENGINE_INSTALL=ON
cmake --build --preset ci-vulkan-glfw
sdk_root="$(mktemp -d)"
cmake --install cmake-build-ci-vulkan-glfw --prefix "$sdk_root"
cmake -S samples/sample_9_first_3d_game/consumer -B /tmp/first-3d-game-build -G Ninja \
    -DCMAKE_PREFIX_PATH="$sdk_root"
cmake --build /tmp/first-3d-game-build
/tmp/first-3d-game-build/First3DGame "$(pwd)/samples/sample_9_first_3d_game/assets"
```

Передайте полный путь к каталогу с `cube.obj` и `checker.png`. При запуске ожидаются сообщение о пропуске объекта,
затем `Material READY`, видимый движущийся куб, смена позиции после переключения сцены и итоговая строка со
`service starts=1 stops=1`, `scene_and_camera_switched=1` и равными ненулевыми `submitted`, `completed`, `recycled`.

## Что делает приложение

`ApplicationConfig` задаёт окно `GLFW`, один кадр в работе и `GameConfig{}` (режим `STANDARD_3D`).
Конструктор `Application` создаёт общий на весь срок жизни `ServiceManager`, `SceneManager` и `ResourceManager`.
Пример регистрирует `GameSession` через `GetServices().Register<GameSession>()`; его `Start` и `Stop` вызываются
вокруг `Run()`. Сервис и `GetResources()` сохраняются при смене сцены.

До `Run()` пример вызывает `LoadStandardGraphShaders(GetResources())`, синхронные CPU загрузчики
`LoadMesh` и `LoadImage`, затем `ResourceManager::Request`, `BeginLoading` и `PublishReady` для sampler.
Материал содержит логический pipeline `standard/opaque_textured` и identities изображения и sampler.
GPU объекты, RenderGraph, подготовку ресурсов и submit создаёт движок. Ни один callback приложения не вызывает
GPU API. Загрузчики выполняют ввод с диска, поэтому вызываются до `Run()`, а не в кадровом callback.

`GetScenes().CreateScene()` и `Acquire()` дают две сцены. В каждой `Scene::CreateEntity()` создаёт `EntityRef`
для камеры (`TransformComponent`, `CameraComponent`) и модели (`TransformComponent`, `RenderableComponent`).
Последний компонент хранит только handles mesh/material и `SKIP_OBJECT`. Изначально материал не готов:
`TryAcquire` возвращает пустой результат, и renderer пропускает объект. На восьмом `OnPostUpdate()` приложение
публикует уже подготовленный CPU материал через `PublishReady`; движок сам готовит GPU зависимости.

До `Run()` `GetScenes().Activate(first)` и `BindCamera(GetMainWindowView(), first, camera)` выбирают вид.
`OnUpdate()` выполняется на кадровом worker, а `OnPostUpdate()` после систем ECS и до extraction меняет
`TransformComponent`. После 120 кадров `RequestSceneActivation(second)` и
`RequestCameraBinding(view, second, camera)` ставят команды публикации для следующего зарезервированного кадра.
Прямой `SceneManager::Activate` во время `Run()` недопустим. После 240 кадров `RequestShutdown()` просит
закрыть окно; `Run()` дожидается CPU/GPU работ и останавливает сервис. `GetFrameDiagnostics()` после `Run()`
даёт счётчики отправленных, завершённых и освобождённых кадров.

## Диагностика

- `Usage: First3DGame <assets-directory>`: отсутствует аргумент каталога.
- `Mesh or image failed to load`: проверьте оба файла и путь. `ResourceManager::GetFailure(handle)` даёт
  подробность для отдельного ресурса.
- Отсутствующий, устаревший или выключенный camera binding даёт clear-only кадр. В
  `GetFrameDiagnostics()` доступны `ClearOnly` и `LastViewDiagnostic`.
- Если material, mesh или image не `READY`, объект пропускается по `SKIP_OBJECT`; приложение не ждёт ресурс
  в пользовательском render callback. Неверная identity pipeline или неготовые shader dependencies тоже
  удерживают объект от отправки, пока зависимости не готовы.
- Ошибки инициализации окна, устройства или surface выбрасываются из конструктора или `Run()` и печатаются
  в `stderr`. Для CPU проверки без дисплея используйте `GraphicsEngineApplicationTests`.


Для отдельной CPU-проверки установленного executable используйте `First3DGameAssets <assets-directory>`.
Она проверяет загрузку OBJ/PNG через публичный SDK без окна; не подтверждает GPU presentation.

Для CPU SDK конфигурируйте consumer с `-DFIRST_3D_GAME_ASSETS_ONLY=ON`: модуль GraphPresentation в таком SDK отсутствует.
Обычная конфигурация по-прежнему собирает полный First3DGame.
