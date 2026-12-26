# Graphics — ресурсы GPU, отправка и завершение

`NGraphics::Graphics` предоставляет backend-independent дескрипторы, операции с ресурсами
и наблюдение за отправленной работой. Для подготовки команд сцены используйте [Renderer](renderer.md),
для исполнения оконных проходов — [RenderGraph и GraphPresentation](render_graph.md). [Внутренняя структура Vulkan backend](vulkan_backend.md) описывает границы подмодулей, их зависимости и регистрацию сборки.

## Быстрый старт и возможности

- Для первого окна используйте `ApplicationConfig::Presentation`, как в
  [ClearFrame (sample 4)](../../samples/sample_4_clear_frame/main.cpp). Пример выводит однотонный
  кадр и проверяет счётчики отправки, завершения и освобождения слотов.
- Для прямого доступа к очистке, ресурсам, upload и readback создайте `Graphics` через
  `CreatePresentationGraphics(window, config)` в сборке с Vulkan и GLFW. `Window` должен
  пережить `Graphics`. На потоке приложения задавайте актуальный framebuffer size через
  `SetPresentationSize`. При нулевом размере вывод приостанавливается. `PresentationConfig`
  задаёт `MaxActiveFrames`, требование слоя валидации и синхронный обработчик ошибок валидации,
  которому запрещено выбрасывать исключения. [Интерфейс отображения](../../graphics/presentation.h)
- `GetCapabilities` возвращает стабильные для экземпляра сведения о presentation, числе кадров
  в работе, очередях, форматах, compute, indirect draw, bindings, памяти и timestamps.
  `RequiredGraphicsCapabilities` и `MakeRequiredGraphicsCapabilities` задают требования для
  `GraphicsConfig`. Standalone `Graphics` с отключённым требованием presentation может
  представлять недоступный GPU. GPU-операции тогда сообщают `UNSUPPORTED`. Возможности
  устройства сами по себе не открывают команды compute, multi-queue или indirect draw через
  этот интерфейс. [Capabilities](../../graphics/graphics_capabilities.h) ·
  [GraphicsConfig](../../graphics/graphics_config.h)

## Дескрипторы и владение

| Публичные типы | Как использовать |
| --- | --- |
| `BufferDescriptor`, `BufferHandle` | Размер в байтах, usage, доступ и lifetime. `CreateBuffer` возвращает handle конкретного `Graphics`. [Заголовок](../../graphics/buffer.h) |
| `ImageDescriptor`, `ImageHandle` | Размер 2D, формат, mip-уровни, слои, usage, доступ и lifetime. `CubeCompatible` требует квадратных граней и слоёв группами по шесть. [Заголовок](../../graphics/image.h) |
| `ImageViewDescriptor`, `SamplerDescriptor` и handles | View выбирает аспект и диапазон mip/слоёв изображения. Sampler задаёт фильтрацию, адресацию и LOD. Доступность создания зависит от backend. [Заголовок](../../graphics/image.h) |
| `GraphicsPipelineDescriptor`, `GraphicsPipelineHandle` | Шейдеры, vertex layout, topology, raster/depth/blend, форматы attachments и sample count. [Заголовок](../../graphics/graphics_pipeline.h) |
| `Shader`, `Material` | `Shader` удерживает конкретный артефакт шейдера и задаёт entry point. `Material` описывает логический pipeline, layout и bindings ресурсов. Материал хранится в Resources и передаётся Renderer через `ResourceHandle<Material>`. [Shader](../../graphics/shader.h) · [Material](../../graphics/material.h) |

