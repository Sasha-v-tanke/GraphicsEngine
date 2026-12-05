#include <cstdlib>
#include <iostream>
#include <memory>
#include <vector>

#include <GraphicsEngine/lib/logging/logger.h>
#include <GraphicsEngine/lib/logging/sinks.h>

int main() {
    NLogging::Logger logger;
    const std::shared_ptr<NLogging::RingLogSink> ring = std::make_shared<NLogging::RingLogSink>(2);
    const NLogging::LogSinkId id = logger.RegisterSink(ring, {.UseByDefault = false});
    logger.SetRoutingConfig({
            .Categories = {{.Prefix = "package.logging.",
                            .MinimumSeverity = NLogging::ESeverity::INFO,
                            .Sinks = {{id}}}},
    });

    logger.Start();
    if (logger.Log(NLogging::ESeverity::DEBUG, "package.logging.api", "below threshold") ||
        !logger.Log(NLogging::ESeverity::INFO, "package.other", "outside the route") ||
        !logger.Log(NLogging::ESeverity::WARNING, "package.logging.api", "installed logger")) {
        std::cerr << "Unexpected publication status from installed Logger\n";
        return EXIT_FAILURE;
    }

    logger.Flush();
    const std::vector<NLogging::LogRecord> records = ring->Snapshot();
    if (records.size() != 1 || records.front().Category != "package.logging.api" ||
        records.front().Severity != NLogging::ESeverity::WARNING ||
        NLogging::FormatLogRecord(records.front(), {.Format = NLogging::ELogFormat::MESSAGE_ONLY}) !=
                "installed logger") {
        std::cerr << "Unexpected record from installed RingLogSink\n";
        return EXIT_FAILURE;
    }

    if (!logger.UnregisterSink(id)) {
        std::cerr << "Unable to retire installed Logger registration\n";
        return EXIT_FAILURE;
    }
    logger.Stop();
    return EXIT_SUCCESS;
}
