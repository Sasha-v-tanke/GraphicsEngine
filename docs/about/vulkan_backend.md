# Vulkan backend — внутренняя структура

Документ фиксирует фактическую структуру `graphics/vulkan/` и build metadata. Направление ребра
`A → B` означает, что исходники или заголовки подмодуля A включают внутренние объявления B.
Зависимости на общие Graphics/Common/Vulkan/Window и сторонние библиотеки в граф ниже не входят.

## Подмодули и зависимости

Направление ребра `A → B` означает, что production-исходник или заголовок модуля A
непосредственно включает заголовок модуля B. Аудит выполнен по всем 40 production-файлам
`.h/.cpp` под `graphics/vulkan/`, без каталога `test/`. Корневые API-заголовки отнесены
к модулю по назначению: `descriptor_manager.h` — `descriptor`; `device.h`,
`instance.h`, `physical_device.h` — `device`; `clear_present_path.h`,
`glfw_surface.h`, `swapchain.h` — `presentation`; `frame_context.h` и
`submission_manager.h` — `submission`; `resource_conversion.h` и
`resource_state.h` — `resource`. Остальные файлы относятся к модулю по первому
каталогу после `graphics/vulkan/`.

```mermaid
flowchart TD
    command --> resource
    device --> descriptor
    device --> resource
    memory --> device
    memory --> resource
    pipeline --> descriptor
    pipeline --> device
    presentation --> command
    presentation --> device
    presentation --> memory
    presentation --> resource
    presentation --> submission
    presentation --> transfer
    submission --> command
    submission --> device
    transfer --> device
    transfer --> memory
    transfer --> resource
    transfer --> submission
```

Граф ацикличен. Единственные вершины без исходящих рёбер (sink vertices) — `descriptor`
и `resource`. В частности, `command → resource` следует из compute recording contract,
а `pipeline → device` — из публичной сигнатуры `VulkanGraphicsPipeline`, принимающей
`VulkanDevice`.

Полный перечень обнаруженных прямых межмодульных production includes (путь и номер строки
относительно соответствующего файла на проверенном HEAD):

| Ребро | Прямые include sites |
| --- | --- |
| `command → resource` | `command/compute_scope.h:12` |
| `device → descriptor` | `device.h:13`; `physical_device.h:11` |
| `device → resource` | `device/device.cpp:2` |
| `memory → device` | `memory/memory.cpp:12` |
| `memory → resource` | `memory/memory.h:12`; `memory/memory.cpp:13` |
| `pipeline → descriptor` | `pipeline/graphics_pipeline.cpp:9`; `pipeline/pipeline_manager.h:9` |
| `pipeline → device` | `pipeline/graphics_pipeline.h:6` |
| `presentation → command` | `presentation/clear_present_path.cpp:8` |
| `presentation → device` | `glfw_surface.h:8`; `swapchain.h:8,9` |
| `presentation → memory` | `presentation/presentation.cpp:25` |
| `presentation → resource` | `presentation/clear_present_path.cpp:7`; `presentation/presentation.cpp:27` |
| `presentation → submission` | `clear_present_path.h:12,13` |
| `presentation → transfer` | `presentation/presentation.cpp:28,29` |
| `submission → command` | `submission/frame_context.cpp:7` |
| `submission → device` | `frame_context.h:13`; `submission_manager.h:10` |
| `transfer → device` | `transfer/upload_manager.h:12` |
| `transfer → memory` | `transfer/readback_manager.cpp:17`; `transfer/upload_manager.h:13` |
| `transfer → resource` | `transfer/readback_manager.cpp:18`; `transfer/upload_manager.h:14` |
| `transfer → submission` | `transfer/readback_manager.cpp:19`; `transfer/upload_manager.h:15` |

Этот список фиксирует только прямые include-зависимости между Vulkan-модулями; общие
Graphics/Common/Vulkan/Window и сторонние библиотеки исключены. Внутримодульные includes
не создают рёбер графа. Зависимости не являются утверждением о runtime ownership.
Публичный backend-independent слой Graphics не зависит от этих внутренних Vulkan-подмодулей.

## SDK header manifest

`graphics/vulkan/module.cmake` задаёт install/export manifest через `API(...)`. Без GLFW
в него входят ровно:

- `descriptor_manager.h`
- `device.h`
- `clear_present_path.h`
- `frame_context.h`
- `instance.h`
- `physical_device.h`
- `resource_conversion.h`
- `resource_state.h`
- `submission_manager.h`
- `swapchain.h`

При `GRAPHICS_ENGINE_BUILD_GLFW` дополнительно экспортируется `glfw_surface.h`.
Перемещённые `memory/memory.h`, `pipeline/*.h`, `command/*.h`, `transfer/*.h` и
`presentation/presentation_access.h` остаются в `SOURCES(...)`, а не в `API(...)`;
это внутренние заголовки и не расширяет установленную SDK-поверхность.

## Production source registration

`graphics/vulkan/module.cmake` регистрирует:

| Подмодуль | Исходники и внутренние заголовки |
| --- | --- |
| `command` | `compute_scope.h/.cpp`, `rendering_scope.h/.cpp` |
| `descriptor` | `descriptor_manager.cpp` |
| `device` | `device.cpp`, `instance.cpp`, `physical_device.cpp` |
| `memory` | `memory.h/.cpp` |
| `pipeline` | `graphics_pipeline.h/.cpp`, `pipeline_manager.h/.cpp` |
| `presentation` | `clear_present_path.cpp`, `presentation_access.h`, `swapchain.cpp` |
| `resource` | `resource_conversion.cpp`, `resource_state.cpp` |
| `submission` | `frame_context.cpp`, `submission_manager.cpp` |
| `transfer` | `readback_manager.h/.cpp`, `upload_layout.h`, `upload_manager.h/.cpp` |

При `GRAPHICS_ENGINE_BUILD_GLFW` к `presentation` добавляются
`glfw_surface.cpp` и `presentation.cpp`. Внешние зависимости target остаются
`Common`, `Thread`, `Graphics`, `Vulkan` (public) и `VulkanMemoryAllocator` (private);
`Window` (public) и `GLFW` (private) подключаются только в GLFW-конфигурации.

## Test registration

`graphics/vulkan/test/test.cmake` сохраняет два test modules:

- `TEST_MODULE(VulkanBackend)` → `GraphicsEngineVulkanBackendTests` (labels `heavy;cpp;vulkan`): `transfer/upload_layout.cpp`,
  `command/rendering_scope.cpp`, `device/device.cpp`, `submission/frame_context.cpp`,
  `device/instance.cpp`, `device/physical_device.cpp`, `submission/submission_manager.cpp`
  и `presentation/swapchain.cpp`; с GLFW дополнительно `presentation/glfw_surface.cpp`.
- `TEST_MODULE(VulkanComputeExecution)` → `GraphicsEngineVulkanComputeExecutionTests` (labels `medium;cpp;vulkan`):
  `command/compute_execution.cpp`, `command/compute_scope.cpp`,
  `transfer/readback.cpp` и `resource/resource_state.cpp`. В GLFW-конфигурации
  сохраняется compile definition `GRAPHICS_ENGINE_TEST_PRESENTATION_READBACK`.

Расположение тестов повторяет production-подмодули; перенос путей не добавляет и не удаляет
test cases или test targets.
