# Resources — загрузка и удержание версий ресурсов

`NResources::ResourceManager` выдаёт типизированные дескрипторы, публикует готовые данные и хранит диагностическое состояние. Синхронные загрузчики подходят для подготовки вне кадровых потоков. `AsyncResourceLoader` подходит для загрузки во время работы приложения. В приложении можно использовать общий менеджер из `Application::GetResources()`. См. [сервисы приложения](application.md#доступ-к-scene-и-сервисам).

## Быстрый старт

Запустите пример из корня репозитория. Он загружает OBJ из примера модели и проверяет, что приобретённая версия доступна после логической выгрузки.

```cpp
#include <cassert>
#include <filesystem>
#include <iostream>
#include <optional>

#include <GraphicsEngine/resources/mesh_data.h>
#include <GraphicsEngine/resources/mesh_loader.h>
#include <GraphicsEngine/resources/resource_handle.h>
#include <GraphicsEngine/resources/resource_identity.h>
#include <GraphicsEngine/resources/resource_lease.h>
#include <GraphicsEngine/resources/resource_manager.h>

int main() {
    NResources::ResourceManager resources;
    const std::filesystem::path path{"samples/sample_7_model/assets/cube.obj"};
    const NResources::ResourceIdentity identity = NResources::ResourceIdentity::FromPath("mesh", path);
    const NResources::ResourceHandle<NResources::MeshData> handle = NResources::LoadMesh(resources, identity, path);
    std::optional<NResources::ResourceLease<NResources::MeshData>> lease = resources.TryAcquire(handle);
    if (!lease) {
        if (const auto failure = resources.GetFailure(handle)) {
            std::cerr << failure->Message << '\n';
        }
        return 1;
    }

    resources.RequestUnload(handle);
    resources.CompleteUnload(handle);
    assert(!resources.TryAcquire(handle));
    assert(!(*lease)->GetIndices().empty());
    lease.reset();
    resources.Forget(handle);
}
```

## Дескриптор, версия и наблюдение

| Вызов | Параметры и результат | Ошибки и ограничения |
| --- | --- | --- |
| `ResourceIdentity(resourceClass, key)`, `FromPath(resourceClass, path)` | Создают ключ из класса и строки. `FromPath` берёт лексически нормализованный путь. `GetResourceClass()` и `GetKey()` дают заимствованные строки, `IsValid()` проверяет их непустоту. | Лексическое преобразование не разрешает symlink и не приводит путь к абсолютному. Включайте в ключ значимые параметры импорта, например стадию шейдера. |
| `Request<T>(identity)` | Регистрирует identity с начальным состоянием `UNLOADED` или возвращает существующий `ResourceHandle<T>`. Операция описывает идентичность, запуск загрузки выполняется отдельным вызовом. | Пустой класс/ключ или запрос существующей identity с другим `T` дают `INVALID_ARGUMENT`. |
| `GetIdentity(handle)`, `GetState(handle)`, `GetFailure(handle)` | Возвращают копии identity, состояния и необязательной `NCommon::ErrorInfo` с `Code` и `Message`. | Последовательные вызовы могут увидеть разные моменты времени. |
| `TryAcquire(handle)` | Возвращает `std::optional<ResourceLease<T>>` с точной версией только в `READY`. Пустой дескриптор и неготовый ресурс дают `std::nullopt`. | Чужой дескриптор даёт `INVALID_ARGUMENT`, устаревший — `INVALID_STATE`. Вызов не ждёт загрузку. |
| `Observe(handle)` | За один вызов получает `ResourceObservation<T>` с копиями статуса и, если доступна, lease той же версии. Для некорректной ссылки сообщает `EMPTY`, `FOREIGN`, `STALE` или `TYPE_MISMATCH` без identity и состояния. | Копирование строк может потребовать памяти. Снимок статуса и удерживаемая версия остаются прежними после retry или выгрузки. |
| `GetCpuResource(handle)` | Даёт `std::shared_ptr<const T>` в `CPU_READY`, `UPLOADING` и `READY`. В остальных состояниях возвращает пустой указатель. | Используйте для доступа к CPU-данным. Доступность CPU payload и готовность версии к использованию backend проверяются отдельно. |

`ResourceHandle<T>` копируется, сравнивается и не удерживает данные. `IsValid()` показывает, заполнен ли дескриптор. `GetSlotIndex()` и `GetGeneration()` подходят для диагностики. Для обычных операций менеджера пустой или чужой дескриптор даёт `NCommon::Exception` с `INVALID_ARGUMENT`, устаревший — с `INVALID_STATE`.

`ResourceLease<T>` перемещается и удерживает неизменяемые данные. `IsValid()` проверяет наличие удержания, `GetResource()` возвращает дескриптор, `GetVersion()` — номер публикации для этой регистрации. На действительной lease `Get()`, `operator->` и `operator*` дают заимствованный доступ к `const T`. `GetGpuRepresentation()` возвращает ссылку на необязательный разделяемый backend token. `GetUseRecord()` возвращает удерживающую запись для передачи потребителю, которому нужно сохранить точную версию. Lease может пережить менеджер. Службы backend должны оставаться доступными до освобождения использующих их представлений. См. [удержание ресурсов при отправке](submission_lifetime.md).

## Состояния и освобождение

| Состояние | Что наблюдает вызывающий код |
| --- | --- |
| `UNLOADED` | Identity зарегистрирована. Можно начать загрузку или удалить регистрацию. |
| `QUEUED`, `LOADING` | Асинхронный запрос принят или загрузка выполняется. Синхронная загрузка начинает с `LOADING`. |
| `CPU_READY` | CPU-данные опубликованы для отдельного доступа. Полная версия ещё недоступна через `TryAcquire`. |
| `UPLOADING` | Публикация ожидает завершения upload. |
| `READY` | Можно приобрести текущую версию. CPU-only версия тоже достигает `READY`. |
| `FAILED` | Ошибка доступна через `Observe` или `GetFailure`. Повторный вызов загрузчика может начать новую попытку с тем же дескриптором. |
| `UNLOADING` | Новое приобретение недоступно. Для повторной загрузки завершите выгрузку. |

1. `RequestUnload(handle)` принимает `READY`, `FAILED` и состояния незавершённой загрузки, переводит запись в `UNLOADING` и запрашивает отмену текущей работы.
2. `CompleteUnload(handle)` принимает только `UNLOADING` и переводит ресурс в `UNLOADED`. Оба вызова дают `INVALID_STATE` при неподходящем состоянии. Они сохраняют дескриптор и не ждут I/O, декодер или GPU.
3. Освободите ранее полученные leases, CPU-указатели, записи использования и копии backend token, когда потребители закончат работу. Логическая выгрузка убирает владение менеджера. Фактическое освобождение зависит от последнего владельца.
4. `Forget(handle)` принимает только `UNLOADED` и удаляет identity. В остальных состояниях даёт `INVALID_STATE`. Следующий `Request` для того же ключа выдаст новый дескриптор. Старые указатели и leases продолжают удерживать свои версии.

При retry сохраняйте исходные identity, тип и параметры импорта. `READY` и текущая работа объединяют повторные запросы. Чтобы заменить готовые данные для того же ключа, сначала выполните пару операций выгрузки. `Cancel(handle)` у асинхронного загрузчика переводит незавершённую попытку в `UNLOADED` с кооперативной отменой. Для уже готового ресурса используйте выгрузку.

## Загрузка файлов и декодирование

| Загрузчик | Параметры и результат | Ограничения |
| --- | --- | --- |
| `LoadImage(resources, identity, path)` | Возвращает `ResourceHandle<ImageData>`. Данные содержат ширину, высоту и пиксели `RGBA8`. | Файл должен декодироваться поддерживаемым форматом изображения и укладываться в ограничения размера. |
| `LoadMesh(resources, identity, path)` | Возвращает `ResourceHandle<MeshData>` с вершинами, индексами треугольников и маской атрибутов на вершину. | Поддерживается OBJ. Координаты, winding и UV сохраняются. Наличие нормалей и UV проверяйте по `NORMAL_PRESENT` и `TEXCOORD_PRESENT`. |
| `LoadShaderArtifact(resources, identity, path, stage)` | Возвращает `ResourceHandle<ShaderArtifact>` с указанной стадией и словами SPIR-V. | Передавайте готовый бинарный артефакт. Стадия — `VERTEX`, `FRAGMENT` или `COMPUTE`. Проверка заголовка не заменяет валидацию шейдера на стороне backend. |

Эти функции работают синхронно и при допуске читают файл в вызывающем потоке. Вызывайте их вне кадровых workers. В отсутствие конкурирующей загрузки успешный импорт публикует `READY`. Ошибки чтения или формата обычно дают `FAILED` с диагностикой. Ошибки регистрации и некоторые исключения публикации, например превышение заданного бюджета, могут выйти из вызова. Возвращённый handle сам по себе не гарантирует готовность.

Если байты уже прочитаны, `DecodeImage(bytes)`, `DecodeMesh(bytes)` и `DecodeShaderArtifact(bytes, stage)` принимают `std::span<const std::byte>` и возвращают владеющий `std::shared_ptr` к соответствующим CPU-данным. Держите байты живыми до возврата. Некорректные данные дают `std::invalid_argument`, выделение памяти тоже может завершиться исключением. `IsValidSpirVArtifact(words)` проверяет основные поля заголовка массива 32-битных слов и возвращает `bool`.

```cpp
#include <cassert>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <span>

#include <GraphicsEngine/resources/image_data.h>
#include <GraphicsEngine/resources/image_loader.h>
#include <GraphicsEngine/resources/mesh_data.h>
#include <GraphicsEngine/resources/mesh_loader.h>
#include <GraphicsEngine/resources/resource_handle.h>
#include <GraphicsEngine/resources/resource_identity.h>
#include <GraphicsEngine/resources/resource_manager.h>
#include <GraphicsEngine/resources/resource_state.h>
#include <GraphicsEngine/resources/shader_artifact.h>
#include <GraphicsEngine/resources/shader_artifact_loader.h>

void ImportImageAndShader(NResources::ResourceManager& resources,
                          const std::filesystem::path& imagePath,
                          const std::filesystem::path& vertexSpirv) {
    const NResources::ResourceHandle<NResources::ImageData> image =
            NResources::LoadImage(resources, NResources::ResourceIdentity::FromPath("image", imagePath), imagePath);
    const NResources::ResourceHandle<NResources::ShaderArtifact> shader =
            NResources::LoadShaderArtifact(resources,
                                           NResources::ResourceIdentity::FromPath("shader.vertex", vertexSpirv),
                                           vertexSpirv,
                                           NResources::EShaderStage::VERTEX);
    assert(resources.GetState(image) == NResources::EResourceState::READY);
    assert(resources.GetState(shader) == NResources::EResourceState::READY);
}

void DecodeAssets(std::span<const std::byte> imageBytes,
                  std::span<const std::byte> objBytes,
                  std::span<const std::byte> spirvBytes) {
    const std::shared_ptr<NResources::ImageData> image = NResources::DecodeImage(imageBytes);
    const std::shared_ptr<NResources::MeshData> mesh = NResources::DecodeMesh(objBytes);
    const std::shared_ptr<NResources::ShaderArtifact> shader =
            NResources::DecodeShaderArtifact(spirvBytes, NResources::EShaderStage::VERTEX);
    assert(image->GetWidth() > 0 && !mesh->GetVertices().empty());
    assert(NResources::IsValidSpirVArtifact(shader->GetWords()));
}
```

## Асинхронная загрузка

Создайте `AsyncResourceLoader(resources, tasks, config = {}, reader = {})` в управляющем потоке после `ResourceManager` и `TaskSystem`. Менеджер и исполнитель должны пережить загрузчик. Можно передать `ResourceIoConfig` и собственное чтение с тем же контрактом, что у `ResourceIo`.

- `LoadImage(identity, path, upload = {})`, `LoadMesh(identity, path, upload = {})`, `LoadShaderArtifact(identity, path, stage, upload = {})` используют встроенные декодеры. Возвращают те же типы дескрипторов, что синхронные функции.
- `Load<T>(identity, path, decode, upload = {}, decodeReservationBytes = 0)` принимает декодер `(bytes, stop_token) -> shared_ptr<const T>` и опциональный резерв CPU-памяти в байтах. Декодер выполняется в `TaskSystem`, читает переданный диапазон только во время вызова и проверяет отмену в безопасных точках. Возврат пустого payload или исключение в декодере дают `FAILED`, если попытка ещё актуальна.
- Допуск `Load` не ждёт файлового чтения или готовности. Параллельные запросы одного ключа объединяются, включая запросы через загрузчики с общим менеджером. Путь, декодер и uploader определяет первый принятый запрос. Ошибки I/O, декодирования, переполнения очереди и upload доступны в `FAILED`. Некорректная identity может быть отклонена исключением прямо в `Load`.
- Вызывайте `PumpUploads()` на потоке создания загрузчика в каждом управляющем тике. Вызов продвигает и CPU-only загрузки. Опциональный `Uploader<T>` получает `shared_ptr<const T>` и возвращает `ResourceUpload` с валидным `Representation`, неблокирующим `IsComplete` и `Wait` для завершения конкретной отправки при остановке. Версия становится `READY`, когда `IsComplete()` возвращает `true`. См. [контракт адаптера](../../resources/README.md#владение-и-использование).
- `Cancel(handle)` отменяет текущую попытку и разрешает retry, хотя прежняя работа ещё может освобождать свои ресурсы. После остановки производителей вызовите `Shutdown()` в потоке создания загрузчика, до остановки исполнителя и уничтожения backend. Вызов отменяет незавершённую загрузку и дожидается принадлежащих сервису работ. Явный `Shutdown` может сообщить ошибку завершения backend. Деструктор выполняет остановку. `PumpUploads`, остановку и уничтожение не вызывайте из callbacks или конкурентно друг с другом.

Ниже показаны запрос при входе в сцену и повторяемая проверка на управляющем тике. Сохраняйте выданную lease на всё время работы с данными. После ошибки вызывайте `QueueMesh` снова, когда её причина устранена.

```cpp
#include <filesystem>

#include <GraphicsEngine/resources/async_resource_loader.h>
#include <GraphicsEngine/resources/mesh_data.h>
#include <GraphicsEngine/resources/resource_handle.h>
#include <GraphicsEngine/resources/resource_identity.h>
#include <GraphicsEngine/resources/resource_manager.h>
#include <GraphicsEngine/resources/resource_observation.h>

NResources::ResourceHandle<NResources::MeshData> QueueMesh(NResources::AsyncResourceLoader& loader,
                                                           const std::filesystem::path& path) {
    return loader.LoadMesh(NResources::ResourceIdentity::FromPath("mesh", path), path);
}

NResources::ResourceObservation<NResources::MeshData>
TickMesh(NResources::AsyncResourceLoader& loader,
         const NResources::ResourceManager& resources,
         NResources::ResourceHandle<NResources::MeshData> handle) {
    loader.PumpUploads();
    return resources.Observe(handle);
}
```

## ResourceIo — только чтение байтов

`ResourceIo(config = {}, reader = {})` читает файлы на выделенных I/O-потоках. `WorkerCount`, `MaxPendingReads` и `MaxReadBytes` положительны, по умолчанию 2, 64 и 64 МиБ соответственно. Лимит pending включает работу активных запросов и обработчиков завершения. Пустой reader выбирает файловую систему. Собственный reader получает путь, `stop_token` и лимит байтов, должен поддерживать конкурентные вызовы, кооперативную отмену и соблюдать лимит.

| Вызов | Параметры и результат | Ошибки и ограничения |
| --- | --- | --- |
| `Read(path, completion = {})` | Возвращает `ResourceIoRequest` без ожидания. Обработчик вызывается один раз на I/O-потоке после публикации результата. | Пустой путь даёт `INVALID_ARGUMENT`, переполнение или остановка — `INVALID_STATE`. В callback передавайте результат дальше и быстро возвращайтесь. |
| `request.IsValid()`, `GetResult()` | Проверка заполненности запроса и получение `shared_ptr<const ResourceIoResult>`. До завершения `GetResult` возвращает `nullptr`. | Итог содержит путь, `SUCCEEDED`, `FAILED` или `CANCELLED`, байты при успехе и диагностику при ошибке. Запрос и данные можно удерживать после уничтожения службы. |
| `request.Cancel()`, `GetCompletionFailure()` | Запрашивают отмену и читают отдельную ошибку обработчика соответственно. | Отмена кооперативная. Исключение callback не отзывает уже опубликованный результат. |
| `Shutdown()` | Запрашивает отмену, завершает обработчики и присоединяет I/O-потоки. Повторный вызов допустим. | Вызывайте из управляющего потока. Вызов может ждать активный системный вызов. Остановка из собственного I/O-потока отклоняется. |

```cpp
#include <filesystem>
#include <memory>

#include <GraphicsEngine/resources/resource_io.h>

NResources::ResourceIoRequest StartRead(NResources::ResourceIo& io, const std::filesystem::path& path) {
    return io.Read(path);
}

std::shared_ptr<const NResources::ResourceIoBytes> TryGetBytes(const NResources::ResourceIoRequest& request) {
    const std::shared_ptr<const NResources::ResourceIoResult> result = request.GetResult();
    if (result && result->Status == NResources::EResourceIoStatus::SUCCEEDED) {
        return result->Bytes;
    }
    return {};
}

void StopReading(NResources::ResourceIo& io, const NResources::ResourceIoRequest& request) {
    request.Cancel();
    io.Shutdown();
}
```

Для разбора файлов передавайте байты в вычислительную задачу из callback или забирайте их на управляющем тике. Проверяйте готовность и `Failure` через `GetResult()`. Сначала остановите производителей запросов, затем `ResourceIo`, дождитесь переданных вычислительных задач и только потом уничтожьте `TaskSystem`.

## Собственные данные и бюджет

Для простого CPU-ресурса используйте `Request<T>` → `BeginLoading` → `PublishReady` либо `Fail`. Успешный `BeginLoading(handle)` возвращает `ResourceOperation<T>`, привязанный к одной попытке. Он допускается из `UNLOADED` или `FAILED`, иначе даёт `INVALID_STATE`. `TryBeginLoading` в неподходящем состоянии возвращает `std::nullopt`. `PublishReady(operation, payload, reservation = nullptr)` требует текущую попытку в `LOADING` и непустой `shared_ptr<T>`. Просроченная попытка даёт `INVALID_STATE`, пустые данные — `INVALID_ARGUMENT`. После успешной публикации обращайтесь к данным как к неизменяемым, в том числе через любые сохранённые ссылки. `Fail(operation, error)` требует ту же текущую попытку и сохраняет указанную диагностику. Если допуск состоялся, доведите попытку до публикации, ошибки или отмены.

`ResourceManager(budget)` и `SetMemoryBudget(budget)` задают `MaxCpuBytes` для будущих допусков, а `GetMemorySnapshot()` возвращает текущие счётчики и лимит. `ReserveDecode(resourceClass, bytes)` резервирует CPU-память без ожидания и может дать `OUT_OF_MEMORY`. Передавайте в публикацию действительный резерв этого менеджера и того же класса. Успешная публикация потребляет резерв, иначе его можно освободить уничтожением владельца. Существующие leases сохраняются при изменении бюджета. Для собственного payload с динамической памятью можно специализировать `ResourceMemorySize<T>`.

```cpp
#include <cassert>
#include <memory>
#include <optional>

#include <GraphicsEngine/resources/resource_handle.h>
#include <GraphicsEngine/resources/resource_lease.h>
#include <GraphicsEngine/resources/resource_manager.h>
#include <GraphicsEngine/resources/resource_memory.h>

void PublishPalette() {
    NResources::ResourceManager resources{NResources::ResourceMemoryBudget{.MaxCpuBytes = 1024}};
    const NResources::ResourceHandle<int> handle = resources.Request<int>({"palette", "accent"});
    const NResources::ResourceOperation<int> operation = resources.BeginLoading(handle);
    NResources::ResourceMemoryReservation reservation = resources.ReserveDecode("palette", sizeof(int));
    resources.PublishReady(operation, std::make_shared<int>(42), &reservation);
    const std::optional<NResources::ResourceLease<int>> lease = resources.TryAcquire(handle);
    assert(lease && **lease == 42);
}
```

Если приложению нужен собственный многостадийный загрузчик, `TryQueueLoading(handle)` атомарно допускает попытку в `QUEUED` или возвращает пустой результат для состояний, кроме `UNLOADED` и `FAILED`. `TryAdvance(operation, from, to, ...)` принимает текущую попытку и ожидаемое исходное состояние. Допустимые переходы: `QUEUED → LOADING → CPU_READY → UPLOADING → READY` и `CPU_READY → READY`. Для `CPU_READY` передайте `cpu`, для `READY` требуется новый или ранее опубликованный CPU payload. При публикации backend-представления передайте `cpu` вместе с `gpu`, чтобы связать их время жизни. `reservation` передаёт действительный резерв памяти, а `cpuOwnership` позволяет получить владеющий CPU-указатель в выходном параметре. Несовпадение попытки или недопустимый переход дают `false`. Публикация может бросить ошибку выделения или бюджета.

`IsOperationCurrent` проверяет поколение попытки, `GetCancellationToken` возвращает его токен или пустой токен для просроченной попытки. Эти проверки не удерживают состояние от дальнейшего изменения. `TryFail(operation, error)` и `TryCancel(operation)` возвращают `false`, если указанную попытку уже нельзя завершить. `TryCancelLoading(handle)` отменяет текущую загрузку и возвращает её операцию, если отмена состоялась. `IsCancellationRequested(operation)` проверяет, совпадает ли переданная попытка с отмеченным отменённым поколением на ещё зарегистрированном handle.

Пример публикует результат по этапам без backend. При конкурентной отмене или выгрузке очередной переход возвращает `false`. Диагностика выделяется до допуска, чтобы обработчик отказа мог передать её без копирования строки. Если публикация бросает исключение, `TryFail` завершает только указанную попытку и сохраняет её ошибку, а исключение передаётся вызывающему коду. При превышении бюджета код `OUT_OF_MEMORY` доступен через `GetFailure(handle)`, пока ресурс в `FAILED`. Когда бюджет позволяет, повторите вызов с тем же handle. Если другая попытка уже началась, `TryFail` со старой операцией вернёт `false` и сохранит состояние новой.

```cpp
#include <memory>
#include <optional>
#include <stop_token>
#include <utility>

#include <GraphicsEngine/lib/common/error/error.h>
#include <GraphicsEngine/lib/common/error/exception.h>
#include <GraphicsEngine/resources/resource_handle.h>
#include <GraphicsEngine/resources/resource_manager.h>
#include <GraphicsEngine/resources/resource_state.h>

bool PublishCpuVersion(NResources::ResourceManager& resources, NResources::ResourceHandle<int> handle) {
    using NResources::EResourceState;

    const std::shared_ptr<const int> payload = std::make_shared<const int>(42);
    NCommon::ErrorInfo failure{.Code = NCommon::EError::UNKNOWN, .Message = "CPU version publication failed"};
    const std::optional<NResources::ResourceOperation<int>> operation = resources.TryQueueLoading(handle);
    if (!operation) {
        return false;
    }
    try {
        if (!resources.TryAdvance(*operation, EResourceState::QUEUED, EResourceState::LOADING)) {
            return false;
        }
        const std::stop_token stop = resources.GetCancellationToken(*operation);
        if (stop.stop_requested()) {
            return false;
        }
        return resources.TryAdvance(*operation, EResourceState::LOADING, EResourceState::CPU_READY, payload) &&
               resources.TryAdvance(*operation, EResourceState::CPU_READY, EResourceState::READY);
    } catch (const NCommon::Exception& error) {
        failure.Code = error.code();
        resources.TryFail(*operation, std::move(failure));
        throw;
    } catch (...) {
        resources.TryFail(*operation, std::move(failure));
        throw;
    }
}
```

Операции менеджера синхронизируют доступ к его состоянию. Вызывающая сторона координирует последовательности из нескольких операций, срок жизни менеджера и публикацию своих данных. Деструктор payload может выполниться в потоке, освободившем последнего владельца. Учитывайте это в собственных deleters и при выборе времени уничтожения backend.

См. [пример загрузки модели](../../samples/sample_7_model/scenario.h), [пример загрузки при переключении сцен](../../samples/sample_8_scene_switching/scenario.h) и [внутренние контракты Resources](../../resources/README.md).

## Связанные сценарии

- [Создать асинхронную пользовательскую систему](../how_to/custom_async_system.md).
- [Загрузить ресурс и отобразить 3D-модель](../how_to/load_and_render_model.md).
