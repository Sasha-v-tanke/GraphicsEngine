# Как создать асинхронную пользовательскую систему

Рассмотрим вычисление статистики CPU-ресурса в работающем Application. Фоновая работа читает
неизменяемые данные, а кадровый обработчик принимает результат. Она не владеет World и не
резервирует слот кадра. Для примера используется OBJ из sample_7_model.

## Выбор способа выполнения

| Способ | Когда использовать |
| --- | --- |
| ECS system scheduling | Работа с компонентами в разрешённой фазе и с объявленным доступом к данным. Не переносите внутренний SystemRun в пользовательский SDK. |
| Application::RunAsync | Независимое CPU-вычисление с одним типизированным результатом. |
| Application::Spawn и UserTask | Композиция Job через неблокирующее co_await. Использует тот же пул, что и RunAsync. |
| Отдельный TaskSystem | Собственный граф CPU-зависимостей или динамическая группа; создаёт отдельные workers и требует собственного lifecycle. |

См. [Application](../about/application.md), [TaskSystem](../about/task_system.md),
[Resources](../about/resources.md) и [контракт ECS](../../ecs/README.md).

## Полный пример

Загрузите mesh синхронно до Run, на потоке владельца. Получите две leases одной готовой версии
при отсутствии конкурирующей загрузки. Два независимых Job вычисляют число индексов и число
треугольников, затем UserTask объединяет результаты. OnPostUpdate потребляет итог один раз.
Для простоты результат сохраняется в пользовательском состоянии, а не в компонентах World.
Пример рассчитан на один Run и не переключает сцены.

```cpp
#include <cstddef>
#include <exception>
#include <expected>
#include <filesystem>
#include <iostream>
#include <optional>
#include <utility>

#include <GraphicsEngine/application/application.h>
#include <GraphicsEngine/lib/common/error/exception.h>
#include <GraphicsEngine/lib/thread/job.h>
#include <GraphicsEngine/resources/mesh_data.h>
#include <GraphicsEngine/resources/mesh_loader.h>
#include <GraphicsEngine/resources/resource_handle.h>
#include <GraphicsEngine/resources/resource_identity.h>
#include <GraphicsEngine/resources/resource_lease.h>
#include <GraphicsEngine/resources/resource_manager.h>

namespace {

struct MeshStats {
    std::size_t IndexCount;
    std::size_t TriangleCount;
};

class StatsApplication final: public NApplication::Application {
public:
    explicit StatsApplication(const NApplication::ApplicationConfig& config)
        : Application(config) {
        const std::filesystem::path path{"samples/sample_7_model/assets/cube.obj"};
        m_mesh = NResources::LoadMesh(
                GetResources(), NResources::ResourceIdentity::FromPath("mesh", path), path);
    }

    [[nodiscard]] bool HasResult() const {
        return m_stats.has_value();
    }

protected:
    void OnUpdate() override {
        if (m_hasStarted) {
            return;
        }
        m_hasStarted = true;
        auto indices = GetResources().TryAcquire(m_mesh);
        auto triangles = GetResources().TryAcquire(m_mesh);
        if (!indices || !triangles) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Mesh is not ready");
        }
        NCommon::Job<std::size_t> indexCount = RunAsync([lease = std::move(*indices)] {
            return lease->GetIndices().size();
        });
        NCommon::Job<std::size_t> triangleCount = RunAsync([lease = std::move(*triangles)] {
            return lease->GetIndices().size() / 3;
        });
        m_result = Spawn(Combine(std::move(indexCount), std::move(triangleCount)));
    }

    void OnPostUpdate() override {
        if (!m_result.IsReady()) {
            return;
        }
        const std::optional<std::expected<MeshStats, NCommon::ErrorInfo>> result = m_result.TryTake();
        if (!*result) {
            GRAPHICS_ENGINE_THROW(result->error().Code, "{}", result->error().Message);
        }
        if (!IsShutdownRequested()) {
            m_stats = result->value();
        }
        RequestShutdown();
    }

private:
    static NCommon::UserTask<MeshStats> Combine(NCommon::Job<std::size_t> indices,
                                               NCommon::Job<std::size_t> triangles) {
        const std::size_t indexCount = co_await std::move(indices);
        const std::size_t triangleCount = co_await std::move(triangles);
        co_return MeshStats{.IndexCount = indexCount, .TriangleCount = triangleCount};
    }

private:
    NResources::ResourceHandle<NResources::MeshData> m_mesh;
    NCommon::Job<MeshStats> m_result;
    std::optional<MeshStats> m_stats;
    bool m_hasStarted = false;
};

} // namespace

int main() {
    try {
        const NApplication::ApplicationConfig config{
            .Window = NWindow::WindowConfig{NWindow::EWindowType::GLFW},
            .MaxActiveFrames = 1,
            .WorkerCount = 1,
        };
        StatsApplication application{config};
        application.Run();
        return application.HasResult() ? 0 : 1;
    } catch (const std::exception& exception) {
        std::cerr << exception.what() << '\n';
        return 1;
    }
}
```

