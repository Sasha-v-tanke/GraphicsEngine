# Создать собственный проход RenderGraph

Добавьте цветовой проход, который очищает полученное изображение swapchain и рисует
подготовленную геометрию. `GraphPresentation` запишет команды Vulkan, отправит кадр на GPU
и передаст изображение на отображение. Для первого опыта можно оставить только очистку.

## Подготовить окно и ресурсы

Соберите движок с Vulkan и GLFW. На потоке владельца окна создайте `GraphPresentation`,
передайте число активных слотов через `PresentationConfig::MaxActiveFrames` и удерживайте
окно до уничтожения `GraphPresentation`. В цикле обрабатывайте события окна и передавайте
фактический размер framebuffer в `SetPresentationSize`.

Для рисования получите `RenderPlan` из снимка `RenderWorld` через `Renderer::Prepare`.
До отправки подготовьте версии меша и материала из команд плана через `PrepareMesh`
и `PrepareMaterial`. Для текстурного материала сначала вызовите `PrepareImage` и
`PrepareSampler`. Конвейер для этого прохода должен соответствовать цвету из
`GetColorFormat()` и sample count `X1`. Отключите тест и запись глубины. Для прохода с
одной очисткой подготовка меша и материала не требуется.
[Подготовка ресурсов в Renderer](../about/renderer.md#явная-подготовка-текстур-и-материалов)

## 1. Используйте идентичность кадра и полученную цель

Передайте `plan.GetFrame()` в `GraphPresentation::Render` и используйте ту же идентичность
в `RenderGraphBuilder`. Она включает `ApplicationFrameIndex`, `SimulationIndex`,
`FrameSlotIndex` и ненулевое `Generation`. Оконный исполнитель начинает с кадра 0 и
ожидает слот `ApplicationFrameIndex % MaxActiveFrames`. При переиспользовании слота
используйте новое поколение из runtime. На повторной попытке до принятой отправки
сохраните все поля кадра.

`Render` синхронно вызывает builder после успешного acquire. Внутри callback импортируйте
полученный `SwapchainGraphTarget` через `ImportSwapchain(target, EResourceUsage::UNDEFINED)`.
Размер и формат берутся из цели, конечный usage `PRESENT` задаётся автоматически.
Исполнитель принимает именно цель этого acquire. При `UNDEFINED` начальное содержимое
считается неопределённым.

Для деклараций CPU-графа `ImportImage(graphics, image, initialUsage, finalUsage)` принимает
живой `ImageHandle` его владельца `Graphics`. Укажите фактический начальный usage и
состояние, нужное следующему потребителю. Дескриптор должен поддерживать эти usages и
соответствующий GPU-доступ. Например, конечный `SAMPLED_READ` требует `Sampled` и
`GpuRead`. Импортируются целые 2D-изображения RGBA8/BGRA8 UNORM или D32 с
одним mip и одним слоем. Оконный исполнитель отклоняет оставшиеся в плане импорты
постоянных изображений и буферов. Текстуры в оконном проходе поступают из подготовленного
материала через `PrepareImage`/`PrepareSampler`, поэтому их не добавляют в `Reads`.
[Правила импорта и usages](../about/render_graph.md#импорт-и-объявления)

## 2. Объявите проход и скомпилируйте граф

Добавьте `COLOR_ATTACHMENT_WRITE` в `Writes` и укажите тот же ID в `ColorAttachments`.
Оставьте `Reads` пустым. Для первой записи выберите `CLEAR` и `STORE`, чтобы определить
и сохранить содержимое перед `PRESENT`. Для следующего прохода поверх того же цвета
можно выбрать `LOAD` и `STORE`. Запись всё равно объявляется один раз в `Writes`.
`LOAD` сообщает о чтении прежнего содержимого attachment.

Объявляйте производителя содержимого до потребителя. `Compile()` выводит зависимости
из обращений к ресурсам. Для порядка между проходами без общей зависимости по ресурсу
используйте `AddDependency(before, after)` с ID из того же builder. Проход без влияния
на экспорт или объявленные побочные эффекты может быть отсечён.

Функция ниже реализует один проход для готового `RenderPlan`. Она возвращает результат
отправки вызывающему коду, который владеет кадровым слотом.

```cpp
#include <memory>
#include <span>
#include <utility>

#include <GraphicsEngine/graphics/frame_submission.h>
#include <GraphicsEngine/renderer/presentation/presentation.h>
#include <GraphicsEngine/renderer/render_graph.h>
#include <GraphicsEngine/renderer/renderer.h>

NGraphics::FrameSubmissionResult RenderColorPass(NRenderer::GraphPresentation& presentation,
                                                 const NRenderer::RenderPlan& plan) {
    const NRenderer::RenderFrameIdentity frame = plan.GetFrame();
    const auto build = [&plan, frame](const std::shared_ptr<const NRenderer::SwapchainGraphTarget>& target) {
        NRenderer::RenderGraphBuilder builder{frame};
        const NRenderer::GraphResourceId color = builder.ImportSwapchain(target, NRenderer::EResourceUsage::UNDEFINED);

        NRenderer::GraphicsPassDescription pass;
        pass.Writes = {{color, NRenderer::EResourceUsage::COLOR_ATTACHMENT_WRITE}};
        pass.ColorAttachments = {{
                .Resource = color,
                .Load = NRenderer::EAttachmentLoad::CLEAR,
                .Store = NRenderer::EAttachmentStore::STORE,
                .ClearColor = {0.02F, 0.04F, 0.08F, 1.0F},
        }};
        const std::span<const NRenderer::DrawCommandData> draws = plan.GetDrawCommands();
        pass.DrawCommands.assign(draws.begin(), draws.end());
        (void)builder.AddGraphicsPass(std::move(pass));
        return builder.Compile();
    };
    return presentation.Render(frame, build);
}
```

`Compile()` возвращает план на CPU. У этого прохода в `GetTransitions()` есть
переходы `UNDEFINED → COLOR_ATTACHMENT_WRITE` перед проходом и
`COLOR_ATTACHMENT_WRITE → PRESENT` после него. `GraphPresentation` проверяет
кадр, ресурсы и совместимость подготовленного конвейера перед записью и преобразует
семантические переходы в Vulkan barriers. Код прохода передаёт декларации и команды
рисования через callback.

## 3. Обработайте отправку, завершение и следующий acquire

1. Сначала проверьте `result.Completion.IsValid()`. Валидная точка означает принятую
   GPU-отправку, даже если `Status` равен `OUT_OF_DATE` или `FAILED`. Сохраните точку
   за этим кадром до обработки статуса и `Failure`. Для следующей отправки переходите
   к следующему `ApplicationFrameIndex`.
2. При `NOT_READY`, `SUSPENDED` или `OUT_OF_DATE` **без** точки завершения сохраните
   исходную идентичность и план. Обработайте события и размер framebuffer, затем
   повторите `Render`, когда окно и исполнитель готовы. На этих попытках до acquire
   callback не вызывается. При `Failure` обработайте исключение из результата и завершите
   ошибочный путь. Ошибки входного кадра или потока могут выйти из `Render` напрямую.
3. На потоке владельца опрашивайте `presentation.IsCompleted(completion)` для принятых
   отправок. После завершения сигнализируйте runtime, чтобы он мог освободить кадровые
   данные и переиспользовать слот. На выходе прекратите приём новых кадров и завершите
   принятые отправки штатным путём остановки runtime.
4. Backend управляет удержанием принятых GPU-ресурсов, отображением и освобождением
   WSI-ресурсов. GPU completion относится к отправке. Повторную доступность изображения
   определяет следующий acquire. Цель аннулируется при выходе backend из записи, в том числе
   при ошибке. Каждый новый вызов builder получает цель текущего acquire и создаёт новые
   graph IDs.

[Статусы Graphics и владение ресурсами](../about/graphics.md) ·
[Результат отправки](../../graphics/frame_submission.h)

## Запустите полный сценарий

[Triangle](../../samples/sample_5_triangle/scenario.h) содержит работающую интеграцию этого
прохода. `Scene::Prepare` готовит меш и материал. `Runtime::Extract` регистрирует
GPU-completion через `FrameContext::RegisterGpuCompletion`, а `Runtime::Draw` готовит план.
Чтобы подставить функцию из руководства, замените вызов `m_presentation.Render(...)`
в `Runtime::Pump` на `RenderColorPass(m_presentation, *pending.Plan)`. На потоке окна
`Pump` сохраняет принятую точку до обработки ошибки и завершает promise после
`IsCompleted`. `Runtime::Drain` завершает
принятые отправки при остановке. Таким образом runtime получает сигнал для освобождения
кадрового слота, а следующий кадр получает свою цель через очередной `Render`.

Эти команды из корня репозитория собирают и запускают Triangle при настроенных
зависимостях Vulkan и GLFW.

```sh
cmake --preset ci-vulkan-glfw -DGRAPHICS_ENGINE_BUILD_SAMPLES=ON
cmake --build --preset ci-vulkan-glfw --target GraphicsEngineSampleTriangle GraphicsEngineGraphPresentationTests
./cmake-build-ci-vulkan-glfw/GraphicsEngineSampleTriangle
```

В окне виден треугольник на тёмно-синем фоне. При полном прогоне sample выводит
`submitted=240 completed=240 recycled=240`. Интеграционные тесты проверяют равенство
счётчиков для одного и трёх слотов, изменение размера, отсутствие сборки графа при
повторных попытках acquire и недействительность уже использованной цели.
Следующая команда требует доступный дисплей, Vulkan ICD и validation layer.

```sh
ctest --preset ci-vulkan-glfw -R '^GraphicsEngineGraphPresentationTests$' -V
```

В выводе проверьте, что `IndexedTriangleThroughWorldGraphAndEngineWithResizeAndMultipleSlots`
и `AcquireRetriesDoNotBuildGraphsAndConsumedTargetsExpire` выполнились без `SKIPPED`.
[Тесты оконного исполнения](../../renderer/presentation/test/presentation.cpp)

## Диагностика и ограничения

| Действие | Где возникает ошибка | `NCommon::Exception` |
| --- | --- | --- |
| Вызвать `ImportSwapchain(nullptr, EResourceUsage::UNDEFINED)`. | При импорте. Используйте цель callback. | `INVALID_ARGUMENT`, `Null swapchain import` |
| Дважды добавить одинаковую запись цвета в `pass.Writes`. | При `Compile()`. Укажите одну запись и один attachment для этого цвета. | `INVALID_ARGUMENT`, `Conflicting or duplicate use of a resource in one pass` |
| Очистить transient-изображение, затем объявить его `SAMPLED_READ` в `Reads` другого прохода. | `Compile()` проходит, оконная проверка отклоняет привязку перед записью. `Render` возвращает `FAILED` с исключением в `Failure`, без принятой отправки. | `INVALID_ARGUMENT`, `Color executor does not bind graph resources to material inputs` |

[Тесты импорта и конфликтов](../../renderer/test/render_graph.cpp) ·
[Тест отклонения transient-чтения](../../renderer/test/execution_validation.cpp)

Цветовой путь принимает один текущий swapchain target и один цветовой attachment на
проход. Поддерживаются временные цветовые attachments RGBA8/BGRA8 UNORM с `X1`.
Стандартный 3D путь отдельно поддерживает временный D32 depth attachment. Для
проверенного многопроходного примера с временными attachments см.
`TransientMultipassPoolingResizeAndFrameSlotsValidationClean` в
[тестах оконного исполнения](../../renderer/presentation/test/presentation.cpp).

Публичный путь исполнения привязан к окну. Самостоятельный offscreen-вывод,
чтение transient attachment в шейдере графа, compute/copy passes, асинхронное исполнение
проходов и physical multi-queue этим API не поддерживаются. Параллельная запись CPU через
`GraphRecordingConfig` использует существующий `TaskSystem`. GPU-отправка проходов идёт
по одному графическому пути.
[Публичный интерфейс GraphPresentation](../../renderer/presentation/presentation.h)
