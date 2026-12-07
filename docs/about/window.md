# Window — окно и события

Используйте `NWindow::Window` для самостоятельного окна. [Application](application.md) создаёт окно и
`WindowRuntime` сам, обрабатывает события и передаёт их своим обработчикам. Операции доступны через
[заголовки Window](../../window/module.cmake) из установленного SDK.

## Короткий пример

```cpp
#include <GraphicsEngine/window/window.h>
#include <GraphicsEngine/window/window_runtime.h>

int main() {
    NWindow::WindowRuntime runtime;
    NWindow::WindowConfig config{NWindow::EWindowType::GLFW};
    config.Title = "GraphicsEngine";
    config.Size = {.Width = 800, .Height = 600};

    NWindow::Window window{config};
    while (!window.ShouldClose()) {
        window.ProcessEvents();
    }
}
```

[GraphicsEngineSampleWindow](../../samples/sample_1_window/main.cpp) добавляет обработчики событий и вывод
ошибок. Для запуска нужны сборка с поддержкой GLFW и доступная оконная среда.

## Создание и поток владельца

`WindowConfig(type)` принимает `EWindowType`, заголовок `Title` по умолчанию равен `"GraphicsEngine"`,
логический размер `Size` — `1280 × 720`. Пустой заголовок передаётся backend. GLFW ограничивает
каждую неположительную сторону размером в одну единицу при создании и при `SetSize()`. GLFW доступен при
соответствующей сборке, а значения `QT` и `SDL` в текущем API дают `UNSUPPORTED`. Неизвестное значение
`EWindowType` даёт `INVALID_ARGUMENT`. Ошибка инициализации GLFW или создания окна даёт `INVALID_STATE`.

Создавайте `WindowRuntime` и окна GLFW в основном потоке процесса. Runtime должен пережить все окна,
которые его используют. Все методы окна, включая чтение, и деструктор вызываются в потоке создания.
GLFW сообщает о недопустимом вызове метода через `INVALID_STATE`. Уничтожение в неверном потоке может
завершить процесс. В наследнике Application передавайте короткие операции из worker через `RunOnMainThread()`.

## Операции и события

| Операция | Поведение |
| --- | --- |
| `SetTitle(title)` | Принимает `std::string_view` и меняет заголовок. |
| `SetSize(size)` | Запрашивает новый логический размер `WindowSize{Width, Height}`. Реакцию на фактическое изменение обрабатывайте как событие. |
| `GetSize()`, `GetFramebufferSize()` | Возвращают `WindowSize` по значению. Первый метод сообщает логический размер окна, второй — размеры framebuffer в пикселях. |
| `ProcessEvents()` | Обрабатывает события backend и доставляет накопленные вызовы `OnResize(size)`, `OnFramebufferResize(size)`, `OnClose()` в потоке владельца. |
| `ShouldClose()` | Возвращает `true` после запроса закрытия от приложения или оконной системы. |
| `RequestClose()` | Устанавливает признак закрытия и вызывает `OnClose()` при первом переходе в закрытое состояние. Окно живёт до уничтожения владельцем. |

Переопределяйте защищённые обработчики в наследнике `Window`. Исключение из обработчика распространяется
из вызвавшего его `ProcessEvents()` или `RequestClose()`. Для окна Application используйте
`RequestShutdown()` и оставляйте освобождение окна владельцу после выхода из `Run()`. Порядок событий и
однократность уведомления проверяются в [тестах Window](../../window/test/window.cpp).

## Размер и сворачивание

Используйте `OnResize()` для логических размеров, а `OnFramebufferResize()` и `GetFramebufferSize()` —
для размера области вывода. На экране с масштабированием эти размеры могут различаться. Если backend
сообщает нулевую ширину или высоту framebuffer, считайте область вывода временно недоступной. Это
возможно при сворачивании. Продолжайте обработку событий до положительного размера или закрытия окна.
Application передаёт текущий размер framebuffer своему runtime, см. [настройки кадров](engine.md).

[Внутренний контракт Window](../../window/README.md).

## Связанные сценарии

- [Установить GraphicsEngine и запустить первое приложение](../how_to/first_application.md).
- [Открыть окно, обработать события и завершить приложение](../how_to/window_and_lifecycle.md).