Для проверки используйте конфигурацию сборки и зависимости
[GraphicsEngineSampleApplication](../../samples/sample_2_application/main.cpp), временно заменив
его main.cpp этим примером в отдельной рабочей копии. Запускайте из корня репозитория с доступным
GLFW. Ожидается завершение с кодом 0 после получения статистики; преждевременное закрытие без
результата даёт 1. Компиляция и линковка листинга проверены через установленный GraphicsEngine SDK и внешний C++23 consumer. Запуск примера на macOS с GLFW проверен: приложение получило результат и завершилось с кодом 0.

## Scheduling и fan-in

Оба RunAsync вызываются до Spawn. Combine последовательно ожидает два уже допущенных Job:
это fan-in успешных результатов, а не последовательный запуск вычислений. Если первый Job
завершился ошибкой, второй может продолжить работу. Уничтожение его дескриптора не отменяет работу.
Каждый co_await потребляет свой Job, освобождая worker на время ожидания. При WorkerCount = 1
нельзя ждать future, semaphore или другой Job блокирующим вызовом в worker. Не удерживайте
блокировки через co_await. Продолжение может выполняться на другом worker.

В отдельном TaskSystem используйте Submit с диапазоном TaskHandle предшественников для
фиксированного fan-in. Для динамического пакета используйте CreateTaskGroup, SubmitToGroup,
SubmitAfterGroup и SealGroup; при ошибке подготовки закрывайте группу через CancelGroup.
Продолжение группы выполняется только при её успешном завершении. Wait и WaitGroup вызывайте
вне workers; отменённое продолжение не доказывает завершение всех предшественников.
Подробные сигнатуры и примеры приведены в [TaskSystem](../about/task_system.md).

## Ресурсы, сцена и публикация

ResourceHandle обозначает логический ресурс, но не удерживает данные. TryAcquire не ждёт
загрузку; lease удерживает конкретную неизменяемую версию до завершения чтения. В примере
lease перемещается в захват каждого Job. При конкурентной замене версии приобретите согласованный
снимок либо проверьте версии перед запуском. Для CPU_READY используйте GetCpuResource и удерживайте
возвращённый shared_ptr. Не выполняйте синхронное чтение файла или ожидание GPU completion
на compute worker; используйте AsyncResourceLoader и наблюдайте готовность в следующих кадрах.

Для интеграции с World заранее получите SceneHandle и владеющую ссылку на сцену на потоке
владельца. Передайте фоновому вычислению только снимок входных данных, логические идентификаторы
и необходимые leases. Удержание Scene не даёт разрешения на конкурентное изменение World.
В OnPostUpdate разрешён доступ к текущему World до structural commit и Extract. Перед применением
результата проверьте, что целевая сцена, поколение сущности и версия пользовательского запроса
по-прежнему актуальны; устаревший результат отбросьте. Структурные изменения ставьте в разрешённую
очередь согласно контракту ECS. Не сохраняйте ссылки на компоненты между фазами и не передавайте
их в detached Job. RunOnMainThread обеспечивает affinity окна, но не эксклюзивность World.

## Ошибки, отмена и остановка

Ошибка допуска RunAsync или Spawn выбрасывается синхронно. Ошибка принятой работы возвращается
через expected в TryTake; co_await передаёт ошибку исключением в UserTask. В примере ошибка
явно передаётся в кадровый цикл, который останавливает runtime. В восстанавливаемом сценарии
обработайте ErrorInfo и сохраните прежнее состояние World.

При unload инвалидируйте поколение пользовательского запроса на согласованной границе и
запросите RequestCancel у ещё принадлежащих вам непотреблённых Job. Не вызывайте его на пустом,
перемещённом или потреблённом дескрипторе. Отмена Combine не отменяет автоматически его источники.
Если нужна отмена всего графа при unload, удерживайте отдельный общий stop_source в пользовательском
состоянии и передавайте его token по значению в каждое вычисление; проверяйте его и runtime
stop_token в длительных циклах. Не считайте запрос отмены подтверждением завершения. В данном
коротком примере источники выполняют только ограниченное чтение размера и не требуют длительного
цикла; закрытие приложения отменяет и дожидается принятых работ.

OnClose выполняется на основном потоке и может пересекаться с кадровым обработчиком: не
потребляйте и не перемещайте там тот же Job. При остановке прекратите новые запросы,
инвалидируйте публикацию и дождитесь drain runtime через возврат Run на потоке владельца.
Только затем уничтожайте внешние зависимости. Фоновые функции примера не захватывают this,
World или заимствованные ссылки; даже при частичном отказе допуска leases живут до завершения
принятых работ.

## Проверки контрактов

Существующие [UserJobs](../../engine/test/user_jobs.cpp) проверяют неблокирующее получение
результата на одном worker, ошибки, отмену и остановку. [JobAwait](../../engine/test/job_await.cpp)
проверяет освобождение единственного worker при приостановке, распространение ошибок и отмену
корутин. Эти тесты проверяют механизмы, но не заменяют сборку и запуск приведённого листинга.
