# Renderer — от ECS-компонентов к командам рисования

Renderer готовит CPU-данные для рисования из неизменяемого снимка сцены. [RenderGraph](render_graph.md)
описывает проходы и зависимости для кадра, а [Graphics](graphics.md) задаёт интерфейс ресурсов GPU,
отправки и завершения. Для однотонного кадра достаточно пути очистки [Application](application.md).

## Быстрый старт

1. Назначьте модели `TransformComponent` и `RenderableComponent`. Поля `Mesh` и `Material` принимают
   типизированные `ResourceHandle<MeshData>` и `ResourceHandle<Material>` из [Resources](resources.md).
   Опубликуйте готовые ресурсы или дождитесь их готовности средствами загрузчика.
2. Добавьте камеру с `TransformComponent` и `CameraComponent`. Положительный FOV задаёт перспективную
   проекцию, нулевой FOV даёт единичную view-projection для координат clip space.
3. Для рисования сцены подготовьте команды из извлечённого снимка через `Renderer::Prepare`
   или `Renderer::PrepareStandard` с памятью кадра. Передайте результат в оконный путь
   `GraphPresentation`, как описано в разделе [выбора пути отображения](#выбор-пути-отображения).
   [Компоненты](../../renderer/render_components.h)

Встроенный `Application` в Game mode извлекает `RenderWorld` и готовит `RenderPlan`.
При отправке кадра он передаёт `std::nullopt` вместо камеры в `BuildStandardGraph`, поэтому
результат — очистка кадра даже при сохранённой через `BindCamera` привязке.
[Game mode в Application](application.md#доступ-к-scene-и-сервисам) ·
[Контракт BuildStandardGraph](../../renderer/standard_graph.h)

[Triangle (sample 5)](../../samples/sample_5_triangle/scenario.h) создаёт сетку и камеру в clip space,
готовит ресурсы через `GraphPresentation::Prepare*` и копирует команды в цветовой проход.
[Textured (sample 6)](../../samples/sample_6_textured/scenario.h) добавляет текстуру и sampler.
[Model (sample 7)](../../samples/sample_7_model/scenario.h) загружает OBJ и PNG, добавляет перспективную
камеру и вращает модель. Он использует тот же пользовательский цветовой проход и отсекает обратные
грани конвейером. Стандартный проход с глубиной показан в
[интеграционных тестах](../../renderer/presentation/test/automatic_preparation.cpp).

## Снимок RenderWorld и готовность ресурсов

`RenderWorld` содержит идентичность кадра (`GetFrame`), виды камер (`GetViews`), объекты
с преобразованиями и версиями ресурсов (`GetObjects`), дельту к предыдущему снимку (`GetDelta`)
и записи удержания для отправки (`GetResourceUseRecords`). Runtime публикует снимок на границе
извлечения кадра. После публикации подготовка может идти одновременно со следующим обновлением ECS.

При `SKIP_OBJECT` незаполненный или ещё не готовый обязательный handle исключает весь объект из
снимка. `GetResourceDiagnostics` возвращает причину по роли mesh/material, включая исходную ошибку
ресурса, если она доступна. Чужие, устаревшие и несовместимые по типу handles считаются ошибками
входных данных. Обновление, повторная загрузка и выгрузка после извлечения влияют на будущие снимки.
Текущий снимок удерживает захваченные версии через `ResourceLease`.
[Публичный заголовок RenderWorld](../../renderer/render_world.h)

## RenderPlan, видимость и время жизни

| Операция | Результат и условия использования |
| --- | --- |
| `Prepare(world, memory)` | Синхронно готовит команды и проекции для всех видов снимка. Некорректная проекция может вызвать исключение подготовки. |
| `PrepareStandard(world, memory)` | Готовит команды-кандидаты. Стандартный путь выбирает вид и вычисляет проекцию по фактическому размеру полученного целевого изображения. |
| `SchedulePrepare(world, memory, task, completion, chunkSize)` | Планирует подготовку с проекциями после задачи из `TaskContext`. Передаёт план в callback при успехе и возвращает handle общего завершения. Ошибку задач обрабатывайте через TaskSystem. |

`RenderPlan::GetDrawCommands` возвращает детерминированно упорядоченные команды с идентификаторами
вида и объекта, преобразованием, а также handles и версиями сетки и материала. На этапе подготовки
все объекты из снимка считаются видимыми для каждой камеры. `GetBatches` описывает непрерывные
диапазоны команд с общими видом, сеткой, материалом и версиями. Эти диапазоны сохраняют исходные
прямые команды. Вызовы инстансинга и GPU-driven обработка из них автоматически не возникают.

План и его диапазоны занимают память вызывающего кода. При `SchedulePrepare` удерживайте снимок,
арену и захваты callback до завершения возвращённой задачи. Сериализуйте доступ к общей кадровой
арене с другими пользователями памяти. Ссылки и `span` из снимка и плана действуют в пределах их
кадра. Копия команды содержит handles и номера версий, а владение остаётся у leases и записей
использования. При самостоятельной отправке сохраните соответствующие версии до завершения GPU.
[Публичный заголовок Renderer](../../renderer/renderer.h) · [TaskSystem](task_system.md) ·
[Удержание ресурсов при отправке](submission_lifetime.md)

### Выбор пути отображения

Для штатного непрозрачного 3D пути вызовите `LoadStandardGraphShaders` при старте и используйте
материал с pipeline identity `pipeline:standard/opaque` или `pipeline:standard/opaque_textured`.
Текстурированный вариант требует fragment binding 0 типа `CombinedImageSampler`. Передайте
`RenderWorld`, результат `PrepareStandard`, `ViewSelection` того же кадра и менеджер ресурсов
в стандартную перегрузку `GraphPresentation::Render` на потоке владельца окна. Пустая или
недействительная камера даёт очистку и `CAMERA_UNAVAILABLE`. Неготовая подготовка отдельного
объекта даёт диагностику пропуска в `GraphRenderResult::Diagnostics`.

Для своих цветовых проходов используйте явную подготовку ресурсов, как в samples 5–7.
Для запуска соберите цели `GraphicsEngineSampleTriangle`, `GraphicsEngineSampleTextured`
или `GraphicsEngineSampleModel` с тем же пресетом, что и ClearFrame.
[Публичный интерфейс GraphPresentation](../../renderer/presentation/presentation.h) ·
[Первое приложение и сборка samples](../how_to/first_application.md)

### Явная подготовка текстур и материалов

1. Только на старте, до цикла кадров, вызовите `PrepareImage` для готовых неизменяемых RGBA8-изображений
   и `PrepareSampler` для готовых sampler descriptors. Оба вызова выполняются на потоке
   владельца `GraphPresentation`. `PrepareImage` ждёт завершения загрузки на GPU перед
   публикацией подготовленной версии, поэтому ожидание вынесено из `Render`.
2. Вызовите `PrepareMaterial` после явной подготовки всех изображений и samplers из его
   привязок. Метод использует конкретные подготовленные версии зависимостей.

`GraphPresentation` удерживает явно подготовленные версии до своего уничтожения. Подготовка
новой версии изображения оставляет привязку уже подготовленного материала на исходной версии.
Повторный вызов `PrepareMaterial` для той же версии материала с тем же конвейером сохраняет
существующую привязку.
[Подготовка ресурсов в Textured](../../samples/sample_6_textured/scenario.h) ·
[Публичный контракт PrepareImage и PrepareSampler](../../renderer/presentation/presentation.h)

[Создать собственный проход RenderGraph](../how_to/custom_render_pass.md)
[Загрузить ресурс и отобразить 3D-модель](../how_to/load_and_render_model.md)