У `Graphics` есть операции `Create*`, `Get*Descriptor` и `Destroy*` для GPU handles.
Оконный `Graphics` поддерживает буферы и изображения. `CreateImageView`, `CreateSampler`
и `CreateGraphicsPipeline` на нём возвращают ошибку `UNSUPPORTED`. Для цветового рисования
передавайте CPU-дескрипторы и версии ресурсов в `GraphPresentation`. Порядок вызовов при запуске
и время жизни привязок описаны в разделе
[явной подготовки текстур и материалов](renderer.md#явная-подготовка-текстур-и-материалов).

GPU handle — идентификатор владельца и поколения ресурса. Его копирование не продлевает
время жизни. Сериализуйте создание, запросы дескрипторов, использование и удаление на потоке
владельца. Освобождайте views до их изображения. `Destroy*` удаляет логический handle и
принимает опциональный `CompletionPoint` того же владельца для отложенного освобождения.
Учитывайте всю работу, которая использует ресурс, и удерживайте её версии через leases
или `ResourceUseRecord` на границе отправки. Чужие и устаревшие handles отклоняются.
[Публичный интерфейс Graphics](../../graphics/graphics.h) ·
[Время жизни при отправке](submission_lifetime.md)

## Отправка и отображение

Оконный путь очистки принимает `FrameSubmission` через `TrySubmitFrame` или `TrySubmitFrameSet`.
Используйте `RequiresPresentation = true`, пустой `ResourceUseRecords`, цвет очистки и слот
`FrameIndex % GetCapabilities().MaxFramesInFlight`. `SubmitFrame` является отдельной
точкой входа для backend, поддерживающего её. Оконный backend очистки требует `TrySubmitFrame`
или `TrySubmitFrameSet`. Для графа используйте `GraphPresentation::Render`.

1. Сначала сохраните валидный `CompletionPoint` или все точки из `CompletionSet`. Работа может
   быть принята и при `OUT_OF_DATE` или `FAILED`. Если принятой работы нет, повторяйте
   `NOT_READY`, `OUT_OF_DATE` или `SUSPENDED` с тем же кадром и слотом, когда вывод снова доступен.
2. Обработайте `Status` и `Failure`. `PRESENTED` сообщает о результате отображения. Для
   освобождения кадровой памяти дождитесь завершения GPU. Синхронная валидация входа может
   выбросить `NCommon::Exception`. Поле `Failure` содержит исключение операции отправки/отображения.
3. На том же экземпляре проверяйте точку через `IsCompleted`. Для набора от `TrySubmitFrameSet`
   используйте `GetCompletionStatus`. Результат `PENDING` означает, что есть незавершённая точка.
   `SUCCEEDED` означает успешное завершение всех точек, а `FAILED` — что все точки безопасны для
   освобождения и хотя бы одна завершилась с ошибкой. Пустой набор означает отсутствие принятой работы и даёт
   `SUCCEEDED`. Ошибка запроса статуса сама по себе не подтверждает завершение.

`CompletionSet` удерживает совокупность точек одного владельца при опросе через его `Graphics`.
Проверка отклоняет чужие и устаревшие точки. Не подменяйте набор максимальным числом из
`GetValue()`. Точка из `GraphPresentation::Render` опрашивается через этот же
`GraphPresentation::IsCompleted`. При потере устройства прекратите обычную отправку и перейдите
к аварийному завершению владельца ресурсов. [Типы отправки](../../graphics/frame_submission.h) ·
[CompletionSet](../../graphics/completion_set.h) ·
[Создать собственный проход RenderGraph](../how_to/custom_render_pass.md)

## Асинхронное чтение

1. Создайте источник с usage `TransferSource` и инициализируйте читаемое содержимое. На потоке
   владельца вызовите `ReadBuffer(handle, range)` с ненулевым диапазоном байтов или
   `ReadImage(handle, subresource)` для целого mip одного слоя, включая грань куба.
   Байты изображения возвращаются плотно упакованными в исходном формате. Текущий путь читает
   R8, RG8, RGBA8 и BGRA8 UNORM и D32 float.
2. Вызывайте `PollReadbacks()` на потоке владельца. При занятом бюджете pending bytes приём
   запроса сообщает `NOT_READY`. Повторите запрос после продвижения. Некорректный диапазон даёт
   `INVALID_ARGUMENT`, недоступный backend или формат — `UNSUPPORTED`.
3. После `READY` получите `GetBytes()`. Независимую копию `ReadbackOperation` можно наблюдать
   в worker. Синхронизируйте переназначение или `Release` одной и той же копии. Удерживайте
   хотя бы одну копию, пока используете диапазон байтов. При `FAILED` проверьте `GetFailure`.
   Потеря устройства публикуется как `DEVICE_LOST`.

`Cancel()` переводит pending-операцию в `CANCELLED` без публикации байтов. Принятое использование
источника, staging и переданный `ResourceUseRecord` сохраняются до безопасного завершения.
Принятая операция сохраняет исходное выделение даже после удаления логического handle.
[ReadbackOperation](../../graphics/readback.h) · [Тесты readback](../../graphics/vulkan/test/transfer/readback.cpp)

## Пакетная загрузка подресурсов

`UploadImages(span)` принимает от 1 до 256 областей 2D-изображений с usage `TransferDestination`.
Для каждой области задайте mip, слой, аспект, прямоугольник в текселях, смещение и шаг строки
в байтах. Нулевой шаг означает плотную упаковку. Кубические грани адресуются слоями
+X, −X, +Y, −Y, +Z, −Z. Для BC1 начало области выравнивается на блок 4×4, частичный блок
разрешён у правого или нижнего края mip, смещение и шаг кратны 8 байтам.

Области одного подресурса должны быть непересекающимися и согласованными по `InitialUsage`
и `FinalUsage`. Указывайте фактическое начальное состояние. `UNDEFINED` допустим для ещё
не инициализированного подресурса. Незаписанные тексели в таком подресурсе остаются
неопределёнными. Конечное использование должно соответствовать дескриптору назначения.

Вызов копирует исходные байты до возврата и возвращает одну точку завершения на пакет.
Публикуйте изображение как готовое после завершения точки. Вызывайте `PollUploads()` на
потоке владельца для обработки завершённых загрузок. Некорректный пакет отклоняется до
отправки. При временной нехватке staging и `NOT_READY` повторите запрос после продвижения.
[ImageUpload](../../graphics/upload.h) · [Тесты mip, слоёв и граней](../../graphics/vulkan/test/transfer/readback.cpp)

## Снимок бюджета памяти

На потоке владельца вызовите `RefreshMemoryBudget()` между операциями с ресурсами. Обновление
не ждёт GPU и не продвигает отправки или retirement. При ошибке, в том числе при `NOT_READY`
во время сбора данных, остаётся прежний снимок. `GetMemoryBudgetSnapshot()` возвращает
`nullptr` до первого успешного сбора. Worker может получить опубликованный
`shared_ptr<const MemoryBudgetSnapshot>`, пока `Graphics` жив. Сам снимок можно хранить дольше. Повторный вход в обновление отклоняется с `INVALID_STATE`.

| Поле | Что измеряется |
| --- | --- |
| `Heaps` | Кучи памяти. Порядок стабилен для пары `OwnerId`/`QueueEpoch`. Пустой список означает, что телеметрия куч недоступна. |
| `BudgetBytes`, `Used`, `Reserved` | Бюджет и usage процесса от драйвера доступны при поддержке `VK_EXT_memory_budget`. `Reserved` учитывает блоки аллокатора вместе со свободными участками и доступен независимо от бюджета драйвера. |
| `StagingPending` | Полезные байты принятых upload/readback, завершение которых ещё не обработано. Ёмкость staging-арен и готовые readback-байты сюда не входят. |
| `RetiredAwaitingCompletion` | Байты удалённых буферов и изображений, удерживаемых принятой работой или указанной точкой завершения. Одно выделение учитывается один раз. |
| `Transient`, `Persistent` | Байты буферов и изображений реестра по их `Lifetime`, включая записи retirement. Swapchain, staging и память, удерживаемая только внешними владельцами, сюда не входят. |

`nullopt` означает отсутствие показателя, а ноль — измеренное нулевое значение. Без GPU
standalone `Graphics` публикует недоступные счётчики. `HighWaterBytes` отражает максимум
по опубликованным выборкам владельца и эпохи, включая ранее измеренное значение при временной
недоступности текущего показателя. Пики между выборками могут быть пропущены. Области учёта
пересекаются. Снимок предназначен для диагностики, успешное выделение памяти зависит от устройства
и текущего состояния. [MemoryBudgetSnapshot](../../graphics/memory_budget.h) ·
[Установка и первый кадр](../how_to/first_application.md)
