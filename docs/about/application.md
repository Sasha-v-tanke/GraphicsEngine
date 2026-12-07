# Application — жизненный цикл, игровой режим и сервисы

`NApplication::Application` владеет окном и ведёт кадровый цикл. Наследуйте класс для получения
кадровых и оконных callbacks. Для самостоятельного окна используйте [Window](window.md), а для
собственного пула с графом CPU-зависимостей — [TaskSystem](task_system.md).
[`<GraphicsEngine/application/application.h>`](../../application/application.h) входит в установленный SDK.

## Короткий пример

```cpp
#include <GraphicsEngine/application/application.h>
#include <GraphicsEngine/window/window.h>

class Preview final: public NApplication::Application {
public:
    using Application::Application;

protected:
    void OnUpdate() override {
        RunOnMainThread([this] {
            GetWindow().SetTitle("GraphicsEngine");
        });
        RequestShutdown();
    }
};

int main() {
    const NApplication::ApplicationConfig config{
        .Window = NWindow::WindowConfig{NWindow::EWindowType::GLFW},
    };
    Preview preview{config};
    preview.Run();
}
```

[GraphicsEngineSampleApplication](../../samples/sample_2_application/main.cpp) показывает полный цикл
без вывода кадра, включая `OnPostUpdate()` и `OnClose()`. Передачу короткого действия из worker
и согласованность снимка проверяет `WorkerUpdateMainHandoffAndInputSnapshotMatrix` в
[тестах Application](../../application/test/application.cpp).

## Конфигурация

- `Window` задаёт конфигурацию принадлежащего приложению окна.
- `MaxActiveFrames` и `WorkerCount` ограничивают глубину кадров и задают размер пула.
  См. [настройки кадров и GetFrameDiagnostics()](engine.md).
- `Game = std::nullopt` или `GameConfig{.RenderingMode = ERenderingMode::DISABLED}` выбирает
  цикл CPU без вывода при пустом `Presentation` либо вывод очищенного кадра при заданном `Presentation`.
- `GameConfig{}` выбирает `STANDARD_3D` и подключает обновление активной сцены. Этот режим и
  `Presentation` требуют сборки с Vulkan и GLFW. В `STANDARD_3D` пустой `Presentation` означает
  настройки вывода по умолчанию. Application применяет собственное значение `MaxActiveFrames`.
  Текущий встроенный вывод Game mode показывает очищенный кадр.

## Жизненный цикл и потоки

Создавайте приложение, вызывайте `Run()` и уничтожайте объект в одном основном потоке. `Run()`
блокирует его до закрытия окна или ошибки. Повторный вход во время активного `Run()` и запуск с другого
потока дают `INVALID_STATE`. Объект приложения, поля наследника и внешние производители callbacks
должны оставаться живыми до завершения работы, которая к ним обращается.

| API наследника | Поток и назначение |
| --- | --- |
| `OnUpdate()` | Worker. Пользовательское обновление допущенного кадра перед обновлением Engine. |
| `OnPostUpdate()` | Worker. Вызывается после завершения Update движка, перед структурным commit и Extract. Используйте эту фазу для разрешённых изменений World. Завершите изменения до возврата из обработчика. |
| `GetInputSnapshot()` | В `OnUpdate()` и `OnPostUpdate()` возвращает ссылку на неизменный для этого кадра `InputSnapshot` с `WindowSize`, `FramebufferSize` и `Sequence`. Для более долгого хранения копируйте значение внутри обработчика. |
| `OnResize(size)`, `OnFramebufferResize(size)`, `OnClose()` | Основной поток. Получают события окна и могут выполняться одновременно с работой кадра. Пользовательские данные передавайте через собственный снимок или синхронизацию. |
| `GetWindow()` | Возвращает заимствованную ссылку. Вызов, чтение и изменение окна выполняйте в потоке владельца. |
| `RunOnMainThread(function)` | Синхронно выполняет короткую перемещаемую функцию с результатом `void` во время `Run()`. В основном потоке, включая вложенные вызовы, действие выполняется сразу. Из worker вызов ждёт выполнения или пропуска команды. |

