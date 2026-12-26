# Vulkan backend — внутренняя структура

Документ фиксирует фактическую структуру `graphics/vulkan/` и build metadata. Направление ребра
`A → B` означает, что исходники или заголовки подмодуля A включают внутренние объявления B.
Зависимости на общие Graphics/Common/Vulkan/Window и сторонние библиотеки в граф ниже не входят.

## Подмодули и зависимости

```mermaid
flowchart TD
    presentation --> command
    presentation --> device
    presentation --> memory
    presentation --> resource
    presentation --> submission
    presentation --> transfer
    transfer --> device
    transfer --> memory
    transfer --> resource
    transfer --> submission
    memory --> device
    memory --> resource
    device --> descriptor
    device --> resource
    pipeline --> descriptor
    submission --> command
    submission --> device
```

Граф ацикличен. Вершины без внутренних исходящих рёбер: `command`, `descriptor` и `resource`.
Зависимости подтверждаются include-графом текущих production-файлов:

- `device` — instance, physical-device и logical-device bootstrap; `device.h` использует
  descriptor contracts, а `device.cpp` — resource conversion.
- `memory` — allocation; использует `device` и `resource`.
- `pipeline` — graphics pipeline и cache; использует `descriptor`.
- `presentation` — clear/present, swapchain и GLFW surface; использует `command`, `device`,
  `memory`, `resource`, `submission` и `transfer`.
- `submission` — frame context и queue submission; frame context использует `command` и `device`.
- `transfer` — upload/readback; использует `device`, `memory`, `resource` и `submission`.
- `command`, `descriptor`, `resource` — command recording scopes, descriptor management,
  resource conversion/state tracking соответственно.

Рёбра — зависимости включения/компиляции, а не утверждение о runtime ownership. Публичный
backend-independent слой Graphics не зависит от этих внутренних Vulkan-подмодулей.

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
