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
аргументов. `Spawn(UserTask<T>&&)` потребляет ленивую корутину и возвращает такой же `Job<T>`.
Для обеих операций `T` — `void` или нессылочный тип, конструируемый перемещением, с деструктором
`noexcept`. Эти операции доступны наследнику и требуют активного runtime. Они не резервируют
слот кадра и не дают неявного доступа к окну или World.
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
Регистрация, запуск, остановка, диагностика жизненного цикла и уничтожение менеджера принадлежат потоку,
который его создал. После завершения конфигурации `Get<T>()`, `TryGet<T>()` и `Observe<T>()` допускают
конкурентные обращения при условии, что они не пересекаются с изменением жизненного цикла менеджера или
его уничтожением. Полученные ссылки не продлевают время жизни приложения. Деструкторы сервисов не должны
выбрасывать исключения. См. [ServiceManager](../../application/service_manager.h).

Получение сервиса из реестра не меняет поток, в котором разрешено вызывать его методы.

| Сервис | Правила доступа |
| --- | --- |
| [SceneManager](scene.md), также через `GetScenes()` | Все операции с реестром сцен выполняются в потоке владельца. Это касается и чтения через `Acquire()`, `AcquireActive()`, `IsRegistered()` и `GetActiveHandle()`. Передавайте в рабочую задачу заранее полученный `shared_ptr<Scene>`, если ей нужна сцена. Он удерживает объект, а доступ к его `World` по-прежнему определяется фазой и правилами доступа к данным. |
| [ResourceManager](resources.md), также через `GetResources()` | Операции с состоянием и версиями ресурсов, например `Request()`, `Observe()` и `TryAcquire()`, синхронизируются самим менеджером и доступны из рабочих потоков. Удерживайте lease на всё время чтения версии. Для загрузчика и его операций с backend действуют собственные ограничения потока. |
| [ViewRegistry](../../application/view_registry.h) | Методы реестра, включая запрос главного представления, выполняются в потоке владельца. Для самостоятельного вызова `Publish()` дождитесь завершения Extract активной сцены и исключите параллельные изменения World до возврата. |
| Пользовательские сервисы | Потокобезопасность и допустимые потоки определяет сам сервис. Его `Stop()` должен дождаться завершения собственных работ перед освобождением зависимостей. |

Готовьте World и явно активируйте Scene на потоке владельца до `Run()` или между запусками,
после завершения всех работ, использующих этот World. Через `GetMainWindowView()` получите
дескриптор главного представления. `BindCamera(view, scene, entityReference)` сохраняет привязку
на потоке владельца вне `Run()`. Чужие или устаревшие идентификаторы дают `NOT_FOUND`.
Пример подготовки данных есть в сценарии [создания сущности](../how_to/create_entity.md).

Во время `Run()` меняйте данные текущего World в разрешённых ECS-фазах или в эксклюзивной
фазе `OnPostUpdate()`. В ней можно поставить отложенные структурные изменения, которые runtime
применит перед Extract. Завершайте работу с World до возврата из обработчика. Для обращения
к текущей сцене из `OnPostUpdate()` используйте заранее полученную ссылку с удержанием владельца.
Вызовы из оконных callbacks и `RunOnMainThread()` сами по себе не гарантируют, что Update и Extract
уже завершились.

Встроенный Application пока не предоставляет публичной точки для переключения активной сцены или
публикации выбранной камеры во время `Run()`. Сохранённая через `BindCamera()` привязка пока не
участвует во встроенном выводе Game mode, который использует очистку кадра.
[`GraphicsEngineSampleSceneSwitching`](../../samples/sample_8_scene_switching/scenario.h) — внутренняя
демонстрация из дерева исходников. Она использует `SceneRuntime` и `EngineFactory`, чьи заголовки
не экспортируются в установленный SDK. В демонстрации публикация выполняется в потоке владельца
после завершения доступа Update и Extract к предыдущему World и до допуска работы с новым World.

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

- **Восстановимая ошибка запуска.** Если `Start()` сервиса или запускаемый вывод выбрасывает исключение,
  уже запущенные сервисы останавливаются. Сервис, бросивший из своего `Start()`, сам откатывает свою
  частичную работу. После успешного отката можно устранить причину и повторить `Run()`.
  См. [тесты отката и повторного запуска](../../application/test/game_application.cpp).
- **Фатальная ошибка вывода кадра.** Ошибка отправки, вывода или завершения работы GPU, которую
  среда вывода сохранила во время работы или остановки, запрещает возобновление на том же экземпляре.
  При следующем `Run()` запуск вывода повторно выбрасывает сохранённое исключение.
  См. [обработку ошибок вывода](../../application/runtime/presentation_runtime.cpp).
- **Ошибка остановки сервисов.** Менеджер продолжает останавливать остальные запущенные сервисы.
  Ошибка `Stop()` при обычном завершении или откате запуска переводит менеджер в `FAILED` и блокирует
  повторный запуск. В потоке владельца детали доступны через `GetServices().GetStopFailures()`.
  Если `Run()` уже обрабатывает исходное исключение, оно сохраняет приоритет над ошибкой остановки.
  См. [тесты остановки сервисов](../../application/test/service_manager.cpp).

После штатного Game Run следующий `Run()` сохраняет сервисы и окно, сбрасывает запрос закрытия
и снова допускает кадры. Backend без поддержки сброса закрытия даёт `UNSUPPORTED`. В обычном режиме
закрытое окно остаётся закрытым при повторном `Run()`.

[Внутренний контракт Application](../../application/README.md).

## Связанные сценарии

- [Установить GraphicsEngine и запустить первое приложение](../how_to/first_application.md).
- [Открыть окно, обработать события и завершить приложение](../how_to/window_and_lifecycle.md).
- [Создать асинхронную пользовательскую систему](../how_to/custom_async_system.md).
- [Загрузить ресурс и отобразить 3D-модель](../how_to/load_and_render_model.md).