До первого запуска `RunOnMainThread()` даёт `INVALID_STATE`. Во время остановки и после неё
не начатая команда может быть пропущена без исключения и без повторного исполнения при следующем запуске.
Исключение из действия получает вызывающий код. Удерживайте захваченные объекты до возврата и освободите
блокировки, нужные действию. Основной поток должен оставаться доступным для обработки команды. Передача
действия в основной поток сама по себе не даёт права менять World параллельно с кадровыми фазами.

## Независимые вычисления

В работающем приложении `RunAsync(function)` ставит вычисление в общий пул и сразу возвращает
перемещаемый `NCommon::Job<T>`. Функция может принимать `std::stop_token` или вызываться без
аргументов. Результат — `void` или перемещаемое значение. `Spawn(UserTask<T>&&)` потребляет
ленивую корутину и возвращает такой же `Job<T>`. Эти операции доступны наследнику и требуют
активного runtime. Они не резервируют слот кадра и не дают неявного доступа к окну или World.
Не блокируйте worker ожиданием другой работы этого пула.

```cpp
#include <expected>
#include <optional>
#include <utility>

#include <GraphicsEngine/application/application.h>
#include <GraphicsEngine/lib/common/error/exception.h>

class ComputePreview final: public NApplication::Application {
public:
    using Application::Application;

    [[nodiscard]] int GetValue() const {
        return m_value;
    }

protected:
    void OnUpdate() override {
        if (!m_hasStarted) {
            m_result = Spawn(AddOne(RunAsync([] {
                return 41;
            })));
            m_hasStarted = true;
        }
        if (m_result.IsReady()) {
            const std::optional<std::expected<int, NCommon::ErrorInfo>> result = m_result.TryTake();
            if (!*result) {
                GRAPHICS_ENGINE_THROW(result->error().Code, "{}", result->error().Message);
            }
            m_value = result->value();
            RequestShutdown();
        }
    }

private:
    static NCommon::UserTask<int> AddOne(NCommon::Job<int> input) {
        const int value = co_await std::move(input);
        co_return value + 1;
    }

private:
    NCommon::Job<int> m_result;
    bool m_hasStarted = false;
    int m_value = 0;
};
```

Здесь приложение рассчитано на один `Run()`. Ошибка Job явно передаётся из обработчика в кадровый цикл.
В обычном случае обработайте `ErrorInfo` там, где потребляете результат. См.
[проверки пользовательских задач](../../engine/test/user_jobs.cpp) и
[ожидания Job в корутинах](../../engine/test/job_await.cpp).

- `IsReady()` проверяет готовность без ожидания. `TryTake()` возвращает `std::nullopt` до
  завершения, затем один `std::expected<T, ErrorInfo>`. После потребления повторный `TryTake()`
  даёт `INVALID_STATE`, даже если перемещение результата бросило исключение. Одним дескриптором
  управляет один потребитель. Результат можно прочитать после остановки приложения.
- `co_await std::move(job)` внутри `UserTask` потребляет дескриптор, освобождает worker на время
  ожидания и возвращает значение или выбрасывает исключение с исходной ошибкой. Возобновление
  может произойти на другом worker. В корутине `co_await NCommon::UserTaskStopToken{}` даёт токен
  остановки без приостановки. Эти формы ожидания поддерживаются `UserTask`.
- Ошибка допуска или создания работы выбрасывается синхронно. Пустой или перемещённый
  `UserTask` даёт `INVALID_STATE`. Переданный валидный объект потребляется даже при отказе допуска.
  Ошибка уже принятой работы доступна через `Job`. Она сама по себе не останавливает кадры.
- `Job::RequestCancel()` асинхронно отменяет ещё не начатую работу или запрашивает кооперативную
  остановку выполняющейся. Приостановленная корутина может быть отменена без возобновления.
  Отмена ожидающей корутины не отменяет Job, который она ждала. Принятый до публикации запрос
  меняет успешный результат на `CANCELLED`, а уже возникшая ошибка сохраняется.
  Для пустого, перемещённого или потреблённого Job запрос даёт `INVALID_STATE`.
- Уничтожение `Job` не отменяет работу. Захватывайте данные по значению или удерживайте их
  владельцев до завершения работы. Предпочитайте параметры корутины по значению. Длительная
  работа и обработчики `stop_callback` могут задержать остановку, поэтому завершайте их своевременно.

