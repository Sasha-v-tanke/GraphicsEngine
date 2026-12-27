# TaskSystem — задачи CPU, зависимости и группы

Используйте `NCommon::TaskSystem`, когда приложению нужен собственный пул CPU с явными зависимостями
между задачами или с группой динамически создаваемых задач. Заголовок
[`<GraphicsEngine/lib/thread/task/task_system.h>`](../../lib/thread/task/task_system.h) входит
в SDK. Для независимого вычисления с типизированным результатом в уже работающем Application
используйте [RunAsync или Spawn](application.md#независимые-вычисления). Они используют пул
Application. Отдельный `TaskSystem` создаёт собственные рабочие потоки.

## Короткий пример

```cpp
#include <array>

#include <GraphicsEngine/lib/thread/task/task_system.h>

int main() {
    int result = 0;
    NCommon::TaskSystem tasks{1};
    const NCommon::TaskHandle prepare = tasks.Submit([&result](NCommon::TaskContext&) {
        result = 21;
    });
    const std::array<NCommon::TaskHandle, 1> dependencies{prepare};
    const NCommon::TaskHandle finish = tasks.Submit([&result](NCommon::TaskContext&) {
        result *= 2;
    }, dependencies);

    tasks.Wait(finish);
    return tasks.GetStatus(finish) == NCommon::ETaskStatus::COMPLETED && result == 42 ? 0 : 1;
}
```

Зависимость упорядочивает запись двух задач. Поток, создавший пул, читает результат после `Wait`.
Аналогичный порядок проверяют `RunsDependencyChainsInOrder` и `RunsDependentTaskAfterMultiplePrerequisitesComplete`
в [тестах TaskSystem](../../lib/thread/test/task/task_system.cpp).

## Публикация, ошибки и отмена

- `TaskSystem(workerCount)` сразу запускает пул. Аргумент по умолчанию — `std::thread::hardware_concurrency()`,
  ноль нормализуется до одного потока. `GetWorkerCount()` возвращает фактический неизменяемый размер.
- `Submit(function, dependencies = {})` принимает `std::function<void(TaskContext&)>` и диапазон
  `std::span<const TaskHandle>`, возвращает `TaskHandle`. Диапазон нужен на время вызова. Задача
  может начать работу после успешного завершения всех предшественников, порядок независимых задач не задан.
  Пустой обработчик, пустой или чужой дескриптор в диапазоне и повторная зависимость дают `INVALID_ARGUMENT`.
  Закрытие допуска при остановке даёт `INVALID_STATE`. Ошибки подготовки, например выделения памяти,
  выбрасываются в вызывающем потоке.
- `GetStatus(task)` возвращает `ETaskStatus`. Конечные состояния — `COMPLETED`, `FAILED`, `CANCELLED`.
  `GetError(task)` возвращает необязательный `ErrorInfo` с кодом и сообщением для `FAILED`.
  Исключения проекта и `std::system_error` сохраняют код, обычные и неизвестные исключения дают `UNKNOWN`.
  При ошибке или отмене предшественника его зависимые задачи отменяются, включая опубликованные позднее.
  Для причины сбоя читайте ошибку самого предшественника.
- `Cancel(task)` отменяет ещё не начатую задачу и её зависимых потомков. Для уже завершённой задачи
  вызов ничего не меняет. Для исполняющейся задачи он даёт `INVALID_STATE`. Отмена не прерывает код CPU.
- `Wait(task)` возвращается после конечного состояния и уничтожения захватов этого обработчика.
  Исход следует читать через `GetStatus` и `GetError`. В частности, ожидание отменённой задачи не
  дожидается всех её предшественников. Обычный `Spawn` также не присоединяет потомка к ожиданию родителя.
- `WaitIdle()` ждёт отсутствия незавершённой работы. Для окончательного drain прекратите внешние публикации
  и закройте все группы. `Wait` и `WaitIdle` из рабочего потока того же пула дают `INVALID_STATE`.
  Выражайте порядок через зависимости и избегайте циклических ожиданий, в том числе между пулами.

`TaskHandle` и `TaskGroupHandle` можно копировать и сравнивать. `IsValid()` проверяет заполненность
дескриптора. `GetId()` предназначен для диагностики в пределах владельца. Передавайте полный дескриптор
тому же живому `TaskSystem`. Методы с пустыми или чужими дескрипторами дают `INVALID_ARGUMENT`.

## Контекст рабочего потока

Используйте `TaskContext` только в вызове, которому он передан. `GetTask()` возвращает дескриптор
текущей задачи, а `GetWorkerIndex().GetValue()` — индекс рабочего потока в пределах пула.
`IsCurrentInvocation(system)` проверяет текущий вызов на этом потоке и принадлежность пулу.
`TaskSystem::IsCurrentThreadWorker()` сообщает, выполняется ли код на рабочем потоке какого-либо пула.

`Spawn(function, dependencies)` публикует обычную задачу из обработчика, диапазон зависимостей
можно опустить. `GetFrameOrigin()` возвращает необязательные метаданные происхождения
(`RunGeneration`, `FrameSequence`). Они не продлевают время жизни кадра и не дают доступа к World.

## Группы задач

Группа подходит для пакета работ, число участников которого увеличивается во время исполнения.
[Тест JoinsDeepDescendantsAfterSealOnOneWorker](../../lib/thread/test/task/task_group.cpp) проверяет
ожидание рекурсивных потомков и запуск продолжения после группы на одном рабочем потоке.

```cpp
#include <GraphicsEngine/lib/thread/task/task_system.h>

bool RunGroup() {
    int value = 0;
    NCommon::TaskSystem tasks{1};
    const NCommon::TaskGroupHandle group = tasks.CreateTaskGroup();
    tasks.SubmitToGroup(group, [&value](NCommon::TaskContext& context) {
        context.SpawnInGroup([&value](NCommon::TaskContext&) {
            value = 21;
        });
    });
    const NCommon::TaskHandle finish = tasks.SubmitAfterGroup(group, [&value](NCommon::TaskContext&) {
        value *= 2;
    });
    tasks.SealGroup(group);
    tasks.Wait(finish);
    return tasks.GetStatus(finish) == NCommon::ETaskStatus::COMPLETED && value == 42;
}
```

| Операция | Результат и ограничения |
| --- | --- |
| `CreateTaskGroup()` | Возвращает `TaskGroupHandle` новой группы в состоянии `OPEN`. Пустая открытая группа тоже учитывается в `WaitIdle()`. |
| `SubmitToGroup(group, function, dependencies = {})` | Возвращает дескриптор участника. Внешний допуск действует до закрытия группы. Для закрытой группы возвращается ошибка `INVALID_STATE` через исключение. |
| `SealGroup(group)` | Закрывает внешнее добавление. Исполняющийся участник может продолжать добавлять потомков через `TaskContext::SpawnInGroup(function, dependencies = {})`. Вызов без группы или после отмены даёт `INVALID_STATE`. |
| `SubmitAfterGroup(group, function)` | Возвращает дескриптор задачи, которая выполнится при `COMPLETED` группы и отменится при `FAILED` или `CANCELLED`. Участник не должен зависеть от продолжения своей группы. |
| `CancelGroup(group)` | Закрывает группу, отменяет ожидающих участников и позволяет работающим завершиться. Работающий участник может проверять `IsGroupCancellationRequested()` и выйти досрочно. |
| `WaitGroup(group)` | Ждёт конечного состояния группы и уничтожения захватов её участников. Вызывайте вне рабочих потоков. Из любого worker вызов даёт `INVALID_STATE`. |
| `GetGroupStatus(group)`, `GetGroupError(group)` | Возвращают `ETaskGroupStatus` и необязательный `ErrorInfo`. После `OPEN` и `SEALED` группа достигает `COMPLETED`, `FAILED` или `CANCELLED`. Первая ошибка участника доступна после завершения и имеет приоритет над отменой. |

Ошибка участника или его отмена до запуска закрывает допуск группы и отменяет ещё не начатую работу.
Обычный `TaskContext::Spawn()` создаёт задачу вне группы. Закрывайте каждую созданную группу через
`SealGroup()` или `CancelGroup()`, включая пустые группы и обработку ошибок подготовки.

## Время жизни и остановка

Захватывайте данные по значению или удерживайте заимствованные объекты до завершения всех использующих их
задач. Удаление дескриптора не отменяет опубликованную работу. Уничтожайте пул вне его рабочих потоков,
после завершения внешних обращений. Деструктор прекращает допуск, отменяет ожидающие задачи, закрывает
группы и присоединяет потоки после выхода исполняющихся обработчиков. Удерживаемые дескрипторы не
продлевают время жизни пула. Деструкторы захватов должны быстро завершаться и не выбрасывать исключений.
Не ожидайте из них собственной финализации или простоя пула.

[Внутренний контракт TaskSystem](../../lib/thread/README.md).

## Связанные сценарии

- [Создать асинхронную пользовательскую систему](../how_to/custom_async_system.md).
