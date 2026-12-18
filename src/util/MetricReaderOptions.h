#pragma once

#include <chrono>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#include <opentelemetry/sdk/common/env_variables.h>
#include <opentelemetry/sdk/metrics/export/periodic_exporting_metric_reader_options.h>
#pragma GCC diagnostic pop

namespace creatures {

inline opentelemetry::sdk::metrics::PeriodicExportingMetricReaderOptions metricReaderOptions() {
    // Keep the pinned C++ SDK's duration syntax (including explicit ms/s/m)
    // and timeout override. Only the default export cadence changes.
    opentelemetry::sdk::metrics::PeriodicExportingMetricReaderOptions options;
    std::chrono::system_clock::duration interval;
    if (!opentelemetry::sdk::common::GetDurationEnvironmentVariable("OTEL_METRIC_EXPORT_INTERVAL", interval) ||
        options.export_interval_millis < std::chrono::milliseconds(2)) {
        options.export_interval_millis = std::chrono::minutes(5);
    }
    // Otherwise the SDK reverts both settings to its defaults.
    if (options.export_timeout_millis.count() <= 0 || options.export_timeout_millis >= options.export_interval_millis) {
        options.export_timeout_millis = options.export_interval_millis / 2;
    }
    return options;
}

} // namespace creatures