## Доступ к Scene и сервисам

`GetServices()` возвращает ServiceManager приложения. SceneManager, ResourceManager и ViewRegistry уже существуют.
`Register<T, Dependencies...>(args...)` добавляет принадлежащий приложению сервис в основном потоке до первого
`Run()`. Повторная регистрация даёт `ALREADY_EXISTS`. Необязательные hooks — `void Start(const ServiceContext&)`
и `void Stop()`. Зависимости запускаются раньше и останавливаются позже. Для получения сервиса используйте
`Get<T>()` (отсутствующий сервис даёт `NOT_FOUND`), `TryGet<T>()` или проверяемую ссылку `Observe<T>()`.
Полученные ссылки не продлевают время жизни приложения. См. [ServiceManager](../../application/service_manager.h).

`GetScenes()` и `GetResources()` возвращают соответствующие менеджеры приложения. Создавайте и активируйте
[Scene](scene.md) явно. `GetMainWindowView()` возвращает дескриптор логического представления главного окна.
`BindCamera(view, scene, entityReference)` сохраняет привязку на потоке владельца вне `Run()`. Чужие или
устаревшие идентификаторы дают `NOT_FOUND`. Встроенный вывод Game mode пока использует путь очистки кадра. См. [пример переключения сцен](../../samples/sample_8_scene_switching/main.cpp)
и существующий сценарий [создания сущности](../how_to/create_entity.md).

```cpp
#include <GraphicsEngine/application/application.h>
#include <GraphicsEngine/ecs/entity.h>
#include <GraphicsEngine/ecs/world.h>
#include <GraphicsEngine/renderer/render_components.h>
#include <GraphicsEngine/scene/scene_manager.h>

struct Settings {};

class Game final: public NApplication::Application {
public:
    Game()
        : Application({
            .Window = NWindow::WindowConfig{NWindow::EWindowType::GLFW},
            .MaxActiveFrames = 2,
            .WorkerCount = 2,
            .Game = NApplication::GameConfig{},
        }) {
        GetServices().Register<Settings, NScene::SceneManager>();
        const NScene::SceneHandle scene = GetScenes().CreateScene("main");
        NEcs::World& world = GetScenes().Acquire(scene)->GetWorld();
        const NEcs::Entity camera = world.CreateEntity();
        world.AddComponent<NRenderer::TransformComponent>(camera);
        world.AddComponent<NRenderer::CameraComponent>(camera);
        GetScenes().Activate(scene);
        BindCamera(GetMainWindowView(), scene, world.GetEntityReference(camera));
    }
};
```

## Ошибки и завершение

`RequestShutdown()` запрашивает закрытие окна. Из рабочего потока запрос идёт через `RunOnMainThread()`.
`IsShutdownRequested()` возвращает признак запроса, который можно читать из worker. `OnClose()` доставляется
при закрытии окна на основном потоке. Освобождение приложения выполняет владелец после выхода из `Run()`.

При выходе `Run()` закрывает допуск команд основного потока, отменяет ожидающие Job, сигнализирует
выполняющимся и дожидается завершения работы runtime перед остановкой сервисов. Ошибка кадрового или
оконного обработчика либо runtime выходит из `Run()` исключением после остановки. Для ошибки
`OnPostUpdate()` commit и Extract этого кадра пропускаются. Неверный режим и нулевая глубина кадров
дают `INVALID_ARGUMENT`, а недоступный backend — `UNSUPPORTED`.

При неудачном старте уже запущенные сервисы откатываются. Сервис, бросающий из собственного `Start()`,
откатывает свою частичную работу сам. После чистого rollback возможен повторный запуск. После штатного
Game Run следующий `Run()` сохраняет сервисы и окно, сбрасывает запрос закрытия и снова допускает кадры.
Backend без поддержки сброса закрытия даёт `UNSUPPORTED`. В обычном режиме закрытое окно остаётся закрытым
при повторном `Run()`. Неудачный teardown запрещает небезопасный повторный запуск.

[Внутренний контракт Application](../../application/README.md).
