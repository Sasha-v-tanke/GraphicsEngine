# Logging

`Logging` — backend-neutral synchronous журналирование для CPU-кода. `Logger` принадлежит приложению или зарегистрированному сервису; глобального экземпляра и service locator нет.

При приёме записи под mutex фиксируются timestamp, возрастающая sequence, конфигурация и snapshot регистраций. `LogRecord` владеет сообщением, категорией, полями и контекстами. `Log()` предварительно проверяет фильтры до копирования строк, а окончательное решение принимает `Publish()` по конфигурации на момент приёма.

Публикации и flush получают порядковый номер под тем же mutex. Следующая операция ожидает своего номера через condition variable. На время вызова sink mutex освобождается, а операции одного Logger сохраняют порядок. Исключение sink увеличивает счётчик ошибок без повторной публикации. Вызовы `Log()`/`Publish()` из callback sink отклоняются до приёма записи. Смена конфигурации доступна из callback.

Удаление регистрации исключает её из новых snapshots. Отложенный retirement ждёт завершения операций, принятых к моменту удаления, затем сбрасывает буферы и освобождает владение Logger вне mutex. `Flush()` ждёт предыдущие операции и retirement. При входе в `STOPPING` фиксируется snapshot финального flush. Новый sink в `STOPPING` отклоняется с `INVALID_STATE`. Удаление в этом состоянии сохраняет уже принятые операции.

Для compile-time отключения применяйте `GRAPHICS_ENGINE_LOG_COMPILED_MINIMUM_SEVERITY` (0–5) и `GRAPHICS_ENGINE_LOG(...)`: выражения категории и сообщения ниже порога не вычисляются. Измерения разделены в `benchmarks/logging/disabled.cpp`: `BM_LoggingRuntimeDisabledCategory` для runtime category и `BM_LoggingCompileTimeDisabledSeverity` для compiled-out severity.

Локальный замер 28.11.2026: macOS, AppleClang 21, preset `benchmark`, три повтора по 0.1 s. Runtime disabled category: CPU mean 8.06 ns/call, median 8.07 ns, stddev 0.025 ns. Compile-time disabled severity: `0.000 ns` в отчёте Google Benchmark — цикл оптимизирован, измеримой работы нет; это не численная гарантия нулевой стоимости на любой платформе. Тест `LoggerCompileTime.DisabledSeverityDoesNotEvaluateMessage` отдельно проверяет отсутствие вычисления message. Thread affinity недоступна; значения являются baseline этой машины.

Воспроизведение: `cmake --preset benchmark`, `cmake --build --preset benchmark --target GraphicsEngineBenchmarks`, затем `./cmake-build-benchmark/GraphicsEngineBenchmarks --benchmark_filter=BM_Logging --benchmark_min_time=0.1s --benchmark_repetitions=3`.

Состояния: `CREATED → RUNNING → STOPPING → SHUTDOWN → RUNNING`. `Stop()` и `Shutdown()` закрывают приём публикаций, дожидаются принятых операций и выполняют финальный flush. Повторный `Shutdown()` в `STOPPING` ждёт завершения той же операции, независимо от следующего `Start()`. Конфигурация и оставшиеся регистрации сохраняются между запусками.

См. [публичный контракт Logging](../../docs/about/logging.md) и [настройку Logger для Application](../../docs/how_to/configure_logging.md).
