# Scene — создание, переключение и выгрузка сцен

Используйте `NScene::SceneManager`, когда приложению нужно подготовить несколько сцен и явно выбрать одну активную. Каждая `NScene::Scene` владеет именем и собственным `NEcs::World`. Сущности, компоненты и системы принадлежат этому миру. Общий `ResourceManager` имеет свой жизненный цикл.

## Быстрый старт

Пример создаёт сцену, добавляет именованную сущность до начала обновлений, переключает активную сцену и показывает, что приобретённое владение переживает выгрузку.

```cpp
#include <cassert>
#include <memory>

#include <GraphicsEngine/ecs/entity_ref.h>
#include <GraphicsEngine/ecs/world.h>
#include <GraphicsEngine/scene/scene.h>
#include <GraphicsEngine/scene/scene_handle.h>
#include <GraphicsEngine/scene/scene_manager.h>

int main() {
    NScene::SceneManager scenes;
    const NScene::SceneHandle level = scenes.CreateScene("level");
    const std::shared_ptr<NScene::Scene> retained = scenes.Acquire(level);
    const NEcs::EntityRef player = retained->CreateEntity("player");
    retained->CommitPending();
    assert(player.IsAlive());

    scenes.Activate(level);
    assert(scenes.GetActiveHandle() == level);
    assert(scenes.AcquireActive() == retained);

    const NScene::SceneHandle menu = scenes.RegisterScene(std::make_unique<NScene::Scene>("menu"));
    scenes.Activate(menu);
    scenes.Unload(level);
    assert(level.IsValid() && !scenes.IsRegistered(level));
    assert(retained->GetName() == "level");
    [[maybe_unused]] const NEcs::World& world = retained->GetWorld();

    scenes.Deactivate();
    assert(!scenes.GetActiveHandle() && !scenes.AcquireActive());
    assert(scenes.IsRegistered(menu));
    scenes.Unload(menu);
}
```

## Операции SceneManager

| Вызов | Параметры и результат | Ошибки и ограничения |
| --- | --- | --- |
| `SceneManager()` | Создаёт пустой реестр без активной сцены. Текущий поток становится потоком владельца. | Менеджер нельзя копировать или перемещать. Исчерпание идентификаторов менеджеров даёт `INVALID_STATE`. |
| `CreateScene(name = {})` | Создаёт базовую `Scene` с необязательным именем и возвращает `SceneHandle`. | Сцену нужно активировать явно. Имя служит описанием и может повторяться. |
| `RegisterScene(scene)` | Принимает `std::unique_ptr<Scene>` по значению и возвращает дескриптор. Подходит и для производного класса. | Пустой указатель даёт `INVALID_ARGUMENT`. После передачи владения вызывающий код получает сцену через `Acquire`. |
| `IsRegistered(handle)` | Возвращает `true`, если этот менеджер всё ещё принимает дескриптор. | Для пустого, чужого или выгруженного дескриптора возвращает `false`. |
| `Acquire(handle)` | Возвращает `std::shared_ptr<Scene>` для зарегистрированной сцены, в том числе неактивной. | Пустой, чужой или устаревший дескриптор даёт `NOT_FOUND`. |
| `Activate(handle)` | Выбирает указанную сцену. Предыдущая остаётся зарегистрированной. | Недействительная регистрация даёт `NOT_FOUND`. Повторный выбор той же сцены допустим. |
| `Deactivate()` | Снимает выбор активной сцены и сохраняет все регистрации. | Допустим и при пустом выборе. |
| `GetActiveHandle()`, `AcquireActive()` | Возвращают соответственно `std::optional<SceneHandle>` и `std::shared_ptr<Scene>`. | Без активной сцены возвращают `std::nullopt` и `nullptr`. |
| `Unload(handle)` | Удаляет регистрацию и сразу делает дескриптор устаревшим. При выгрузке активной сцены выбор становится пустым. | Недействительная регистрация даёт `NOT_FOUND`. Уже полученные `shared_ptr` сохраняют сцену. |

Все операции реестра, включая чтение и получение владения, вызывайте в потоке создания менеджера. Обращение из другого потока бросает `NCommon::Exception` с кодом `NCommon::EError::INVALID_STATE`. Другие коды из таблицы доступны через `Exception::code()`. Создание, регистрация и выгрузка также могут бросить исключение при выделении памяти.

`SceneHandle` можно копировать и сравнивать. `IsValid()` проверяет заполненность дескриптора, поэтому после выгрузки всё ещё может вернуть `true`. Для проверки живой регистрации используйте `IsRegistered`. `GetSlotIndex()` и `GetGeneration()` возвращают значения для диагностики. Храните и передавайте полный дескриптор, привязанный к конкретному менеджеру.

## World и время жизни

- `Scene(name = {})` создаёт пустой мир. `GetName()` и обе перегрузки `GetWorld()` возвращают заимствованные ссылки. Удерживайте владельца `Scene` всё время использования этих ссылок.
- `CreateEntity(name = {})` ставит создание сущности в очередь и возвращает `EntityRef`. Непустое имя добавляет `NameComponent`. При изолированной подготовке мира вызовите `CommitPending()`, чтобы применить очередь до первого чтения. В работающем приложении соблюдайте безопасные границы структурных изменений мира.
- `AddSystem<TSystem>(args...)` передаёт аргументы конструктору системы и регистрирует её в этом мире. Тип объявляет `Access` и предоставляет `Update(SystemContext<Access>&)`. Фаза по умолчанию — `UPDATE`. Регистрируйте системы при подготовке мира. Повторный идентификатор системы даёт `INVALID_ARGUMENT`. Пример регистрации и вызова системы есть в [тестах Scene](../../scene/test/typed_systems.cpp).
- Получите `shared_ptr<Scene>` в потоке владельца и передайте его работе, которая читает мир. Владение удерживает память, а допустимые чтения и записи определяют правила доступа `World`. Деструктор сцены может выполниться в потоке, освободившем последний `shared_ptr`.
- Переключайте и выгружайте сцены на контролируемой границе кадра. Перед уничтожением используемых служб прекратите запуск работ и дождитесь завершения обновления и извлечения данных из мира. Удаление регистрации само по себе эти работы не останавливает. Приобретённые сцены могут пережить менеджер.

Зарегистрировать систему можно при подготовке зарегистрированной сцены через `scenes.Acquire(handle)` или на отдельной `Scene` перед передачей в `RegisterScene`.

```cpp
#include <GraphicsEngine/ecs/entity_ref.h>
#include <GraphicsEngine/ecs/system_access.h>
#include <GraphicsEngine/ecs/system_context.h>
#include <GraphicsEngine/scene/scene.h>

namespace {

struct Score {
    int Value = 0;
};

class ScoreSystem {
public:
    using Access = NEcs::NSystem::Access<NEcs::NSystem::Write<Score>>;

    void Update(NEcs::NSystem::SystemContext<Access>& context) {
        context.ForEach<Score>([](const NEcs::EntityRef&, Score& score) { ++score.Value; });
    }
};

} // namespace

void RegisterScoreSystem(NScene::Scene& scene) {
    scene.AddSystem<ScoreSystem>();
}
```

В приложении с настроенным Game mode используйте `Application::GetScenes()` для доступа к общему реестру. Подготовкой сцены и выбором момента активации управляет приложение. См. [настройку Game mode](application.md), [создание сущности](../how_to/create_entity.md), [руководство по переключению сцен и времени жизни](../how_to/scene_switching.md) и [репозиторный пример sample 8](../../samples/sample_8_scene_switching/main.cpp).

[Внутренние контракты Scene](../../scene/README.md)
