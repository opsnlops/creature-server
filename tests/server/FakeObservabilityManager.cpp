#include "util/ObservabilityManager.h"

namespace creatures {

ObservabilityManager::ObservabilityManager() = default;

void ObservabilityManager::initialize(const std::string &, const std::string &, const std::string &,
                                      const std::string &) {}

std::shared_ptr<RequestSpan> ObservabilityManager::createRequestSpan(const std::string &, const std::string &,
                                                                     const std::string &, const std::string &) {
    return std::make_shared<RequestSpan>(opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span>(), "", "");
}

opentelemetry::trace::SpanContext ObservabilityManager::parseTraceparent(const std::string &) {
    return opentelemetry::trace::SpanContext::GetInvalid();
}

std::shared_ptr<OperationSpan> ObservabilityManager::createOperationSpan(const std::string &,
                                                                         std::shared_ptr<RequestSpan>) {
    return std::make_shared<OperationSpan>(opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span>());
}

std::shared_ptr<OperationSpan> ObservabilityManager::createChildOperationSpan(const std::string &,
                                                                              std::shared_ptr<OperationSpan>) {
    return std::make_shared<OperationSpan>(opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span>());
}

std::shared_ptr<OperationSpan> ObservabilityManager::createChildOperationSpan(const std::string &,
                                                                              std::shared_ptr<RequestSpan>) {
    return std::make_shared<OperationSpan>(opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span>());
}

std::shared_ptr<OperationSpan> ObservabilityManager::createOperationSpan(const std::string &, const SpanParent &) {
    return std::make_shared<OperationSpan>(opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span>());
}

std::shared_ptr<OperationSpan> ObservabilityManager::createChildOperationSpan(const std::string &, const SpanParent &) {
    return std::make_shared<OperationSpan>(opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span>());
}

std::shared_ptr<OperationSpan> ObservabilityManager::createLinkedOperationSpan(const std::string &,
                                                                               const SpanParent &) {
    return std::make_shared<OperationSpan>(opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span>());
}

std::shared_ptr<SamplingSpan> ObservabilityManager::createSamplingSpan(const std::string &, double) { return nullptr; }

std::shared_ptr<SamplingSpan> ObservabilityManager::createSamplingSpan(const std::string &,
                                                                       std::shared_ptr<OperationSpan>, double) {
    return nullptr;
}

std::shared_ptr<OperationSpan> ObservabilityManager::createSampledTrace(const std::string &, uint32_t) {
    return nullptr;
}

void ObservabilityManager::exportMetrics(const std::shared_ptr<class SystemCounters> &) {}

void ObservabilityManager::exportSensorMetrics(const std::shared_ptr<class SensorDataCache> &) {}

} // namespace creatures
