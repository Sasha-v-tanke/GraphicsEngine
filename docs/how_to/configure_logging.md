# Настроить журналирование приложения

1. Зарегистрируйте сервис в composition root, до первого вызова `Application::Run()`. Храните `Logger` внутри сервиса и свяжите его `Start()` и `Stop()` с его lifecycle.
2. Зарегистрируйте sinks. Чтобы подготовить sink для выбранных категорий, задайте `UseByDefault = false`.
3. Передайте правила одним вызовом `SetRoutingConfig()`. Для смены маршрута между запусками измените конфигурацию после возврата `Run()`. Сервис сохраняет тот же экземпляр Logger.

```cpp
#include <memory>

#include <GraphicsEngine/application/application.h>
#include <GraphicsEngine/lib/logging/sinks.h>

struct LoggingService {
    NLogging::Logger Log;

    void Start(const NApplication::ServiceContext&) {
        Log.Start();
    }

    void Stop() {
        Log.Stop();
    }
};

void RunWithLogging(NApplication::Application& application) {
    LoggingService& service = application.GetServices().Register<LoggingService>();
    const auto ring = std::make_shared<NLogging::RingLogSink>(256);
    const NLogging::LogSinkId ringId = service.Log.RegisterSink(ring, {.UseByDefault = false});
    service.Log.AddSink(std::make_shared<NLogging::ConsoleLogSink>());

    NLogging::LoggerRoutingConfig config{};
    config.Filter.MinimumSeverity = NLogging::ESeverity::WARNING;
    config.Categories.push_back({
        .Prefix = "game.scene.",
        .MinimumSeverity = NLogging::ESeverity::DEBUG,
        .Sinks = {{ringId}},
    });
    service.Log.SetRoutingConfig(config);
    application.Run();

    // The application can inspect the final ring snapshot after Run returns.
    const auto records = ring->Snapshot();
    config.Filter.MinimumSeverity = NLogging::ESeverity::INFO;
    service.Log.SetRoutingConfig(config);
}
```

Во время `Run()` используйте Logger из этого сервиса или переданную приложением ссылку. Например, `Log(DEBUG, "game.scene.load", "Loading scene")` появится в снимке ring. Запись `WARNING` категории `game.input` попадёт в консоль. При использовании файла сначала создайте `FileLogSink` и обработайте `EError::IO_ERROR`. При ошибке открытия можно продолжить работу с уже зарегистрированными sinks.

См. [контракт Logging](../about/logging.md) и [lifecycle сервисов Application](../about/application.md).
