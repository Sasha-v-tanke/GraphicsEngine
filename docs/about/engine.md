# Engine — управление кадрами через Application

В установленном SDK используйте [Application](application.md) для запуска и остановки кадров, настройки числа
активных кадров и получения диагностики. Подключаемая цель пакета — `GraphicsEngine::GraphicsEngine`.
`NEngine::Engine`, `EngineConfig`, `FrameKey` и `FrameScheduler` относятся к реализации. Заголовки Engine
доступны в дереве исходников, а в установленный набор заголовков входят [Application](../../application/application.h)
и его публичные зависимости. См. [правила экспорта](../../cmake/package.cmake) и
[зависимости Application](../../application/module.cmake).

## Настройки и короткий пример

```cpp
#include <GraphicsEngine/application/application_config.h>

NApplication::ApplicationConfig MakeFrameConfig() {
    return {
        .Window = NWindow::WindowConfig{NWindow::EWindowType::GLFW},
        .MaxActiveFrames = 2,
        .WorkerCount = 1,
    };
}
```

Передайте результат в конструктор `Application` или наследника. Такую конфигурацию использует
[GraphicsEngineSampleApplication](../../samples/sample_2_application/main.cpp).

| Поле | Значение и ограничения |
| --- | --- |
| `MaxActiveFrames` | Положительный предел числа одновременно занятых слотов кадров. По умолчанию `2`, ноль даёт `INVALID_ARGUMENT` при создании приложения. `1` ограничивает работу одним активным кадром. Это общий предел и для вывода кадра. Application подставляет его в настройки presentation. |
| `WorkerCount` | Размер пула CPU. Значение по умолчанию `0` нормализуется до одного рабочего потока. Кадры и пользовательские `Job` используют этот пул совместно. |

Когда свободного слота или допуска к следующей фазе нет, Application продолжает обрабатывать события окна и
повторяет допуск без повторного вызова пользовательских обработчиков для того же кадра. Нулевой размер framebuffer
может приостановить вывод и задержать новый допуск до восстановления. Глубина кадров ограничивает объём работы
в полёте и сама по себе не задаёт частоту обновления или длительность кадра. См.
[проверки backpressure](../../application/test/application.cpp) и
[проверки восстановления размера](../../application/test/game_application.cpp).

## Время и диагностика

`OnUpdate()` и `OnPostUpdate()` не принимают аргумент времени. Для собственного шага времени измеряйте интервал
между вызовами `OnUpdate()` через `std::chrono::steady_clock` и задавайте начальное значение при каждом запуске.
Это время между вызовами приложения. Внутренний `FrameScheduler::GetDeltaTime(frame)` измеряет интервалы
внутренней симуляции и отсутствует в интерфейсе установленного SDK. `InputSnapshot::Sequence` нумерует снимки
ввода и не измеряет время.

`Application::GetFrameDiagnostics()` возвращает `FrameDiagnostics` по значению. При включённом выводе
`Submitted` учитывает отправленные кадры, `Completed` — успешно завершённые работы GPU, `Recycled` — кадры
с освобождёнными слотами за вычетом `Abandoned`, а `Abandoned` — ожидавшие отправки кадры, отброшенные при завершении работы.
Используйте эти значения для диагностики прогресса. Отправка кадра сама по себе не означает завершения GPU.
Пример чтения счётчиков есть в [ClearFrame](../../samples/sample_4_clear_frame/main.cpp).

Остановка запрашивается через `RequestShutdown()`. Ошибки кадрового цикла, включая фатальную ошибку backend,
возвращаются исключением из `Run()` после остановки runtime. Ошибки независимых вычислений доступны через их
`Job`. См. [завершение Application](application.md#ошибки-и-завершение),
[Window](window.md#размер-и-сворачивание) и [внутренний контракт Engine](../../engine/README.md).

## Связанные сценарии

- [Установить GraphicsEngine и запустить первое приложение](../how_to/first_application.md).
- [Открыть окно, обработать события и завершить приложение](../how_to/window_and_lifecycle.md).
